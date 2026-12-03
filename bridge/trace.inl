// Traces calls to the game's DXGI swap chain and factory. Part of bridge.cpp.
//
// Replaces entries of their method tables (vtables) with functions that call the original one and note the call:
// what was passed, what came back, how long it took and who called. Present and GetBuffer, which come every frame,
// are only counted. Put back on stop and on disconnect; an entry that something else has changed since is left alone.

#include <intrin.h>

struct TraceCount { unsigned long long count = 0; double ms = 0, most = 0; std::map <std::string, unsigned long long> results; };

static SRWLOCK g_trace_lock = SRWLOCK_INIT;

static struct Trace
{
  bool                  on = false;
  LARGE_INTEGER         start = { }, freq = { };
  double                seconds = 0;
  std::vector <json>    events;
  unsigned long long    dropped = 0;
  std::map <std::string, TraceCount> counts; // Present, Present1 and GetBuffer, by arguments
} g_trace;

struct TraceSlot { void** table; int index; void* detour; void* original; const char* name; };
static std::vector <TraceSlot> g_trace_slots;

static double trace_ms (LARGE_INTEGER a, LARGE_INTEGER b) { return (double)(b.QuadPart - a.QuadPart) * 1000 / (double)g_trace.freq.QuadPart; }

static std::string hr_name (HRESULT hr)
{
  switch ((unsigned)hr)
  {
    case 0:          return "S_OK";
    case 1:          return "S_FALSE";
    case 0x087A0001: return "DXGI_STATUS_OCCLUDED";
    case 0x087A0008: return "DXGI_STATUS_MODE_CHANGE_IN_PROGRESS";
    case 0x887A0001: return "DXGI_ERROR_INVALID_CALL";
    case 0x887A0002: return "DXGI_ERROR_NOT_FOUND";
    case 0x887A0004: return "DXGI_ERROR_UNSUPPORTED";
    case 0x887A0005: return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887A0006: return "DXGI_ERROR_DEVICE_HUNG";
    case 0x887A0007: return "DXGI_ERROR_DEVICE_RESET";
    case 0x887A000A: return "DXGI_ERROR_WAS_STILL_DRAWING";
    case 0x887A0022: return "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
    case 0x80070057: return "E_INVALIDARG";
    case 0x8007000E: return "E_OUTOFMEMORY";
    case 0x80004002: return "E_NOINTERFACE";
  }
  char s [16];
  sprintf_s (s, "0x%08lX", (unsigned long)hr);
  return s;
}

static std::string present_flags (UINT f)
{
  static const std::pair <UINT, const char*> names [] = {
    { DXGI_PRESENT_TEST, "TEST" }, { DXGI_PRESENT_DO_NOT_SEQUENCE, "DO_NOT_SEQUENCE" }, { DXGI_PRESENT_RESTART, "RESTART" },
    { DXGI_PRESENT_DO_NOT_WAIT, "DO_NOT_WAIT" }, { DXGI_PRESENT_RESTRICT_TO_OUTPUT, "RESTRICT_TO_OUTPUT" },
    { DXGI_PRESENT_USE_DURATION, "USE_DURATION" }, { DXGI_PRESENT_ALLOW_TEARING, "ALLOW_TEARING" } };
  std::string s;
  for (auto& n : names) if (f & n.first) { s += (s.empty () ? "" : "|") + std::string (n.second); f &= ~n.first; }
  if (f) { char x [16]; sprintf_s (x, "0x%X", f); s += (s.empty () ? "" : "|") + std::string (x); }
  return s.empty () ? "0" : s;
}

static const char* color_space_name (DXGI_COLOR_SPACE_TYPE c)
{
  switch (c)
  {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:    return "RGB_FULL_G22_NONE_P709 (sRGB)";
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:    return "RGB_FULL_G10_NONE_P709 (scRGB)";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:  return "RGB_STUDIO_G22_NONE_P709";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020: return "RGB_STUDIO_G22_NONE_P2020";
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return "RGB_FULL_G2084_NONE_P2020 (HDR10)";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020: return "RGB_STUDIO_G2084_NONE_P2020";
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:   return "RGB_FULL_G22_NONE_P2020";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P709:  return "RGB_STUDIO_G24_NONE_P709";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P2020: return "RGB_STUDIO_G24_NONE_P2020";
    default:                                         return "other";
  }
}

static const char* effect_name (DXGI_SWAP_EFFECT e)
{
  static const char* names [] = { "Discard", "Sequential", "?", "FlipSequential", "FlipDiscard" };
  return (unsigned)e < 5 ? names [e] : "?";
}

static bool trace_recording (LARGE_INTEGER* now)
{
  QueryPerformanceCounter (now);
  return g_trace.on && trace_ms (g_trace.start, *now) < g_trace.seconds * 1000;
}

// A call with its arguments. Any thread of the game; never throws into it
static void trace_call (const char* call, json args, HRESULT hr, LARGE_INTEGER began, void* caller, bool has_result = true)
{
  try
  {
    LARGE_INTEGER now;
    QueryPerformanceCounter (&now);
    AcquireSRWLockExclusive (&g_trace_lock);
    if (g_trace.on && trace_ms (g_trace.start, began) < g_trace.seconds * 1000)
    {
      if (g_trace.events.size () < 5000)
      {
        json e = { { "t_ms", (double)(long long)(trace_ms (g_trace.start, began) * 100) / 100 }, { "call", call },
                   { "thread", GetCurrentThreadId () }, { "caller", (unsigned long long)(uintptr_t)caller },
                   { "ms", (double)(long long)(trace_ms (began, now) * 100) / 100 } };
        if (! args.is_null ()) e ["args"]   = std::move (args);
        if (has_result)        e ["result"] = hr_name (hr);
        g_trace.events.push_back (std::move (e));
      }
      else ++g_trace.dropped;
    }
    ReleaseSRWLockExclusive (&g_trace_lock);
  }
  catch (...) { }
}

// Calls that come every frame: counted by their arguments
static void trace_count (const std::string& key, HRESULT hr, LARGE_INTEGER began)
{
  try
  {
    LARGE_INTEGER now;
    QueryPerformanceCounter (&now);
    AcquireSRWLockExclusive (&g_trace_lock);
    if (g_trace.on && trace_ms (g_trace.start, began) < g_trace.seconds * 1000)
    {
      TraceCount& c = g_trace.counts [key];
      const double ms = trace_ms (began, now);
      ++c.count;
      c.ms  += ms;
      c.most = std::max (c.most, ms);
      ++c.results [hr_name (hr)];
    }
    ReleaseSRWLockExclusive (&g_trace_lock);
  }
  catch (...) { }
}

// ---- The functions that take the place of the originals ----

#define TRACE_ORIGINAL(name, ret, ...) using name##_t = ret (STDMETHODCALLTYPE *)(__VA_ARGS__); static name##_t o_##name;

TRACE_ORIGINAL (Present,               HRESULT, IDXGISwapChain*, UINT, UINT)
TRACE_ORIGINAL (GetBuffer,             HRESULT, IDXGISwapChain*, UINT, REFIID, void**)
TRACE_ORIGINAL (SetFullscreenState,    HRESULT, IDXGISwapChain*, BOOL, IDXGIOutput*)
TRACE_ORIGINAL (ResizeBuffers,         HRESULT, IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT)
TRACE_ORIGINAL (ResizeTarget,          HRESULT, IDXGISwapChain*, const DXGI_MODE_DESC*)
TRACE_ORIGINAL (Present1,              HRESULT, IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*)
TRACE_ORIGINAL (SetSourceSize,         HRESULT, IDXGISwapChain2*, UINT, UINT)
TRACE_ORIGINAL (SetMaximumFrameLatency,HRESULT, IDXGISwapChain2*, UINT)
TRACE_ORIGINAL (SetColorSpace1,        HRESULT, IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE)
TRACE_ORIGINAL (ResizeBuffers1,        HRESULT, IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*)
TRACE_ORIGINAL (SetHDRMetaData,        HRESULT, IDXGISwapChain4*, DXGI_HDR_METADATA_TYPE, UINT, void*)
TRACE_ORIGINAL (MakeWindowAssociation, HRESULT, IDXGIFactory*, HWND, UINT)
TRACE_ORIGINAL (CreateSwapChain,       HRESULT, IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**)
TRACE_ORIGINAL (CreateSwapChainForHwnd,HRESULT, IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**)

static HRESULT STDMETHODCALLTYPE t_Present (IDXGISwapChain* s, UINT sync, UINT flags)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_Present (s, sync, flags);
  if (rec) trace_count ("Present sync=" + std::to_string (sync) + " flags=" + present_flags (flags), hr, a);
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_Present1 (IDXGISwapChain1* s, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_Present1 (s, sync, flags, p);
  if (rec) trace_count ("Present1 sync=" + std::to_string (sync) + " flags=" + present_flags (flags) +
                        (p && p->DirtyRectsCount ? " dirty_rects" : ""), hr, a);
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_GetBuffer (IDXGISwapChain* s, UINT i, REFIID riid, void** out)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_GetBuffer (s, i, riid, out);
  if (rec) trace_count ("GetBuffer " + std::to_string (i), hr, a);
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_SetFullscreenState (IDXGISwapChain* s, BOOL full, IDXGIOutput* output)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_SetFullscreenState (s, full, output);
  if (rec) trace_call ("SetFullscreenState", { { "fullscreen", full != FALSE }, { "output", output != nullptr } }, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_ResizeBuffers (IDXGISwapChain* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_ResizeBuffers (s, n, w, h, f, flags);
  if (rec) trace_call ("ResizeBuffers", { { "buffers", n }, { "width", w }, { "height", h }, { "format", format_name (f) }, { "flags", flags } }, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_ResizeBuffers1 (IDXGISwapChain3* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* masks, IUnknown* const* queues)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_ResizeBuffers1 (s, n, w, h, f, flags, masks, queues);
  if (rec) trace_call ("ResizeBuffers1", { { "buffers", n }, { "width", w }, { "height", h }, { "format", format_name (f) }, { "flags", flags } }, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_ResizeTarget (IDXGISwapChain* s, const DXGI_MODE_DESC* d)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_ResizeTarget (s, d);
  json args;
  if (rec && d) args = { { "width", d->Width }, { "height", d->Height }, { "format", format_name (d->Format) },
                         { "refresh_hz", d->RefreshRate.Denominator ? (double)d->RefreshRate.Numerator / d->RefreshRate.Denominator : 0.0 } };
  if (rec) trace_call ("ResizeTarget", args, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_SetSourceSize (IDXGISwapChain2* s, UINT w, UINT h)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_SetSourceSize (s, w, h);
  if (rec) trace_call ("SetSourceSize", { { "width", w }, { "height", h } }, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_SetMaximumFrameLatency (IDXGISwapChain2* s, UINT n)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_SetMaximumFrameLatency (s, n);
  if (rec) trace_call ("SetMaximumFrameLatency", { { "frames", n } }, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_SetColorSpace1 (IDXGISwapChain3* s, DXGI_COLOR_SPACE_TYPE c)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_SetColorSpace1 (s, c);
  if (rec) trace_call ("SetColorSpace1", { { "color_space", color_space_name (c) }, { "id", (int)c } }, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_SetHDRMetaData (IDXGISwapChain4* s, DXGI_HDR_METADATA_TYPE type, UINT size, void* data)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_SetHDRMetaData (s, type, size, data);
  if (rec)
  {
    json args = { { "type", type == DXGI_HDR_METADATA_TYPE_NONE ? "NONE" : type == DXGI_HDR_METADATA_TYPE_HDR10 ? "HDR10" : "HDR10+" } };
    if (type == DXGI_HDR_METADATA_TYPE_HDR10 && data && size >= sizeof (DXGI_HDR_METADATA_HDR10))
    {
      const auto& m = *(const DXGI_HDR_METADATA_HDR10 *)data;
      args ["max_mastering_nits"]     = m.MaxMasteringLuminance;
      args ["min_mastering_nits"]     = (double)m.MinMasteringLuminance / 10000;
      args ["max_content_light_level"] = m.MaxContentLightLevel;
      args ["max_frame_average_light_level"] = m.MaxFrameAverageLightLevel;
      args ["white_point"]  = { m.WhitePoint   [0] / 50000.0, m.WhitePoint   [1] / 50000.0 };
      args ["red_primary"]  = { m.RedPrimary   [0] / 50000.0, m.RedPrimary   [1] / 50000.0 };
    }
    trace_call ("SetHDRMetaData", args, hr, a, _ReturnAddress ());
  }
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_MakeWindowAssociation (IDXGIFactory* f, HWND w, UINT flags)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  const HRESULT hr = o_MakeWindowAssociation (f, w, flags);
  if (rec)
  {
    std::string s;
    if (flags & DXGI_MWA_NO_WINDOW_CHANGES) s += "NO_WINDOW_CHANGES|";
    if (flags & DXGI_MWA_NO_ALT_ENTER)      s += "NO_ALT_ENTER|";
    if (flags & DXGI_MWA_NO_PRINT_SCREEN)   s += "NO_PRINT_SCREEN|";
    if (! s.empty ()) s.pop_back ();
    trace_call ("MakeWindowAssociation", { { "window", (unsigned long long)(uintptr_t)w }, { "flags", s.empty () ? "0" : s } }, hr, a, _ReturnAddress ());
  }
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_CreateSwapChain (IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  json args;
  if (rec && d) args = { { "width", d->BufferDesc.Width }, { "height", d->BufferDesc.Height }, { "format", format_name (d->BufferDesc.Format) },
                         { "buffers", d->BufferCount }, { "effect", effect_name (d->SwapEffect) }, { "windowed", d->Windowed != FALSE },
                         { "flags", d->Flags }, { "window", (unsigned long long)(uintptr_t)d->OutputWindow } };
  const HRESULT hr = o_CreateSwapChain (f, dev, d, out);
  if (rec) trace_call ("CreateSwapChain", args, hr, a, _ReturnAddress ());
  return hr;
}

static HRESULT STDMETHODCALLTYPE t_CreateSwapChainForHwnd (IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out)
{
  LARGE_INTEGER a; const bool rec = trace_recording (&a);
  json args;
  if (rec && d)
  {
    args = { { "width", d->Width }, { "height", d->Height }, { "format", format_name (d->Format) }, { "buffers", d->BufferCount },
             { "effect", effect_name (d->SwapEffect) }, { "flags", d->Flags }, { "window", (unsigned long long)(uintptr_t)w } };
    if (fs) args ["fullscreen_desc"] = { { "windowed", fs->Windowed != FALSE },
                                         { "refresh_hz", fs->RefreshRate.Denominator ? (double)fs->RefreshRate.Numerator / fs->RefreshRate.Denominator : 0.0 } };
  }
  const HRESULT hr = o_CreateSwapChainForHwnd (f, dev, w, d, fs, o, out);
  if (rec) trace_call ("CreateSwapChainForHwnd", args, hr, a, _ReturnAddress ());
  return hr;
}

// ---- Putting them in and back ----

// Only from the bridge's own thread, which also holds the pipe: no two of these at once
static bool trace_patch (void* object, int index, void* detour, void** original, const char* name)
{
  void** table = *(void***)object;
  for (auto& s : g_trace_slots) if (s.table == table && s.index == index) return true; // Already
  if (table [index] == detour) return true;

  DWORD old;
  if (! VirtualProtect (&table [index], sizeof (void *), PAGE_READWRITE, &old)) return false;
  *original = table [index];
  MemoryBarrier ();
  InterlockedExchangePointer (&table [index], detour);
  VirtualProtect (&table [index], sizeof (void *), old, &old);
  g_trace_slots.push_back ({ table, index, detour, *original, name });
  return true;
}

static json trace_unpatch (void)
{
  json left = json::array ();
  for (auto& s : g_trace_slots)
  {
    if (s.table [s.index] != s.detour) { left.push_back (s.name); continue; } // Something else changed it since
    DWORD old;
    if (! VirtualProtect (&s.table [s.index], sizeof (void *), PAGE_READWRITE, &old)) { left.push_back (s.name); continue; }
    InterlockedExchangePointer (&s.table [s.index], s.original);
    VirtualProtect (&s.table [s.index], sizeof (void *), old, &old);
  }
  // The originals stay where they are: a game thread may still be in one of the functions above
  g_trace_slots.clear ();
  AcquireSRWLockExclusive (&g_trace_lock);
  g_trace.on = false;
  ReleaseSRWLockExclusive (&g_trace_lock);
  return left;
}

static json trace_report (size_t from, size_t limit)
{
  AcquireSRWLockExclusive (&g_trace_lock);
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  const double elapsed = g_trace.on ? trace_ms (g_trace.start, now) : 0;

  json events = json::array ();
  size_t i = from;
  for (; i < g_trace.events.size () && events.size () < limit; ++i) events.push_back (g_trace.events [i]);

  json counts = json::array ();
  for (auto& c : g_trace.counts)
  {
    json results = json::object ();
    for (auto& r : c.second.results) results [r.first] = r.second;
    counts.push_back ({ { "call", c.first }, { "count", c.second.count },
                        { "average_ms", (double)(long long)(c.second.ms / (double)c.second.count * 1000) / 1000 },
                        { "most_ms", (double)(long long)(c.second.most * 1000) / 1000 }, { "results", results } });
  }

  json r = { { "recording", g_trace.on && elapsed < g_trace.seconds * 1000 }, { "events", events }, { "total_events", g_trace.events.size () },
             { "counts", counts } };
  if (i < g_trace.events.size ()) r ["next_from"] = i;
  if (g_trace.dropped)            r ["dropped"]   = g_trace.dropped;
  ReleaseSRWLockExclusive (&g_trace_lock);

  json patched = json::array ();
  for (auto& s : g_trace_slots) patched.push_back (s.name);
  r ["patched"] = patched;
  return r;
}

static json op_trace (const json& q)
{
  const std::string action = q.value ("action", "start");

  if (action == "start")
  {
    auto get = (IUnknown* (__stdcall*)(void))nullptr;
    for (auto n : { "?SK_Render_GetSwapChain@@YAPEAUIUnknown@@XZ", "?SK_Render_GetSwapChain@@YGPAUIUnknown@@XZ", "SK_Render_GetSwapChain" })
      if (! get) get = (IUnknown* (__stdcall*)(void))GetProcAddress (g_sk, n);
    IUnknown* chain = get ? get () : nullptr;

    IDXGISwapChain* sc = nullptr;
    if (! chain || FAILED (chain->QueryInterface (&sc)) || ! sc)
      throw Error { "The game has no DXGI swap chain that Special K knows of (yet): only D3D10, D3D11 and D3D12 games can be traced" };

    trace_unpatch ();
    AcquireSRWLockExclusive (&g_trace_lock);
    g_trace.events.clear ();
    g_trace.counts.clear ();
    g_trace.dropped = 0;
    g_trace.seconds = std::clamp (q.value ("seconds", 10.0), 0.1, 300.0);
    QueryPerformanceFrequency (&g_trace.freq);
    QueryPerformanceCounter   (&g_trace.start);
    ReleaseSRWLockExclusive (&g_trace_lock);

    json failed = json::array ();
    auto slot = [&](void* object, int index, void* detour, void** original, const char* name)
    { if (! trace_patch (object, index, detour, original, name)) failed.push_back (name); };

    // Indexes in the method tables, from dxgi.h and dxgi1_2..6.h. Each is only used if the object has that interface
    slot (sc,  8, (void *)t_Present,            (void **)&o_Present,            "Present");
    slot (sc,  9, (void *)t_GetBuffer,          (void **)&o_GetBuffer,          "GetBuffer");
    slot (sc, 10, (void *)t_SetFullscreenState, (void **)&o_SetFullscreenState, "SetFullscreenState");
    slot (sc, 13, (void *)t_ResizeBuffers,      (void **)&o_ResizeBuffers,      "ResizeBuffers");
    slot (sc, 14, (void *)t_ResizeTarget,       (void **)&o_ResizeTarget,       "ResizeTarget");
    auto has = [&](REFIID iid) { IUnknown* p = nullptr; const bool ok = SUCCEEDED (sc->QueryInterface (iid, (void **)&p)) && p; if (p) p->Release (); return ok; };
    if (has (__uuidof (IDXGISwapChain1))) slot (sc, 22, (void *)t_Present1, (void **)&o_Present1, "Present1");
    if (has (__uuidof (IDXGISwapChain2)))
    {
      slot (sc, 29, (void *)t_SetSourceSize,          (void **)&o_SetSourceSize,          "SetSourceSize");
      slot (sc, 31, (void *)t_SetMaximumFrameLatency, (void **)&o_SetMaximumFrameLatency, "SetMaximumFrameLatency");
    }
    if (has (__uuidof (IDXGISwapChain3)))
    {
      slot (sc, 38, (void *)t_SetColorSpace1, (void **)&o_SetColorSpace1, "SetColorSpace1");
      slot (sc, 39, (void *)t_ResizeBuffers1, (void **)&o_ResizeBuffers1, "ResizeBuffers1");
    }
    if (has (__uuidof (IDXGISwapChain4))) slot (sc, 40, (void *)t_SetHDRMetaData, (void **)&o_SetHDRMetaData, "SetHDRMetaData");

    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED (sc->GetParent (IID_PPV_ARGS (&factory))) && factory)
    {
      slot (factory,  8, (void *)t_MakeWindowAssociation, (void **)&o_MakeWindowAssociation, "MakeWindowAssociation");
      slot (factory, 10, (void *)t_CreateSwapChain,       (void **)&o_CreateSwapChain,       "CreateSwapChain");
      IDXGIFactory2* f2 = nullptr;
      if (SUCCEEDED (factory->QueryInterface (&f2)) && f2)
      {
        slot (factory, 15, (void *)t_CreateSwapChainForHwnd, (void **)&o_CreateSwapChainForHwnd, "CreateSwapChainForHwnd");
        f2->Release ();
      }
      factory->Release ();
    }
    sc->Release ();

    AcquireSRWLockExclusive (&g_trace_lock);
    g_trace.on = true;
    ReleaseSRWLockExclusive (&g_trace_lock);
    audit ("trace started for " + std::to_string ((int)g_trace.seconds) + " s");

    json r = trace_report (0, 0);
    r.erase ("events");
    if (! failed.empty ()) r ["not_patched"] = failed;
    return r;
  }

  if (action == "read") return trace_report ((size_t)std::max (q.value ("from", 0), 0), (size_t)std::clamp (q.value ("limit", 200), 0, 5000));

  if (action == "stop")
  {
    json r = trace_report ((size_t)std::max (q.value ("from", 0), 0), (size_t)std::clamp (q.value ("limit", 200), 0, 5000));
    const json left = trace_unpatch ();
    r ["patched"]   = json::array ();
    r ["recording"] = false;
    if (! left.empty ()) r ["left_in_place"] = left;
    audit ("trace stopped");
    return r;
  }

  throw Error { "action must be start, read or stop" };
}
