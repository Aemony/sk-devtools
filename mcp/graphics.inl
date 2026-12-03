// Tools for what the game shows: a trace of its DXGI calls, and screenshots. Part of server.cpp.

// ---- Trace -----------------------------------------------------------------------------

static json tool_trace (const json& a)
{
  const string action = a.value ("action", "start");
  if (action != "start" && action != "read" && action != "stop") throw Error { "action must be start, read or stop" };
  require (action == "start" ? FULL : OBSERVE, "Tracing, which replaces entries of the swap chain's method tables for a while,");

  json q = { { "op", "trace" }, { "action", action } };
  if (a.contains ("seconds")) q ["seconds"] = std::clamp (a ["seconds"].get <double> (), .1, 300.);
  q ["from"]  = std::max (a.value ("from", 0), 0);
  q ["limit"] = std::clamp (a.value ("limit", 200), 0, 5000);

  json r;
  try { r = ask_bridge (q); }
  catch (const Error& e)
  {
    if (e.text.find ("Unknown operation") == 0) throw Error { "The game's bridge is older than this tool: restart the game to load the new one" };
    throw;
  }

  // Who called, by name, and which thread
  if (r.contains ("events") && ! r ["events"].empty ())
  {
    Reader reader_of_game; // Before the walker, which keeps a reference to it
    std::unique_ptr <Walker> walker;
    if (g_game.level >= MEMORY)
    {
      reader_of_game = reader ();
      walker = std::make_unique <Walker> (reader_of_game);
    }
    std::map <DWORD, string> threads;
    std::map <string, int>   calls;
    for (auto& e : r ["events"])
    {
      ++calls [e.value ("call", "")];
      const DWORD tid = e.value ("thread", 0u);
      if (! threads.count (tid)) threads [tid] = ThreadInfo::name_of (tid);
      if (! threads [tid].empty ()) e ["thread_name"] = threads [tid];

      const u64 at = e.value ("caller", 0ull);
      e ["caller"] = walker ? walker->name (at, false) : hex_text (at);
      if (e.contains ("args") && e ["args"].contains ("window")) e ["args"] ["window"] = hex_text (e ["args"] ["window"].get <u64> ());
    }
    r ["calls"] = calls;
  }
  if (action == "start")
    r ["note"] = "Recording in the game. Do what should be traced (resize, fullscreen, HDR...), then read or stop. Stop puts the "
                 "method tables back; so does sk_detach";
  return r;
}

// ---- Screenshot ------------------------------------------------------------------------

template <class T> struct Com
{
  T* p = nullptr;
  ~Com () { if (p) p->Release (); }
  T** operator & () { return &p; }
  T*  operator -> () const { return p; }
  operator T* () const { return p; }
};

static float half_to_float (uint16_t h)
{
  const uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1F, man = h & 0x3FF;
  uint32_t f;
  if (exp == 0)
  {
    if (man == 0) f = sign;
    else
    {
      int e = -1; uint32_t m = man;
      do { ++e; m <<= 1; } while (! (m & 0x400));
      f = sign | ((uint32_t)(127 - 15 - e) << 23) | ((m & 0x3FF) << 13);
    }
  }
  else if (exp == 31) f = sign | 0x7F800000u | (man << 13);
  else                f = sign | ((exp + 112) << 23) | (man << 13);
  float r;
  memcpy (&r, &f, 4);
  return r;
}

static BYTE to_srgb8 (float v)
{
  v = v <= 0 ? 0 : v >= 1 ? 1 : v;
  v = v <= .0031308f ? v * 12.92f : 1.055f * powf (v, 1 / 2.4f) - .055f;
  return (BYTE)(v * 255 + .5f);
}

static string base64 (const BYTE* d, size_t n)
{
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  string s;
  s.reserve ((n + 2) / 3 * 4);
  for (size_t i = 0; i < n; i += 3)
  {
    const uint32_t v = (uint32_t)d [i] << 16 | (i + 1 < n ? (uint32_t)d [i + 1] << 8 : 0) | (i + 2 < n ? d [i + 2] : 0);
    s += t [v >> 18 & 63]; s += t [v >> 12 & 63];
    s += i + 1 < n ? t [v >> 6 & 63] : '=';
    s += i + 2 < n ? t [v & 63] : '=';
  }
  return s;
}

// Encodes pixels with WIC: to a file, or into memory when the path is empty
static std::vector <BYTE> encode_image (REFGUID container, REFGUID format, UINT w, UINT h, UINT stride, const void* pixels, const wstring& path)
{
  const HRESULT init = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
  struct Uninit { bool on; ~Uninit () { if (on) CoUninitialize (); } } uninit { SUCCEEDED (init) };

  Com <IWICImagingFactory> wic;
  if (FAILED (CoCreateInstance (CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS (&wic)))) throw Error { "WIC is not available" };

  Com <IStream> memory;
  Com <IWICStream> file;
  IStream* out = nullptr;
  if (path.empty ())
  {
    if (FAILED (CreateStreamOnHGlobal (nullptr, TRUE, &memory))) throw Error { "Out of memory" };
    out = memory;
  }
  else
  {
    if (FAILED (wic->CreateStream (&file)) || FAILED (file->InitializeFromFilename (path.c_str (), GENERIC_WRITE))) throw Error { "Could not write " + utf8 (path) };
    out = file;
  }

  Com <IWICBitmapEncoder>     enc;
  Com <IWICBitmapFrameEncode> frame;
  WICPixelFormatGUID          pf = format;
  bool ok = SUCCEEDED (wic->CreateEncoder (container, nullptr, &enc)) && SUCCEEDED (enc->Initialize (out, WICBitmapEncoderNoCache)) &&
            SUCCEEDED (enc->CreateNewFrame (&frame, nullptr)) && SUCCEEDED (frame->Initialize (nullptr)) &&
            SUCCEEDED (frame->SetSize (w, h)) && SUCCEEDED (frame->SetPixelFormat (&pf)) && pf == format &&
            SUCCEEDED (frame->WritePixels (h, stride, stride * h, (BYTE *)pixels)) && SUCCEEDED (frame->Commit ()) && SUCCEEDED (enc->Commit ());
  if (! ok) throw Error { "The picture could not be encoded" };

  std::vector <BYTE> bytes;
  if (memory)
  {
    STATSTG st = { };
    memory->Stat (&st, STATFLAG_NONAME);
    HGLOBAL g = nullptr;
    GetHGlobalFromStream (memory, &g);
    if (const BYTE* p = (const BYTE *)GlobalLock (g)) { bytes.assign (p, p + (size_t)st.cbSize.QuadPart); GlobalUnlock (g); }
  }
  return bytes;
}

// What Windows uses as SDR white on this monitor, in nits: 80 when it does not say
static double sdr_white_nits (HMONITOR mon)
{
  MONITORINFOEXW mi = { };
  mi.cbSize = sizeof (mi);
  if (! GetMonitorInfoW (mon, &mi)) return 80;

  UINT32 np = 0, nm = 0;
  if (GetDisplayConfigBufferSizes (QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return 80;
  std::vector <DISPLAYCONFIG_PATH_INFO> paths (np);
  std::vector <DISPLAYCONFIG_MODE_INFO> modes (nm);
  if (QueryDisplayConfig (QDC_ONLY_ACTIVE_PATHS, &np, paths.data (), &nm, modes.data (), nullptr) != ERROR_SUCCESS) return 80;

  for (UINT32 i = 0; i < np; ++i)
  {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src = { };
    src.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof (src), paths [i].sourceInfo.adapterId, paths [i].sourceInfo.id };
    if (DisplayConfigGetDeviceInfo (&src.header) != ERROR_SUCCESS || wcscmp (src.viewGdiDeviceName, mi.szDevice)) continue;

    DISPLAYCONFIG_SDR_WHITE_LEVEL white = { };
    white.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof (white), paths [i].targetInfo.adapterId, paths [i].targetInfo.id };
    if (DisplayConfigGetDeviceInfo (&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel) return white.SDRWhiteLevel / 1000.0 * 80;
  }
  return 80;
}

static double round_to (double v, double step) { return floor (v / step + .5) * step; }

static json tool_screenshot (const json& a)
{
  require (OBSERVE, "Taking a screenshot");

  const string area_kind = a.value ("area", "client"), light = a.value ("brightness", "sdr");
  if (area_kind != "client" && area_kind != "window") throw Error { "area must be client or window" };
  if (light != "sdr" && light != "peak")             throw Error { "brightness must be sdr or peak" };
  const int max_width = std::clamp (a.value ("max_width", 1280), 64, 3840);

  HWND w = (HWND)(uintptr_t)g_game.hello.value ("hwnd", 0ull);
  if (! w || ! IsWindow (w)) w = main_window (g_game.pid);
  if (! w)          throw Error { "The game has no window" };
  if (IsIconic (w)) throw Error { "The game's window is minimized" };

  // Physical pixels: this program is aware of each monitor's DPI
  RECT r = { };
  if (area_kind == "window")
  {
    if (FAILED (DwmGetWindowAttribute (w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof (r)))) GetWindowRect (w, &r);
  }
  else
  {
    GetClientRect (w, &r);
    POINT p [2] = { { r.left, r.top }, { r.right, r.bottom } };
    MapWindowPoints (w, nullptr, p, 2);
    r = { p [0].x, p [0].y, p [1].x, p [1].y };
  }

  const HMONITOR mon = MonitorFromWindow (w, MONITOR_DEFAULTTONEAREST);
  Com <IDXGIFactory1> factory;
  if (FAILED (CreateDXGIFactory1 (IID_PPV_ARGS (&factory)))) throw Error { "DXGI is not available" };
  Com <IDXGIAdapter1> adapter;
  Com <IDXGIOutput>   output;
  DXGI_OUTPUT_DESC    od = { };
  for (UINT i = 0; ! output && SUCCEEDED (factory->EnumAdapters1 (i, &adapter.p)); ++i)
  {
    for (UINT j = 0; ; ++j)
    {
      IDXGIOutput* o = nullptr;
      if (FAILED (adapter->EnumOutputs (j, &o))) break;
      if (SUCCEEDED (o->GetDesc (&od)) && od.Monitor == mon) { output.p = o; break; }
      o->Release ();
    }
    if (! output) { adapter->Release (); adapter.p = nullptr; }
  }
  if (! output) throw Error { "The monitor of the game's window was not found" };
  if (od.Rotation != DXGI_MODE_ROTATION_IDENTITY && od.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) throw Error { "Rotated monitors are not supported" };

  const RECT& m = od.DesktopCoordinates;
  RECT c = { std::max (r.left, m.left), std::max (r.top, m.top), std::min (r.right, m.right), std::min (r.bottom, m.bottom) };
  if (c.right - c.left < 2 || c.bottom - c.top < 2) throw Error { "The game's window is not on a monitor" };
  const UINT cw = (UINT)(c.right - c.left), ch = (UINT)(c.bottom - c.top);

  Com <ID3D11Device>        dev;
  Com <ID3D11DeviceContext> ctx;
  if (FAILED (D3D11CreateDevice (adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
    throw Error { "No D3D11 device for that monitor's adapter" };

  // Desktop duplication: what is on the screen, as composed by Windows. FP16 when the monitor is in HDR
  Com <IDXGIOutputDuplication> dup;
  Com <IDXGIOutput5> o5;
  Com <IDXGIOutput1> o1;
  HRESULT hr = E_FAIL;
  const DXGI_FORMAT formats [] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
  if (SUCCEEDED (output->QueryInterface (IID_PPV_ARGS (&o5)))) hr = o5->DuplicateOutput1 (dev, 0, 2, formats, &dup);
  if (FAILED (hr) && SUCCEEDED (output->QueryInterface (IID_PPV_ARGS (&o1)))) hr = o1->DuplicateOutput (dev, &dup);
  if (FAILED (hr))
    throw Error { "The screen cannot be captured (" + hex_text ((u64)(unsigned)hr) + "): " +
                  (hr == E_ACCESSDENIED ? "a secure desktop such as UAC or the lock screen is shown" :
                   hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE ? "too many other programs capture it" : "it may be in exclusive fullscreen") };

  Com <ID3D11Texture2D> staging;
  D3D11_TEXTURE2D_DESC  td = { };
  for (int tries = 0; tries < 20 && ! staging; ++tries)
  {
    DXGI_OUTDUPL_FRAME_INFO info = { };
    Com <IDXGIResource> res;
    hr = dup->AcquireNextFrame (250, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
    if (FAILED (hr)) throw Error { "The screen could not be captured: " + hex_text ((u64)(unsigned)hr) };
    if (info.LastPresentTime.QuadPart == 0) { dup->ReleaseFrame (); continue; } // Only the mouse pointer changed: no picture yet

    Com <ID3D11Texture2D> tex;
    if (SUCCEEDED (res->QueryInterface (IID_PPV_ARGS (&tex))))
    {
      tex->GetDesc (&td);
      D3D11_TEXTURE2D_DESC sd = td;
      sd.Width = cw; sd.Height = ch; sd.MipLevels = 1; sd.ArraySize = 1;
      sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
      if (SUCCEEDED (dev->CreateTexture2D (&sd, nullptr, &staging)))
      {
        D3D11_BOX box = { (UINT)(c.left - m.left), (UINT)(c.top - m.top), 0, (UINT)(c.right - m.left), (UINT)(c.bottom - m.top), 1 };
        ctx->CopySubresourceRegion (staging, 0, 0, 0, 0, tex, 0, &box);
      }
    }
    dup->ReleaseFrame ();
  }
  if (! staging) throw Error { "No picture of the screen came within 5 seconds" };

  D3D11_MAPPED_SUBRESOURCE map = { };
  if (FAILED (ctx->Map (staging, 0, D3D11_MAP_READ, 0, &map))) throw Error { "The picture could not be read" };

  const bool   hdr   = td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  const double white = sdr_white_nits (mon);

  json display = { { "monitor", utf8 (od.DeviceName) }, { "capture_format", hdr ? "R16G16B16A16_FLOAT (scRGB)" : "B8G8R8A8_UNORM (SDR)" } };
  double peak_nits = 0;
  Com <IDXGIOutput6> o6;
  if (SUCCEEDED (output->QueryInterface (IID_PPV_ARGS (&o6))))
  {
    DXGI_OUTPUT_DESC1 d1 = { };
    if (SUCCEEDED (o6->GetDesc1 (&d1)))
    {
      display ["hdr_on"]          = d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
      display ["bits_per_color"]  = d1.BitsPerColor;
      display ["max_nits"]        = d1.MaxLuminance;
      display ["max_full_frame_nits"] = d1.MaxFullFrameLuminance;
      peak_nits = d1.MaxLuminance;
    }
  }
  if (hdr) display ["sdr_white_nits"] = round_to (white, .1);

  // Linear light in RGB, and its statistics
  std::vector <float> rgb ((size_t)cw * ch * 3);
  std::vector <float> nits;
  double sum = 0, top = 0;
  size_t above_white = 0, above_peak = 0, wide = 0;
  nits.reserve ((size_t)cw * ch);
  for (UINT y = 0; y < ch; ++y)
  {
    const BYTE* row = (const BYTE *)map.pData + (size_t)y * map.RowPitch;
    for (UINT x = 0; x < cw; ++x)
    {
      float* o = &rgb [((size_t)y * cw + x) * 3];
      if (hdr)
      {
        const uint16_t* p = (const uint16_t *)row + x * 4;
        o [0] = half_to_float (p [0]); o [1] = half_to_float (p [1]); o [2] = half_to_float (p [2]);
        if (o [0] < -1e-3f || o [1] < -1e-3f || o [2] < -1e-3f) ++wide;
        const double n = 80. * (.2126 * o [0] + .7152 * o [1] + .0722 * o [2]);
        nits.push_back ((float)n);
        sum += n; top = std::max (top, n);
        if (n > white * 1.01)                     ++above_white;
        if (peak_nits > 0 && n > peak_nits * 1.01) ++above_peak;
      }
      else
      {
        const BYTE* p = row + x * 4; // BGRA, already in sRGB
        o [0] = p [2] / 255.f; o [1] = p [1] / 255.f; o [2] = p [0] / 255.f;
      }
    }
  }
  ctx->Unmap (staging, 0);

  json out = { { "window", hex_text ((u64)(uintptr_t)w) }, { "area", area_kind }, { "width", cw }, { "height", ch }, { "display", display } };
  if (c.left != r.left || c.top != r.top || c.right != r.right || c.bottom != r.bottom) out ["cut"] = "Only the part on the game's monitor";

  if (hdr && ! nits.empty ())
  {
    auto pct = [&](double q) { const size_t k = (size_t)(q * (nits.size () - 1)); std::nth_element (nits.begin (), nits.begin () + k, nits.end ()); return (double)nits [k]; };
    const double n = (double)nits.size ();
    json s = { { "average_nits", round_to (sum / n, .1) }, { "median_nits", round_to (pct (.5), .1) }, { "p99_nits", round_to (pct (.99), .1) },
               { "max_nits", round_to (top, .1) }, { "percent_above_sdr_white", round_to (above_white * 100 / n, .01) },
               { "percent_outside_rec709", round_to (wide * 100 / n, .01) } };
    if (peak_nits > 0) s ["percent_above_display_max"] = round_to (above_peak * 100 / n, .01);
    out ["light"] = s;
  }

  // Full-size files, if asked: the picture as seen in SDR, and in HDR the scRGB values themselves
  const double scale = ! hdr ? 1 : light == "peak" && top > 0 ? 80. / std::max (top, white) : 80. / white;
  std::vector <BYTE> bgr ((size_t)cw * ch * 3);
  for (size_t i = 0; i < (size_t)cw * ch; ++i)
    for (int k = 0; k < 3; ++k)
    {
      const float v = rgb [i * 3 + (2 - k)];
      bgr [i * 3 + k] = hdr ? to_srgb8 ((float)(v * scale)) : (BYTE)(v * 255 + .5f);
    }

  if (a.value ("save", false))
  {
    SYSTEMTIME st;
    GetLocalTime (&st);
    wchar_t name [64];
    swprintf_s (name, L"\\screenshot-%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const wstring base = tools_temp () + name;
    // WIC wants rows padded to 4 bytes
    const UINT stride = (cw * 3 + 3) & ~3u;
    std::vector <BYTE> padded ((size_t)stride * ch);
    for (UINT y = 0; y < ch; ++y) memcpy (&padded [(size_t)y * stride], &bgr [(size_t)y * cw * 3], (size_t)cw * 3);
    encode_image (GUID_ContainerFormatPng, GUID_WICPixelFormat24bppBGR, cw, ch, stride, padded.data (), base + L".png");
    json files = json::array ({ utf8 (base + L".png") });
    if (hdr)
    {
      std::vector <uint16_t> half ((size_t)cw * ch * 4);
      // Back to half floats, from the floats read above: exact, as they came from halves
      for (size_t i = 0; i < (size_t)cw * ch; ++i)
        for (int k = 0; k < 4; ++k)
        {
          const float v = k < 3 ? rgb [i * 3 + k] : 1.f;
          uint32_t f; memcpy (&f, &v, 4);
          const uint32_t sign = (f >> 16) & 0x8000, e = (f >> 23) & 0xFF;
          uint32_t man = f & 0x7FFFFF;
          uint16_t h;
          if (e == 0xFF)        h = (uint16_t)(sign | 0x7C00 | (man ? 0x200 : 0));
          else if (e > 142)     h = (uint16_t)(sign | 0x7C00);
          else if (e < 103)     h = (uint16_t)sign;
          else if (e < 113)     h = (uint16_t)(sign | ((man | 0x800000) >> (126 - e)));
          else                  h = (uint16_t)(sign | ((e - 112) << 10) | (man >> 13));
          half [i * 4 + k] = h;
        }
      encode_image (GUID_ContainerFormatWmp, GUID_WICPixelFormat64bppRGBAHalf, cw, ch, cw * 8, half.data (), base + L".jxr");
      files.push_back (utf8 (base + L".jxr"));
    }
    out ["files"] = files;
  }

  // The picture to look at: smaller, by averaging
  const UINT pw = std::min <UINT> (cw, (UINT)max_width), ph = std::max <UINT> (1, (UINT)((u64)ch * pw / cw));
  const UINT stride = (pw * 3 + 3) & ~3u;
  std::vector <BYTE> thumb ((size_t)stride * ph);
  for (UINT y = 0; y < ph; ++y)
    for (UINT x = 0; x < pw; ++x)
    {
      const UINT x0 = (UINT)((u64)x * cw / pw), x1 = std::max (x0 + 1, (UINT)((u64)(x + 1) * cw / pw));
      const UINT y0 = (UINT)((u64)y * ch / ph), y1 = std::max (y0 + 1, (UINT)((u64)(y + 1) * ch / ph));
      unsigned s [3] = { }, n = 0;
      for (UINT yy = y0; yy < y1; ++yy)
        for (UINT xx = x0; xx < x1; ++xx, ++n)
          for (int k = 0; k < 3; ++k) s [k] += bgr [((size_t)yy * cw + xx) * 3 + k];
      for (int k = 0; k < 3; ++k) thumb [(size_t)y * stride + x * 3 + k] = (BYTE)(s [k] / n);
    }
  const std::vector <BYTE> png = encode_image (GUID_ContainerFormatPng, GUID_WICPixelFormat24bppBGR, pw, ph, stride, thumb.data (), L"");
  out ["picture"] = { { "width", pw }, { "height", ph },
                      { "shows", ! hdr ? "the screen as it is" :
                                 light == "peak" ? "the brightest part as white, so that nothing is cut off (darker than in the game)" :
                                                   "SDR white as white; brighter parts are cut off" } };

  // What is in front of the game, at a grid of points close to the edges too, where a taskbar would be: other windows are in the picture
  int covered = 0, points = 0;
  for (int gy = 0; gy < 20; ++gy)
    for (int gx = 0; gx < 20; ++gx, ++points)
    {
      const POINT p = { c.left + (LONG)(cw * (2 * gx + 1) / 40), c.top + (LONG)(ch * (2 * gy + 1) / 40) };
      HWND at = WindowFromPoint (p);
      if (at && GetAncestor (at, GA_ROOT) != w) ++covered;
    }
  out ["game_in_front"] = GetForegroundWindow () == w;
  if (covered) out ["warning"] = std::to_string (covered * 100 / points) + "% of the area is covered by other windows, which are in the picture";
  else if (GetForegroundWindow () != w) out ["note"] = "The game is not the foreground window; overlays that only show while it is may be missing";

  out ["__image"] = { { "mimeType", "image/png" }, { "data", base64 (png.data (), png.size ()) } };
  return out;
}
