// Tools that find and test addresses in the game's memory. Part of server.cpp.
//
// Everything here reads from outside, through a handle that can only read. Writing goes
// through the bridge, which keeps the old bytes and puts them back.

// ---- Reading ---------------------------------------------------------------------

using u64 = unsigned long long;

struct Mod { wstring path; string name; u64 base = 0, size = 0; };

static string hex_text (u64 v)
{
  char s [32];
  sprintf_s (s, "0x%llx", v);
  return s;
}

static string hex_bytes (const BYTE* p, size_t n)
{
  string s;
  char   c [4];
  for (size_t i = 0; i < n; ++i) { sprintf_s (c, "%02x", p [i]); s += c; }
  return s;
}

static std::vector <Mod> mapped (DWORD pid)
{
  std::vector <Mod> list;
  HANDLE snap = INVALID_HANDLE_VALUE;

  for (int i = 0; i < 20 && snap == INVALID_HANDLE_VALUE; ++i)
  {
    snap = CreateToolhelp32Snapshot (TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE && GetLastError () != ERROR_BAD_LENGTH) return list;
  }

  MODULEENTRY32W e = { sizeof (e) };
  if (snap != INVALID_HANDLE_VALUE)
  {
    if (Module32FirstW (snap, &e))
      do list.push_back ({ e.szExePath, utf8 (e.szModule), (u64)(uintptr_t)e.modBaseAddr, e.modBaseSize });
      while (Module32NextW (snap, &e));
    CloseHandle (snap);
  }
  return list;
}

// What it takes to read and to resolve addresses; a copy can be used on another thread
struct Reader
{
  HANDLE            process = nullptr;
  bool              x64     = true;
  std::vector <Mod> mods;   // The exe first

  bool read (u64 address, void* to, size_t bytes) const
  {
    SIZE_T n = 0;
    return (x64 || address + bytes <= 0x100000000ull) &&
           ReadProcessMemory (process, (LPCVOID)(uintptr_t)address, to, bytes, &n) && n == bytes;
  }

  u64 pointer (u64 address) const
  {
    u64 v = 0;
    if (! read (address, &v, x64 ? 8 : 4)) throw Error { "Not readable: " + text (address) };
    return v;
  }

  const Mod* module_at (u64 address) const
  {
    for (auto& m : mods) if (address >= m.base && address < m.base + m.size) return &m;
    return nullptr;
  }

  const Mod& module (const string& name) const
  {
    const string n = lower (name);
    if (mods.empty ())              throw Error { "The game's modules cannot be listed" };
    if (n == "exe" || n.empty ())   return mods [0];
    for (auto& m : mods)
      if (lower (m.name) == n || lower (m.name) == n + ".dll" || lower (m.name) == n + ".exe" || (n == "sk" && is_special_k (m.path)))
        return m;
    throw Error { "No module " + name + " is loaded in the game" };
  }

  // exe+1234, module.dll+1234 or a plain address
  string text (u64 address) const
  {
    if (const Mod* m = module_at (address))
      return (m == mods.data () ? string ("exe") : m->name) + "+" + hex_text (address - m->base);
    return hex_text (address);
  }
};

// Numbers are hexadecimal, with or without 0x. "exe" is the game, "sk" is Special K, and
// [ ] reads a pointer: [[exe+1000]+18]+4
struct Expression
{
  const Reader& r;
  const char*   p;

  [[noreturn]] void bad (void) const { throw Error { string ("Not a valid address, from \"") + p + "\". Example: [exe+1234]+18" }; }
  void skip (void) { while (*p == ' ') ++p; }

  u64 term (void)
  {
    skip ();

    if (*p == '[')
    {
      ++p;
      const u64 a = sum ();
      if (*p != ']') bad ();
      ++p;
      return r.pointer (a);
    }

    string word;
    if (*p == '"') { for (++p; *p && *p != '"'; ++p) word += *p; if (! *p) bad (); ++p; return r.module (word).base; }
    while (isalnum ((unsigned char)*p) || *p == '_' || *p == '.' || *p == '`') { if (*p != '`') word += *p; ++p; }
    if (word.empty ()) bad ();

    const string digits = word.size () > 2 && word [0] == '0' && (word [1] == 'x' || word [1] == 'X') ? word.substr (2) : word;
    if (digits.size () <= 16 && digits.find_first_not_of ("0123456789abcdefABCDEF") == string::npos)
      return strtoull (digits.c_str (), nullptr, 16);

    return r.module (word).base;
  }

  u64 sum (void)
  {
    u64 v = term ();
    for (skip (); *p == '+' || *p == '-'; skip ())
    {
      const char op = *p++;
      const u64  t  = term ();
      v = op == '+' ? v + t : v - t;
    }
    return r.x64 ? v : v & 0xFFFFFFFF;
  }
};

static u64 resolve (const Reader& r, const string& text)
{
  Expression e { r, text.c_str () };
  const u64  v = e.sum ();
  if (*e.p) e.bad ();
  return v;
}

// Lets the assembler (x86.inl) use module names, as in addresses
static x86::Options asm_options (const Reader& r)
{
  x86::Options o;
  o.x64  = r.x64;
  o.name = [&r](const string& name, u64* v)
  {
    try { *v = r.module (name).base; return true; }
    catch (const Error&) { return false; }
  };
  return o;
}

static std::vector <BYTE> assemble (const Reader& r, const string& text, u64 at, std::vector <x86::Listed>* list = nullptr)
{
  std::vector <BYTE> b;
  string why;
  if (! x86::assemble (asm_options (r), text, at, &b, list, &why)) throw Error { "Cannot assemble: " + why };
  if (b.empty ()) throw Error { "There is no code to assemble" };
  return b;
}

static bool bridge_has (const char* feature)
{
  for (auto& f : g_game.hello.value ("features", json::array ())) if (f == feature) return true;
  return false;
}

static const std::map <string, int>& type_sizes (void)
{
  static const std::map <string, int> t = { { "u8", 1 }, { "i8", 1 }, { "u16", 2 }, { "i16", 2 }, { "u32", 4 }, { "i32", 4 },
                                            { "u64", 8 }, { "i64", 8 }, { "f32", 4 }, { "f64", 8 }, { "ptr", 0 } };
  return t;
}

static int size_of (const Reader& r, const string& type)
{
  auto it = type_sizes ().find (type);
  if (it == type_sizes ().end ()) throw Error { "Unknown type " + type + ": use u8 i8 u16 i16 u32 i32 u64 i64 f32 f64 ptr" };
  return it->second ? it->second : r.x64 ? 8 : 4;
}

static json value_json (const Reader& r, const string& type, const BYTE* p)
{
  auto get = [&](auto v) { memcpy (&v, p, sizeof (v)); return v; };
  auto real = [](double v) { if (v == v && v - v == 0) return json (v); return json (v != v ? "nan" : v > 0 ? "inf" : "-inf"); };

  if (type == "u8")  return (unsigned)get (BYTE ());
  if (type == "i8")  return (int)get ((signed char)0);
  if (type == "u16") return get ((unsigned short)0);
  if (type == "i16") return get (short ());
  if (type == "u32") return get (0u);
  if (type == "i32") return get (0);
  if (type == "u64") return get (0ull);
  if (type == "i64") return get (0ll);
  if (type == "f32") return real (get (0.f));
  if (type == "f64") return real (get (0.0));
  return r.x64 ? r.text (get (0ull)) : r.text (get (0u));
}

// The bytes of a value to write
static std::vector <BYTE> value_bytes (const Reader& r, const string& type, const json& v)
{
  std::vector <BYTE> b ((size_t)size_of (r, type));
  auto put = [&](auto x) { memcpy (b.data (), &x, b.size ()); };
  const string text = v.is_string () ? v.get <string> () : v.dump ();
  char*        end  = nullptr;
  errno = 0;

  if (type == "f32" || type == "f64")
  {
    const double x = strtod (text.c_str (), &end);
    if (type == "f32") put ((float)x); else put (x);
  }
  else if (type == "ptr") { const u64 x = resolve (r, text); put (x); return b; }
  else if (type [0] == 'i')
  {
    const long long x = strtoll (text.c_str (), &end, 0), top = b.size () == 8 ? LLONG_MAX : (1ll << (b.size () * 8 - 1)) - 1;
    if (x > top || x < -top - 1) errno = ERANGE;
    put (x);
  }
  else
  {
    const u64 x = strtoull (text.c_str (), &end, 0);
    if (text.find ('-') != string::npos || (b.size () < 8 && x >> (b.size () * 8))) errno = ERANGE;
    put (x);
  }

  if (errno || ! end || end == text.c_str () || *end) throw Error { "Not a valid " + type + ": " + text };
  return b;
}

static Reader reader (void)
{
  require (MEMORY, "Reading the game's memory");

  if (! g_game.memory)
  {
    g_game.memory = OpenProcess (PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, g_game.pid);
    if (! g_game.memory) throw Error { "The game's memory cannot be opened for reading" };
  }

  Reader r;
  r.process = g_game.memory;
  r.x64     = g_game.hello.value ("bits", 64) == 64;
  r.mods    = mapped (g_game.pid);
  if (r.mods.empty ()) throw Error { "The game's modules cannot be listed" };
  return r;
}

// "address:type" or "address:type:count"
struct Item { string text, address, type; int count = 1; };

static Item item_of (const Reader& r, const string& s)
{
  Item i { s };
  const size_t a = s.find (':');
  i.address = s.substr (0, a);
  i.type    = "u32";
  if (a != string::npos)
  {
    const size_t b = s.find (':', a + 1);
    i.type = s.substr (a + 1, b == string::npos ? b : b - a - 1);
    if (b != string::npos) i.count = atoi (s.c_str () + b + 1);
  }
  size_of (r, i.type);
  if (i.count < 1 || i.count > 1024) throw Error { "The count must be 1 to 1024: " + s };
  return i;
}

static std::vector <string> strings_of (const json& a, const char* key, size_t most)
{
  std::vector <string> list;
  if (a.at (key).is_string ()) // From the command line
  {
    string all = a [key], one;
    for (char c : all + ",") if (c == ',') { if (! one.empty ()) list.push_back (one); one.clear (); } else one += c;
  }
  else list = a [key].get <std::vector <string>> ();

  if (list.empty () || list.size () > most) throw Error { string (key) + " must have 1 to " + std::to_string (most) + " entries" };
  return list;
}

static json tool_read (const json& a)
{
  const Reader r = reader ();
  json out = json::array ();

  for (auto& s : strings_of (a, "items", 256))
  {
    json j = { { "item", s } };
    try
    {
      const Item i    = item_of (r, s);
      const u64  at   = resolve (r, i.address);
      const int  size = size_of (r, i.type);
      std::vector <BYTE> b ((size_t)size * i.count);

      j ["address"] = hex_text (at);
      if (r.module_at (at)) j ["at"] = r.text (at);
      if (! r.read (at, b.data (), b.size ())) throw Error { "Not readable" };

      if (i.count == 1) j ["value"] = value_json (r, i.type, b.data ());
      else
      {
        j ["values"] = json::array ();
        for (int k = 0; k < i.count; ++k) j ["values"].push_back (value_json (r, i.type, b.data () + k * size));
      }
    }
    catch (const Error& e) { j ["error"] = e.text; }
    out.push_back (j);
  }
  return { { "items", out } };
}

static json tool_write (const json& a)
{
  require (FULL, "Writing to the game's memory");
  const Reader r = reader ();

  if (! a.at ("writes").is_array () || a ["writes"].empty () || a ["writes"].size () > 64) throw Error { "writes must have 1 to 64 entries" };

  json list = json::array ();
  std::vector <string> types, texts;

  for (auto& w : a ["writes"])
  {
    for (auto& x : w.items ())
      if (x.key () != "at" && x.key () != "type" && x.key () != "value") throw Error { "Unknown key " + x.key () + " in writes" };

    const string type = w.value ("type", "u32");
    std::vector <BYTE> b;
    const u64 at = resolve (r, w.at ("at"));
    bool code = false;

    if (type == "asm")
    {
      if (! bridge_has ("code_write")) throw Error { "The game has an older bridge, which cannot write code safely; restart the game" };
      b = assemble (r, w.at ("value").get <string> (), at);
      if (b.size () > 256) throw Error { "At most 256 bytes at a time: for longer code, use sk_patch" };
      code = true;
    }
    else if (type == "bytes")
    {
      string h;
      for (char c : w.at ("value").get <string> ()) if (c != ' ') h += c;
      if (h.empty () || h.size () % 2 || h.size () > 512 || h.find_first_not_of ("0123456789abcdefABCDEF") != string::npos)
        throw Error { "bytes must be 1 to 256 hexadecimal bytes" };
      for (size_t i = 0; i < h.size (); i += 2) b.push_back ((BYTE)strtoul (h.substr (i, 2).c_str (), nullptr, 16));
    }
    else b = value_bytes (r, type, w.at ("value"));

    json one = { { "address", hex_text (at) }, { "bytes", hex_bytes (b.data (), b.size ()) } };
    if (code) one ["code"] = true;
    list.push_back (one);
    types.push_back (type);
    texts.push_back (r.text (at));
  }

  json out = ask_bridge ({ { "op", "poke" }, { "writes", list } });

  // As values rather than bytes
  for (size_t i = 0; i < out ["writes"].size (); ++i)
  {
    json& w = out ["writes"] [i];
    w ["at"] = texts [i];
    if (types [i] == "bytes" || types [i] == "asm") continue;
    for (auto key : { "before", "after" })
    {
      if (! w.contains (key)) continue;
      const string h = w [key];
      std::vector <BYTE> b;
      for (size_t k = 0; k < h.size (); k += 2) b.push_back ((BYTE)strtoul (h.substr (k, 2).c_str (), nullptr, 16));
      w [key] = value_json (r, types [i], b.data ());
    }
  }
  out ["note"] = "Put back on sk_detach, on sk_restore, and when the assistant disconnects, unless something else has changed it since";
  return out;
}

// ---- Module images ---------------------------------------------------------------

struct Section { string name; u64 rva, size; bool code, writable; };

// A module as it is laid out in memory, from the game or from a file
struct Image
{
  u64    base = 0, preferred = 0, size = 0;
  bool   x64  = true;
  string name;
  std::vector <BYTE>    b;
  std::vector <Section> sections;
  u64    exceptions = 0, exceptions_size = 0;

  template <typename T> T at (u64 rva) const { T v { }; if (rva + sizeof (T) <= b.size ()) memcpy (&v, b.data () + rva, sizeof (T)); return v; }

  const Section* section (u64 rva) const
  {
    for (auto& s : sections) if (rva >= s.rva && rva < s.rva + s.size) return &s;
    return nullptr;
  }

  void parse (void)
  {
    const u64 pe = at <DWORD> (0x3C);
    if (at <WORD> (0) != 0x5A4D || at <DWORD> (pe) != 0x4550) throw Error { "Not a valid module: " + name };

    const u64 opt = pe + 24;
    x64       = at <WORD> (opt) == 0x20B;
    preferred = x64 ? at <u64> (opt + 24) : at <DWORD> (opt + 28);
    size      = at <DWORD> (opt + 56);

    const u64 dirs = opt + (x64 ? 112 : 96);
    if (x64) { exceptions = at <DWORD> (dirs + 24); exceptions_size = at <DWORD> (dirs + 28); }

    u64 h = opt + at <WORD> (pe + 20);
    for (int n = at <WORD> (pe + 6); n > 0; --n, h += 40)
    {
      char s [9] = { };
      if (h + 40 > b.size ()) break;
      memcpy (s, b.data () + h, 8);
      const DWORD flags = at <DWORD> (h + 36);
      const u64   rva   = at <DWORD> (h + 12), bytes = at <DWORD> (h + 8) ? at <DWORD> (h + 8) : at <DWORD> (h + 16);
      sections.push_back ({ s, rva, bytes, (flags & IMAGE_SCN_MEM_EXECUTE) != 0, (flags & IMAGE_SCN_MEM_WRITE) != 0 });
    }
  }

  // The part of a function that holds it, as its unwind data has it (64-bit); a function can be split in parts, each of
  // which starts with an instruction. False if not known
  bool code_range (u64 rva, u64* begin, u64* end) const
  {
    if (! x64 || ! exceptions) return false;
    u64 lo = 0, hi = exceptions_size / 12;
    while (lo < hi)
    {
      const u64 mid = (lo + hi) / 2, e = exceptions + mid * 12;
      if      (rva <  at <DWORD> (e))     hi = mid;
      else if (rva >= at <DWORD> (e + 4)) lo = mid + 1;
      else { *begin = at <DWORD> (e); *end = at <DWORD> (e + 4); return true; }
    }
    return false;
  }

  // The start of the function that holds it, or 0 if that is not known
  u64 function (u64 rva) const
  {
    if (! x64 || ! exceptions) return 0;

    u64 lo = 0, hi = exceptions_size / 12;
    while (lo < hi)
    {
      const u64 mid = (lo + hi) / 2, e = exceptions + mid * 12;
      if      (rva <  at <DWORD> (e))     hi = mid;
      else if (rva >= at <DWORD> (e + 4)) lo = mid + 1;
      else
      {
        // Part of another function?
        u64 entry = e;
        for (int i = 0; i < 32; ++i)
        {
          const u64 info = at <DWORD> (entry + 8);
          if (! (at <BYTE> (info) >> 3 & UNW_FLAG_CHAININFO)) break;
          entry = info + 4 + ((at <BYTE> (info + 2) + 1) & ~1) * 2;
        }
        return at <DWORD> (entry);
      }
    }
    return 0;
  }
};

static Image live_image (const Reader& r, const Mod& m)
{
  Image i;
  i.base = m.base;
  i.name = m.name;
  i.b.resize ((size_t)m.size);

  if (! r.read (m.base, i.b.data (), i.b.size ()))
    for (u64 o = 0; o < m.size; o += 4096) // Some pages may not be readable
      r.read (m.base + o, i.b.data () + o, (size_t)std::min <u64> (4096, m.size - o));

  i.parse ();
  return i;
}

static Image file_image (const wstring& path)
{
  HANDLE f = CreateFileW (path.c_str (), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) throw Error { "Cannot open " + utf8 (path) };

  LARGE_INTEGER size = { };
  GetFileSizeEx (f, &size);
  std::vector <BYTE> raw ((size_t)std::clamp (size.QuadPart, 0ll, 1ll << 30));
  DWORD n = 0;
  const BOOL ok = ReadFile (f, raw.data (), (DWORD)raw.size (), &n, nullptr);
  CloseHandle (f);
  if (! ok || n != raw.size ()) throw Error { "Cannot read " + utf8 (path) };

  Image head;
  head.name = utf8 (file_of (path));
  head.b    = raw;
  head.parse ();
  if (! head.size || head.size > (1ull << 30)) throw Error { "Not a valid module: " + head.name };

  Image i = head;
  i.base  = head.preferred;
  i.b.assign ((size_t)head.size, 0);

  const u64 pe = head.at <DWORD> (0x3C);
  u64       h  = pe + 24 + head.at <WORD> (pe + 20);
  memcpy (i.b.data (), raw.data (), std::min <size_t> ({ raw.size (), i.b.size (), head.at <DWORD> (pe + 24 + 60) }));
  for (size_t k = 0; k < head.sections.size (); ++k, h += 40)
  {
    const u64 rva = head.at <DWORD> (h + 12), bytes = head.at <DWORD> (h + 16), from = head.at <DWORD> (h + 20);
    if (from >= raw.size () || rva >= i.b.size ()) continue;
    memcpy (i.b.data () + rva, raw.data () + from, (size_t)std::min ({ bytes, (u64)raw.size () - from, (u64)i.b.size () - rva }));
  }
  return i;
}

// ---- Capture and compare ------------------------------------------------------------

struct Capture
{
  string label, module;
  u64    base = 0;
  double seconds = 0;
  std::vector <Section> parts;  // Where in the module, in the order of data
  std::vector <BYTE>    data;
};

struct Armed { string label, key; int vk = 0; bool ctrl = false, shift = false, alt = false, down = false; };
struct Step  { string text, key, label; int times = 1, done = 0; };

static SRWLOCK               g_captures_lock = SRWLOCK_INIT;
static std::vector <Capture> g_captures;
static std::vector <Armed>   g_armed;
static std::vector <Step>    g_steps;  // Guide; empty if there is none
static size_t                g_step;
static string                g_armed_module, g_armed_error;
static int                   g_armed_samples = 3, g_armed_interval = 150;
static HANDLE                g_armed_thread;
static volatile LONG         g_armed_stop;
static ULONGLONG             g_captures_start;

static const size_t MAX_CAPTURE_BYTES = (size_t)1 << 30;

struct Lock { Lock () { AcquireSRWLockExclusive (&g_captures_lock); } ~Lock () { ReleaseSRWLockExclusive (&g_captures_lock); } };

static void capture (const Reader& r, const string& module, const string& label, int samples, int interval)
{
  const Mod& m = r.module (module);

  Image head;
  head.name = m.name;
  head.b.resize (4096);
  if (! r.read (m.base, head.b.data (), head.b.size ())) throw Error { "Not readable: " + m.name };
  head.parse ();

  Capture c;
  c.label  = label;
  c.module = m.name;
  c.base   = m.base;

  size_t bytes = 0;
  for (auto& s : head.sections) if (s.writable) { c.parts.push_back (s); bytes += (size_t)s.size; }
  if (! bytes) throw Error { m.name + " has no writable data" };

  for (int i = 0; i < samples; ++i)
  {
    if (i) Sleep (interval);

    c.data.assign (bytes, 0);
    c.seconds = (GetTickCount64 () - g_captures_start) / 1000.0;

    size_t o = 0;
    for (auto& s : c.parts)
    {
      if (! r.read (m.base + s.rva, c.data.data () + o, (size_t)s.size))
        for (u64 k = 0; k < s.size; k += 4096)
          r.read (m.base + s.rva + k, c.data.data () + o + k, (size_t)std::min <u64> (4096, s.size - k));
      o += (size_t)s.size;
    }

    Lock lock;
    size_t total = bytes;
    for (auto& x : g_captures) total += x.data.size ();
    if (total > MAX_CAPTURE_BYTES) throw Error { "The captures use too much memory: clear some" };
    g_captures.push_back (c);
  }
}

static Armed parse_key (const string& text)
{
  Armed  a;
  string t = lower (text);
  a.key = text;

  for (;;)
  {
    if      (t.rfind ("ctrl+",  0) == 0) { a.ctrl  = true; t.erase (0, 5); }
    else if (t.rfind ("shift+", 0) == 0) { a.shift = true; t.erase (0, 6); }
    else if (t.rfind ("alt+",   0) == 0) { a.alt   = true; t.erase (0, 4); }
    else break;
  }
  // Only keys that are not used to type
  if (t.size () >= 2 && t [0] == 'f' && t.find_first_not_of ("0123456789", 1) == string::npos)
  {
    const int n = atoi (t.c_str () + 1);
    if (n >= 1 && n <= 24) a.vk = VK_F1 + n - 1;
  }
  if (! a.vk) throw Error { "The key must be F1 to F24, optionally with ctrl+, shift+ or alt+" };
  return a;
}

struct ArmedThread { Reader r; };

// What the player is to do now; needs the lock
static string step_text (void)
{
  if (g_steps.empty ())           return "";
  if (g_step >= g_steps.size ())  return "All done. Tell the assistant.";

  const Step& s = g_steps [g_step];
  return "Step " + std::to_string (g_step + 1) + " of " + std::to_string (g_steps.size ()) + ": " + s.text + "\nPress " + s.key +
         (s.times > 1 ? " (" + std::to_string (s.done) + " of " + std::to_string (s.times) + ")" : "");
}

static json guide_json (void)
{
  json j = { { "step", std::min (g_step + 1, g_steps.size ()) }, { "of", g_steps.size () }, { "finished", g_step >= g_steps.size () } };
  if (g_step < g_steps.size ()) { j ["waiting_for"] = g_steps [g_step].key; j ["text"] = g_steps [g_step].text; }
  return j;
}

static const int GUIDE_MS = 30000; // Shown again before it goes away

static DWORD WINAPI armed_thread (void* p)
{
  ArmedThread* t = (ArmedThread *)p;
  auto held = [](int vk) { return (GetAsyncKeyState (vk) & 0x8000) != 0; };
  ULONGLONG shown = GetTickCount64 ();

  for (const ULONGLONG end = GetTickCount64 () + 30 * 60000; ! g_armed_stop && GetTickCount64 () < end; Sleep (15))
  {
    string label, key, module, text;
    int    samples = 0, interval = 0;
    bool   wrong   = false, guided = false;
    {
      Lock lock;
      guided = ! g_steps.empty ();
      for (auto& a : g_armed)
      {
        const bool now = held (a.vk) && held (VK_CONTROL) == a.ctrl && held (VK_SHIFT) == a.shift && held (VK_MENU) == a.alt;
        if (now && ! a.down)
        {
          key = a.key;
          if (! guided) label = a.label;
          else if (g_step < g_steps.size ())
          {
            wrong = g_steps [g_step].key != a.key;
            if (! wrong) label = g_steps [g_step].label;
          }
          module = g_armed_module; samples = g_armed_samples; interval = g_armed_interval;
        }
        a.down = now;
      }
      if (guided && g_step < g_steps.size () && GetTickCount64 () - shown > (ULONGLONG)GUIDE_MS - 2000) text = step_text ();
    }

    if (wrong)
    {
      MessageBeep (MB_ICONERROR);
      { Lock lock; text = key + " is not the key for this step. " + step_text (); }
      notify (text, "guide", N_WARNING, GUIDE_MS);
      shown = GetTickCount64 ();
      continue;
    }
    if (label.empty ())
    {
      if (! text.empty ()) { notify (text, "guide", N_INFO, GUIDE_MS); shown = GetTickCount64 (); }
      continue;
    }

    string error;
    try                             { capture (t->r, module, label, samples, interval); }
    catch (const Error& e)          { error = e.text; }
    catch (const std::exception& e) { error = e.what (); }

    MessageBeep (error.empty () ? MB_OK : MB_ICONERROR);

    if (! error.empty ())
    {
      { Lock lock; g_armed_error = error; }
      notify ("Not captured: " + error, "capture", N_ERROR, 6000);
      continue;
    }

    int count = 0;
    bool finished = false;
    {
      Lock lock;
      for (auto& c : g_captures) count += c.label == label;
      if (guided && g_step < g_steps.size ())
      {
        if (++g_steps [g_step].done >= g_steps [g_step].times) ++g_step;
        text     = step_text ();
        finished = g_step >= g_steps.size ();
      }
    }

    notify ("Captured \"" + label + "\" (" + std::to_string (count / std::max (samples, 1)) + " so far)", "capture", N_SUCCESS, 4000);
    if (guided) { notify (text, "guide", finished ? N_SUCCESS : N_INFO, finished ? 15000 : GUIDE_MS); shown = GetTickCount64 (); }
  }

  CloseHandle (t->r.process);
  delete t;
  return 0;
}
static void disarm (void)
{
  if (g_armed_thread)
  {
    InterlockedExchange (&g_armed_stop, 1);
    WaitForSingleObject (g_armed_thread, INFINITE);
    CloseHandle (g_armed_thread);
    g_armed_thread = nullptr;
  }
  InterlockedExchange (&g_armed_stop, 0);
  Lock lock;
  g_armed.clear ();
  g_steps.clear ();
  g_step = 0;
}

static json guide_json (void); // Needs the lock

static json captures_json (void)
{
  Lock lock;
  std::vector <string> order;
  std::map <string, int> count;
  std::map <string, double> last;
  size_t bytes = 0;

  for (auto& c : g_captures)
  {
    if (! count [c.label]++) order.push_back (c.label);
    last [c.label] = c.seconds;
    bytes += c.data.size ();
  }

  json list = json::array ();
  for (auto& l : order) list.push_back ({ { "label", l }, { "samples", count [l] }, { "last_at_seconds", last [l] } });

  json r = { { "captures", list }, { "megabytes", bytes >> 20 } };
  if (! g_armed.empty ())
  {
    json keys = json::object ();
    for (auto& a : g_armed) keys [a.key] = a.label;
    r ["armed_keys"] = keys;
  }
  if (! g_steps.empty ())       r ["guide"] = guide_json ();
  if (! g_armed_error.empty ()) { r ["last_error"] = g_armed_error; g_armed_error.clear (); }
  return r;
}

static json tool_capture (const json& a)
{
  const string action = a.value ("action", "take");

  if (action == "list")   { require (MEMORY, "Captures"); return captures_json (); }
  if (action == "disarm") { disarm (); return captures_json (); }
  if (action == "clear")
  {
    const string label = a.value ("label", "");
    {
      Lock lock;
      std::erase_if (g_captures, [&](const Capture& c) { return label.empty () || c.label == label; });
    }
    return captures_json ();
  }

  const Reader r        = reader ();
  const string module   = a.value ("module", "exe");
  const int    samples  = std::clamp (a.value ("samples",     3),   1, 20),
               interval = std::clamp (a.value ("interval_ms", 150), 0, 2000);
  r.module (module); // Must exist

  {
    Lock lock;
    if (g_captures.empty ()) g_captures_start = GetTickCount64 ();
    for (auto& c : g_captures)
      if (lower (c.module) != lower (r.module (module).name)) throw Error { "The captures are of " + c.module + ": clear them first" };
  }

  if (action == "take")
  {
    if (a.value ("label", "").empty ()) throw Error { "Missing argument label" };
    capture (r, module, a ["label"], samples, interval);
    return captures_json ();
  }

  if (action == "arm" || action == "guide")
  {
    std::vector <Armed> list;
    std::vector <Step>  steps;

    if (action == "arm")
    {
      if (! a.contains ("keys") || ! a ["keys"].is_object () || a ["keys"].empty () || a ["keys"].size () > 8)
        throw Error { "keys must map 1 to 8 keys to labels, e.g. { \"F9\": \"menu\" }" };

      for (auto& k : a ["keys"].items ())
      {
        Armed x = parse_key (k.key ());
        x.label = k.value ().get <string> ();
        if (x.label.empty ()) throw Error { "A label must not be empty" };
        list.push_back (x);
      }
    }
    else
    {
      if (! a.contains ("steps") || ! a ["steps"].is_array () || a ["steps"].empty () || a ["steps"].size () > 30)
        throw Error { "steps must have 1 to 30 entries" };

      for (auto& s : a ["steps"])
      {
        for (auto& x : s.items ())
          if (x.key () != "text" && x.key () != "key" && x.key () != "label" && x.key () != "times") throw Error { "Unknown key " + x.key () + " in steps" };

        Step x;
        x.text  = s.at ("text").get <string> ().substr (0, 250);
        x.key   = s.at ("key");
        x.label = s.at ("label");
        x.times = std::clamp (s.value ("times", 1), 1, 20);
        if (x.text.empty () || x.label.empty ()) throw Error { "A step needs a text and a label" };
        steps.push_back (x);

        // Spelled the same each time
        bool known = false;
        for (auto& k : list) known |= k.key == x.key;
        if (! known) list.push_back (parse_key (x.key));
      }
      if (list.size () > 8) throw Error { "At most 8 different keys" };
    }

    disarm ();

    auto t = new ArmedThread { r };
    if (! DuplicateHandle (GetCurrentProcess (), r.process, GetCurrentProcess (), &t->r.process, 0, FALSE, DUPLICATE_SAME_ACCESS))
    {
      delete t;
      throw Error { "Could not prepare the keys" };
    }
    {
      Lock lock;
      g_armed          = list;
      g_armed_module   = module;
      g_armed_samples  = samples;
      g_armed_interval = interval;
      g_steps          = steps;
      g_step           = 0;
    }
    g_armed_thread = CreateThread (nullptr, 0, armed_thread, t, 0, nullptr);
    if (! g_armed_thread) { CloseHandle (t->r.process); delete t; Lock lock; g_armed.clear (); throw Error { "Could not prepare the keys" }; }

    string text, shown;
    { Lock lock; text = step_text (); }
    if (! text.empty ()) shown = notify (text, "guide", N_INFO, GUIDE_MS);

    json out = captures_json ();
    if (action == "guide")
    {
      out ["notification"] = shown;
      out ["note"] = shown == "shown" ? "The player is told what to do in the game. Use action list to see how far they are"
                                      : "The player does not see the steps in the game: tell them here";
      return out;
    }
    out ["note"] = "Tell the user which key to press in which state. The game sees the keys too. A sound confirms each capture. "
                   "Stops after 30 minutes, on disarm and on sk_detach";
    return out;
  }

  throw Error { "action must be take, arm, disarm, list or clear" };
}

// How often code in the module refers to each of these addresses (roughly: any bytes that would be such a reference)
static std::map <u64, int> count_refs (const Image& i, const std::set <u64>& rvas)
{
  std::map <u64, int> n;
  if (rvas.empty ()) return n;
  const u64 lo = *rvas.begin (), hi = *rvas.rbegin ();

  for (auto& s : i.sections)
  {
    if (! s.code) continue;
    const u64 end = std::min <u64> (s.rva + s.size, i.b.size ());
    for (u64 o = s.rva; o + 4 <= end; ++o)
    {
      const int d = i.at <int> (o);
      if (i.x64)
      {
        for (int extra : { 0, 1, 2, 4 }) // An immediate can follow
        {
          const u64 t = o + 4 + extra + (long long)d;
          if (t >= lo && t <= hi && rvas.count (t)) { ++n [t]; break; }
        }
      }
      else
      {
        const u64 t = (u64)(DWORD)d - i.base;
        if (t >= lo && t <= hi && rvas.count (t)) ++n [t];
      }
    }
  }
  return n;
}

static json tool_diff (const json& a)
{
  const Reader r    = reader ();
  const string type = a.value ("type", "u32");
  const int    size = size_of (r, type);
  const size_t limit = (size_t)std::clamp (a.value ("limit", 40), 1, 400);
  const bool   flags = a.value ("small", false), want_refs = a.value ("referenced", false);

  std::vector <std::vector <string>> groups;
  for (auto& g : a.at ("groups"))
    groups.push_back (g.is_string () ? std::vector <string> { g.get <string> () } : g.get <std::vector <string>> ());
  if (groups.size () < 2 || groups.size () > 16) throw Error { "groups must have 2 to 16 groups of labels" };

  Lock lock;

  std::set <string> all, used;
  for (auto& c : g_captures) all.insert (c.label);

  // Per group, and per remaining label
  std::vector <std::vector <const BYTE *>> of;
  std::map <string, std::vector <const BYTE *>> others;

  const Capture* first = nullptr;
  for (auto& g : groups)
  {
    std::vector <const BYTE *> list;
    for (auto& label : g)
    {
      if (! all.count (label))            throw Error { "Nothing was captured as \"" + label + "\"" };
      if (! used.insert (label).second)   throw Error { "\"" + label + "\" is in two groups" };
      for (auto& c : g_captures)
        if (c.label == label)
        {
          if (! first) first = &c;
          if (c.data.size () != first->data.size () || c.base != first->base) throw Error { "The captures do not match; clear them and start over" };
          list.push_back (c.data.data ());
        }
    }
    of.push_back (list);
  }
  for (auto& c : g_captures)
    if (! used.count (c.label) && c.data.size () == first->data.size ()) others [c.label].push_back (c.data.data ());

  struct Hit { u64 rva; std::vector <size_t> where; size_t o; bool is_flag; int refs; };
  std::vector <Hit> hits;

  size_t start = 0;
  for (auto& part : first->parts)
  {
    for (size_t o = start; o + size <= start + part.size; o += size)
    {
      bool ok = true;
      for (auto& list : of)
      {
        for (size_t k = 1; ok && k < list.size (); ++k) ok = memcmp (list [0] + o, list [k] + o, size) == 0;
        if (! ok) break;
      }
      for (size_t x = 0; ok && x < of.size (); ++x)
        for (size_t y = x + 1; ok && y < of.size (); ++y) ok = memcmp (of [x] [0] + o, of [y] [0] + o, size) != 0;
      if (! ok) continue;

      bool is_small = type != "f32" && type != "f64" && type != "ptr";
      for (auto& list : of)
      {
        u64 v = 0;
        memcpy (&v, list [0] + o, size);
        is_small &= v < 256;
      }
      if (flags && ! is_small) continue;

      hits.push_back ({ part.rva + (o - start), { }, o, is_small, 0 });
    }
    start += (size_t)part.size;
  }

  const size_t total = hits.size ();

  // Which of them code refers to directly
  std::set <u64> rvas;
  for (auto& h : hits) rvas.insert (h.rva);
  const Image image = live_image (r, r.module (first->module));
  auto refs = count_refs (image, rvas);
  for (auto& h : hits) if (refs.count (h.rva)) h.refs = refs [h.rva];
  if (want_refs) std::erase_if (hits, [](const Hit& h) { return ! h.refs; });

  std::stable_sort (hits.begin (), hits.end (), [](const Hit& x, const Hit& y)
  {
    const int a1 = (x.refs > 0) * 2 + x.is_flag, b1 = (y.refs > 0) * 2 + y.is_flag;
    return a1 != b1 ? a1 > b1 : x.refs > y.refs;
  });

  json list = json::array ();
  for (size_t i = 0; i < hits.size () && i < limit; ++i)
  {
    auto& h = hits [i];
    json  v = json::array (), o = json::object ();
    for (auto& g : of) v.push_back (value_json (r, type, g [0] + h.o));
    for (auto& x : others)
    {
      bool same = true;
      for (auto p : x.second) same &= memcmp (p + h.o, x.second [0] + h.o, size) == 0;
      o [x.first] = same ? value_json (r, type, x.second [0] + h.o) : json ("varies");
    }
    json j = { { "at", r.text (first->base + h.rva) }, { "values", v }, { "code_refs", h.refs } };
    if (! o.empty ()) j ["other_labels"] = o;
    list.push_back (j);
  }

  return { { "matches", total }, { "after_filters", hits.size () }, { "shown", list.size () }, { "list", list },
           { "note", "values are per group, in order. A match only correlates: check with sk_code what the code does with it. "
                     "Too many: capture more, and more different, states" } };
}

// ---- Watch -------------------------------------------------------------------------

struct Trigger { size_t item; json equals; string text; int type; ULONGLONG last = 0; };

struct Watch
{
  Reader             r;
  std::vector <Item> items;
  std::vector <Trigger> triggers;
  std::vector <Armed>   keys;
  double             t        = 0;
  u64                fired    = 0;
  string             notified;
  int                interval = 10, seconds = 60;
  HANDLE             thread   = nullptr;
  volatile LONG      stop     = 0, done = 0;
  SRWLOCK            lock     = SRWLOCK_INIT;
  std::vector <json> events;
  std::vector <json> last;
  std::vector <u64>  changes;
  u64                samples  = 0;
  bool               full     = false;
  std::vector <string> vars;       // Special K's console variables, after the items
  string             vars_error;   // Why they stopped being read
  u64                var_samples = 0;

  // A dump when the game stops drawing, or its window stops answering, for hang_seconds. 0: not watched
  int                hang_seconds = 0, hang_dumps = 1;
  string             hang_kind    = "stacks";
  HANDLE             hang_thread  = nullptr;
  json               hangs        = json::array ();
  string             hang_note;   // About what could not be watched

  size_t count   (void)     const { return items.size () + vars.size (); }
  string name_of (size_t i) const { return i < items.size () ? items [i].text : vars [i - items.size ()]; }
};

// A console variable's exact text as JSON: true and false, numbers, or the text
static json var_json (const string& s)
{
  if (s == "true")  return true;
  if (s == "false") return false;
  char* end = nullptr;
  const double d = strtod (s.c_str (), &end);
  if (! s.empty () && end && *end == '\0' && isfinite (d))
  {
    if (d == floor (d) && fabs (d) < 9e15) return (long long)d;
    return d;
  }
  return s;
}

// Reads the variables through the bridge. Never throws; an empty result and a reason when it failed.
static std::vector <json> read_vars (const std::vector <string>& names, string* why)
{
  try
  {
    // quiet: the bridge does not log it, as it comes many times a second
    string data = json ({ { "op", "get" }, { "names", names }, { "quiet", true } }).dump (-1, ' ', false, json::error_handler_t::replace);
    const Exchange e = exchange (&data, 5000);
    if (e != EXCHANGED) { *why = e == NOT_CONNECTED ? "not connected to the game" : "the bridge did not answer"; return { }; }

    const json r = json::parse (data);
    if (! r.value ("ok", false)) { *why = r.value ("error", "unknown error"); return { }; }

    std::vector <json> v;
    for (auto& n : names)
    {
      const json& f = r ["found"];
      if (! f.contains (n))                  v.push_back ("not registered");
      else if (f [n].value ("kind", "") != "variable") v.push_back ("not a variable");
      else                                   v.push_back (var_json (f [n].value ("value", "")));
    }
    return v;
  }
  catch (const std::exception& e) { *why = e.what (); return { }; }
}

static Watch* g_watch;

static double ms_of (double t) { return (double)(long long)(t * 1000 + .5) / 1000; }

static DWORD WINAPI watch_thread (void* p)
{
  Watch& w = *(Watch *)p;
  LARGE_INTEGER f, start, now;
  QueryPerformanceFrequency (&f);
  QueryPerformanceCounter (&start);

  const double vars_every = std::max (w.interval, 50);
  double       last_vars  = -1;

  timeBeginPeriod (1);
  // When stopped, one more time, so that a change just before stop is not missed between two reads of variables
  bool last = false;
  for (double t = 0; ! last && t < w.seconds; )
  {
    last = w.stop != 0;
    QueryPerformanceCounter (&now);
    t = (double)(now.QuadPart - start.QuadPart) / (double)f.QuadPart;

    // Console variables go through the bridge, so not as often, and not while holding the lock
    std::vector <json> var_values;
    string             var_error;
    const bool         vars_due = ! w.vars.empty () && w.vars_error.empty () && (last || (t - last_vars) * 1000 >= vars_every);
    if (vars_due)
    {
      last_vars  = t;
      var_values = read_vars (w.vars, &var_error);
    }

    AcquireSRWLockExclusive (&w.lock);
    w.t = t;
    json changed = json::object ();
    std::vector <std::pair <string, int>> say;

    for (auto& k : w.keys)
    {
      auto held = [](int vk) { return (GetAsyncKeyState (vk) & 0x8000) != 0; };
      const bool now_down = held (k.vk) && held (VK_CONTROL) == k.ctrl && held (VK_SHIFT) == k.shift && held (VK_MENU) == k.alt;
      if (now_down && ! k.down)
      {
        if (w.events.size () < 20000) w.events.push_back ({ { "t", ms_of (t) }, { "mark", k.label } });
        say.push_back ({ "Marked \"" + k.label + "\"", N_SUCCESS });
      }
      k.down = now_down;
    }
    if (vars_due)
    {
      if (var_values.empty ()) w.vars_error = var_error.empty () ? "unknown error" : var_error;
      else                     ++w.var_samples;
    }

    for (size_t i = 0; i < w.count (); ++i)
    {
      json v;
      if (i >= w.items.size ())
      {
        if (var_values.empty ()) continue; // Not read this time
        v = var_values [i - w.items.size ()];
      }
      else try
      {
        BYTE      b [8] = { };
        const u64 at    = resolve (w.r, w.items [i].address);
        if (! w.r.read (at, b, (size_t)size_of (w.r, w.items [i].type))) throw Error { "" };
        v = value_json (w.r, w.items [i].type, b);
      }
      catch (const Error&) { v = "unreadable"; }

      if (v != w.last [i])
      {
        if (! w.last [i].is_null ())
        {
          ++w.changes [i];
          for (auto& x : w.triggers)
          {
            const ULONGLONG ms = GetTickCount64 ();
            if (x.item != i || v != x.equals || ms - x.last < 1500) continue;
            x.last = ms;
            say.push_back ({ x.text, x.type });
          }
        }
        w.last [i] = v;
        changed [w.name_of (i)] = v;
      }
    }

    ++w.samples;
    if (! changed.empty ())
    {
      if (w.events.size () < 20000) w.events.push_back ({ { "t", ms_of (t) }, { "changed", changed } });
      else                          w.full = true;
    }
    ReleaseSRWLockExclusive (&w.lock);

    for (auto& x : say) // Not while holding the lock, as it waits for the game
    {
      const string result = notify (x.first, "watch", x.second, 8000);
      AcquireSRWLockExclusive (&w.lock);
      ++w.fired;
      w.notified = result;
      ReleaseSRWLockExclusive (&w.lock);
    }

    if (WaitForSingleObject (w.r.process, 0) == WAIT_OBJECT_0) break; // The game has closed
    if (! last) Sleep (w.interval);
  }
  timeEndPeriod (1);

  InterlockedExchange (&w.done, 1);
  return 0;
}

static json tool_dump (const json& a);   // files.inl

// Watches for a hang while the watch runs: no frame drawn (Special K's count, through the bridge), or the window not
// answering, for hang_seconds. Then writes a dump, once per hang, at most hang_dumps times. A minimized game may stop
// drawing, so only its window counts then.
static DWORD WINAPI hang_thread (void* p)
{
  Watch& w = *(Watch *)p;
  LARGE_INTEGER f, start, now;
  QueryPerformanceFrequency (&f);
  QueryPerformanceCounter (&start);
  auto seconds = [&] { QueryPerformanceCounter (&now); return (double)(now.QuadPart - start.QuadPart) / (double)f.QuadPart; };

  double             frame_at = 0, window_at = 0;   // When frames last moved on, and when the window last answered
  unsigned long long frames   = 0;
  bool               counting = true, have = false, hung = false;
  int                dumps    = 0;
  HWND               window   = main_window (g_game.pid);

  while (! w.stop && ! w.done)
  {
    const double t = seconds ();

    if (counting)
    {
      // quiet: not in the bridge's log
      string data = json ({ { "op", "frames" }, { "now", true }, { "quiet", true } }).dump ();
      const Exchange e = exchange (&data, 3000);
      const json     r = e == EXCHANGED ? json::parse (data, nullptr, false) : json ();
      if (r.is_object () && r.contains ("frames_drawn"))
      {
        const unsigned long long n = r ["frames_drawn"].get <unsigned long long> ();
        if (! have || n != frames) { frames = n; frame_at = t; have = true; }
      }
      else
      {
        // An older bridge, or none: only the window then
        counting = false;
        AcquireSRWLockExclusive (&w.lock);
        w.hang_note = e == EXCHANGED ? "The game's bridge is from an older sk-devtools (restart the game): frames are not counted, only "
                                       "whether the window answers"
                                     : "The bridge did not answer: frames are not counted, only whether the window answers";
        ReleaseSRWLockExclusive (&w.lock);
      }
    }

    if (! IsWindow (window)) window = main_window (g_game.pid);
    DWORD_PTR answer = 0;
    if (! window || SendMessageTimeoutW (window, WM_NULL, 0, 0, SMTO_NORMAL, 1000, &answer)) window_at = seconds ();
    if (window && IsIconic (window)) frame_at = t;

    const double no_frames = have ? t - frame_at : 0, no_answer = seconds () - window_at;
    string why;
    char   s [96];
    if (no_answer >= w.hang_seconds)      { sprintf_s (s, "The window did not answer for %.1f s", no_answer); why = s; }
    else if (no_frames >= w.hang_seconds) { sprintf_s (s, "No frame was drawn for %.1f s", no_frames);       why = s; }

    if (why.empty ()) hung = false;
    else if (! hung)
    {
      hung = true;
      json h = { { "why", why } };
      if (dumps < w.hang_dumps)
      {
        ++dumps;
        try
        {
          const json d = tool_dump ({ { "kind", w.hang_kind }, { "comment", "sk_watch: " + why } });
          h ["dump"] = d ["file"];
          if (d.contains ("x86_script")) h ["x86_script"] = d ["x86_script"];
          h ["paused_ms"] = d ["paused_ms"];
        }
        catch (const Error& e) { h ["dump_failed"] = e.text; }
      }
      else h ["dump"] = "none: the most dumps were written";

      AcquireSRWLockExclusive (&w.lock);
      h ["t"] = ms_of (w.t);
      w.hangs.push_back (h);
      if (w.events.size () < 20000) w.events.push_back ({ { "t", h ["t"] }, { "mark", "hang: " + why } });
      ReleaseSRWLockExclusive (&w.lock);
    }

    if (WaitForSingleObject (w.r.process, 0) == WAIT_OBJECT_0) break;
    Sleep (250);
  }
  return 0;
}

static void end_watch (void)
{
  if (! g_watch) return;
  InterlockedExchange (&g_watch->stop, 1);
  if (g_watch->thread)      { WaitForSingleObject (g_watch->thread, INFINITE);      CloseHandle (g_watch->thread); }
  if (g_watch->hang_thread) { WaitForSingleObject (g_watch->hang_thread, INFINITE); CloseHandle (g_watch->hang_thread); }
  if (g_watch->r.process) CloseHandle (g_watch->r.process);
  delete g_watch;
  g_watch = nullptr;
}

// What happened between marks; needs the lock
static json watch_summary (const Watch& w)
{
  struct Part { string label; double from, to; };
  std::vector <Part> parts { { "start", 0, w.t } };
  for (auto& e : w.events)
    if (e.contains ("mark")) { parts.back ().to = e ["t"]; parts.push_back ({ e ["mark"], e ["t"], w.t }); }

  // Each item's values, and when they began
  std::vector <std::vector <std::pair <double, json>>> all (w.count ());
  for (auto& e : w.events)
    if (e.contains ("changed"))
      for (size_t i = 0; i < w.count (); ++i)
        if (e ["changed"].contains (w.name_of (i))) all [i].push_back ({ e ["t"], e ["changed"] [w.name_of (i)] });

  json out = json::array ();
  for (auto& p : parts)
  {
    if (out.size () >= 100) break;
    if (p.to - p.from < .001 && parts.size () > 1) continue; // A mark right at the start
    json items = json::array ();
    for (size_t i = 0; i < w.count (); ++i)
    {
      const auto& v = all [i];
      std::vector <std::pair <double, json>> in; // With the value that it began with
      json   first;
      int    changes = 0;
      for (auto& x : v)
      {
        if (x.first <= p.from) first = x.second;
        else if (x.first < p.to) { if (! first.is_null () || ! in.empty ()) ++changes; in.push_back (x); }
      }
      if (! first.is_null ()) in.insert (in.begin (), { p.from, first });

      json j = { { "item", w.name_of (i) }, { "changes", changes } };
      if (in.empty ()) { items.push_back (j); continue; }

      std::map <string, double> at; // Seconds at each value
      double sum = 0, time = 0, least = 0, most = 0, rate = 0;
      bool   number = false;
      for (size_t k = 0; k < in.size (); ++k)
      {
        const double d = (k + 1 < in.size () ? in [k + 1].first : p.to) - in [k].first;
        if (at.size () <= 8) at [in [k].second.dump ()] += d;
        if (! in [k].second.is_number ()) continue;

        const double x = in [k].second;
        least  = number ? std::min (least, x) : x;
        most   = number ? std::max (most,  x) : x;
        number = true;
        sum += x * d; time += d;

        // Over a tenth of a second, or it would only tell how often the game updates it
        const double before = in [k].first - .1;
        size_t b = k;
        while (b > 0 && in [b].first > before) --b;
        if (in [b].second.is_number ()) rate = std::max (rate, fabs (x - in [b].second.get <double> ()) / .1);
      }
      j ["first"] = in.front ().second;
      j ["last"]  = in.back  ().second;
      if (number && time > 0)
      {
        j ["least"] = least; j ["most"] = most; j ["average"] = sum / time;
        if (rate > 0) j ["fastest_per_second"] = rate;
      }
      if (at.size () <= 8)
      {
        json s = json::object ();
        for (auto& x : at) s [x.first] = ms_of (x.second);
        j ["seconds_at"] = s;
      }
      items.push_back (j);
    }
    out.push_back ({ { "part", p.label }, { "from", p.from }, { "to", ms_of (p.to) }, { "items", items } });
  }
  return out;
}

// Needs the lock
static wstring save_watch (const Watch& w)
{
  wchar_t temp [MAX_PATH + 1] = { };
  GetTempPathW (MAX_PATH, temp);
  wstring dir = wstring (temp) + L"sk-devtools";
  CreateDirectoryW (dir.c_str (), nullptr);

  SYSTEMTIME s;
  GetLocalTime (&s);
  wchar_t name [64];
  swprintf_s (name, L"\\watch-%04u%02u%02u-%02u%02u%02u-%03u.csv", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond, s.wMilliseconds);

  const wstring file = dir + name;
  FILE* f = _wfopen (file.c_str (), L"wb");
  if (! f) throw Error { "Could not write " + utf8 (file) };

  auto quoted = [](string t) { string q = "\""; for (char c : t) { if (c == '"') q += '"'; q += c; } return q + "\""; };

  string line = "t,mark";
  for (size_t i = 0; i < w.count (); ++i) line += "," + quoted (w.name_of (i));
  fputs ((line + "\n").c_str (), f);

  std::vector <string> now (w.count ());
  for (auto& e : w.events)
  {
    line = e ["t"].dump () + "," + (e.contains ("mark") ? quoted (e ["mark"]) : "");
    for (size_t i = 0; i < w.count (); ++i)
    {
      if (e.contains ("changed") && e ["changed"].contains (w.name_of (i)))
      {
        const json& v = e ["changed"] [w.name_of (i)];
        now [i] = v.is_string () ? quoted (v) : v.dump ();
      }
      line += "," + now [i];
    }
    fputs ((line + "\n").c_str (), f);
  }
  if (fclose (f)) throw Error { "Could not write " + utf8 (file) };
  return file;
}

static json tool_watch (const json& a)
{
  const string action = a.value ("action", "start");

  if (action == "start")
  {
    // Only console variables need no more than observe
    const bool         memory = a.contains ("items");
    std::vector <string> vars;
    if (a.contains ("variables")) vars = strings_of (a, "variables", 32);

    int    hang_seconds = 0, hang_dumps = 1;
    string hang_kind    = "stacks";
    if (a.contains ("hang"))
    {
      const json& h = a ["hang"];
      if (! h.is_object ()) throw Error { "hang must be an object, such as {\"seconds\": 5}" };
      for (auto& k : h.items ())
        if (k.key () != "seconds" && k.key () != "kind" && k.key () != "dumps") throw Error { "Unknown key " + k.key () + " in hang" };
      hang_seconds = std::clamp (h.value ("seconds", 5), 1, 120);
      hang_dumps   = std::clamp (h.value ("dumps", 1), 1, 3);
      hang_kind    = h.value ("kind", "stacks");
      if (hang_kind != "stacks" && hang_kind != "full") throw Error { "hang kind must be stacks or full" };
      require (MEMORY, "Writing a dump when the game hangs");
    }
    if (! memory && vars.empty () && ! hang_seconds) throw Error { "Give items, variables, hang, or more than one of them" };

    Reader r;
    if (memory) r = reader ();
    else        require (OBSERVE, "Watching console variables");

    std::vector <Item> items;
    if (memory) for (auto& s : strings_of (a, "items", 64))
    {
      items.push_back (item_of (r, s));
      if (items.back ().count != 1) throw Error { "Watches take single values: " + s };
    }
    for (auto& v : vars)
    {
      for (auto& i : items) if (i.text == v) throw Error { v + " is both an item and a variable" };
      if (std::count (vars.begin (), vars.end (), v) > 1) throw Error { v + " is there twice" };
    }
    if (! vars.empty ()) // Unknown names would only ever read "not registered"
    {
      const json found = ask_bridge ({ { "op", "get" }, { "names", vars } }) ["found"];
      for (auto& v : vars)
      {
        if (! found.contains (v))                              throw Error { v + " is not one of Special K's console names; see sk_get" };
        if (found [v].value ("kind", "") != "variable")        throw Error { v + " is a command, not a variable" };
      }
    }

    std::vector <Trigger> triggers;
    if (a.contains ("triggers"))
    {
      if (! a ["triggers"].is_array () || a ["triggers"].size () > 16) throw Error { "triggers must have at most 16 entries" };
      for (auto& x : a ["triggers"])
      {
        for (auto& k : x.items ())
          if (k.key () != "item" && k.key () != "equals" && k.key () != "text" && k.key () != "type") throw Error { "Unknown key " + k.key () + " in triggers" };

        const size_t all = items.size () + vars.size ();
        const string of  = x.at ("item");
        Trigger t { all, x.at ("equals"), x.at ("text"), notify_type (x.value ("type", "info")) };
        for (size_t i = 0; i < all; ++i) if ((i < items.size () ? items [i].text : vars [i - items.size ()]) == of) t.item = i;
        if (t.item == all)           throw Error { "The item of a trigger must be one of items or variables" };
        if (t.text.empty ())         throw Error { "A trigger needs a text" };
        triggers.push_back (t);
      }
    }

    std::vector <Armed> keys;
    if (a.contains ("keys"))
    {
      if (! a ["keys"].is_object () || a ["keys"].size () > 16) throw Error { "keys must have at most 16 entries" };
      for (auto& x : a ["keys"].items ())
      {
        Armed k = parse_key (x.key ());
        k.label = x.value ().get <string> ();
        if (k.label.empty ()) throw Error { "A key needs a label" };
        keys.push_back (k);
      }
    }

    end_watch ();
    auto w = new Watch;
    w->triggers = triggers;
    w->keys     = keys;
    w->r        = r;
    w->items    = items;
    w->vars     = vars;
    w->interval = std::clamp (a.value ("interval_ms", 10), 1, 5000);
    w->seconds  = std::clamp (a.value ("seconds", 60), 1, 1800);
    w->hang_seconds = hang_seconds;
    w->hang_dumps   = hang_dumps;
    w->hang_kind    = hang_kind;
    w->last.resize    (w->count ());
    w->changes.resize (w->count ());
    w->r.process = nullptr;
    g_watch      = w;

    // Its own handle, that can also be waited on
    w->r.process = OpenProcess ((memory ? PROCESS_VM_READ | PROCESS_QUERY_INFORMATION : PROCESS_QUERY_LIMITED_INFORMATION) | SYNCHRONIZE,
                                FALSE, g_game.pid);
    if (w->r.process) w->thread = CreateThread (nullptr, 0, watch_thread, w, 0, nullptr);
    if (w->thread && hang_seconds) w->hang_thread = CreateThread (nullptr, 0, hang_thread, w, 0, nullptr);
    if (! w->thread || (hang_seconds && ! w->hang_thread)) { end_watch (); throw Error { "Could not start watching" }; }

    json out = { { "watching", items.size () }, { "seconds", w->seconds },
             { "note", "Runs in the background. Use action read to see the changes so far, and stop to end it" } };
    if (! vars.empty ())
    {
      out ["variables"] = vars.size ();
      out ["variables_every_ms"] = std::max (w->interval, 50);
    }
    if (hang_seconds)
      out ["hang"] = { { "seconds", hang_seconds }, { "dumps", hang_dumps }, { "kind", hang_kind },
                       { "note", "A dump is written when no frame is drawn, or the window does not answer, for that long; once per hang. "
                                 "Loading screens that draw nothing for that long count too" } };
    return out;
  }

  if (! g_watch) { require (OBSERVE, "Watching"); throw Error { "Nothing is being watched" }; }
  require (g_watch->items.empty () ? OBSERVE : MEMORY, "Watching");
  if (action != "read" && action != "stop" && action != "mark" && action != "save") throw Error { "action must be start, read, stop, mark or save" };

  if (action == "mark")
  {
    const string label = a.value ("label", "");
    if (label.empty ()) throw Error { "label is missing" };
    AcquireSRWLockExclusive (&g_watch->lock);
    const bool   over = g_watch->done != 0 || g_watch->events.size () >= 20000;
    const double t    = ms_of (g_watch->t);
    if (! over) g_watch->events.push_back ({ { "t", t }, { "mark", label } });
    ReleaseSRWLockExclusive (&g_watch->lock);
    if (over) throw Error { "The watch has ended" };
    return { { "marked", label }, { "t", t } };
  }
  if (action == "save")
  {
    AcquireSRWLockExclusive (&g_watch->lock);
    const Watch copy_of_data = *g_watch; // Writing the file must not delay the watch
    ReleaseSRWLockExclusive (&g_watch->lock);
    return { { "file", utf8 (save_watch (copy_of_data)) }, { "rows", copy_of_data.events.size () } };
  }

  if (action == "stop")
  {
    InterlockedExchange (&g_watch->stop, 1);
    WaitForSingleObject (g_watch->thread, INFINITE);
    if (g_watch->hang_thread) WaitForSingleObject (g_watch->hang_thread, INFINITE);
  }

  Watch& w = *g_watch;
  AcquireSRWLockExclusive (&w.lock);

  const size_t limit = (size_t)std::clamp (a.value ("limit", 200), 1, 5000),
               from  = (size_t)std::max (a.value ("from", 0), 0);

  json events = json::array (), items = json::array ();
  const bool summary = a.value ("summary", false);
  json       parts;
  if (summary) parts = watch_summary (w);

  size_t i = from;
  for (; ! summary && i < w.events.size () && events.size () < limit; ++i) events.push_back (w.events [i]);
  for (size_t k = 0; k < w.count (); ++k)
    items.push_back ({ { "item", w.name_of (k) }, { "changes", w.changes [k] }, { "now", w.last [k] } });

  json out = { { "running", w.done == 0 }, { "samples", w.samples }, { "items", items }, { "events", events },
               { "total_events", w.events.size () } };
  if (summary) { out.erase ("events"); out ["parts"] = parts; }
  else if (i < w.events.size ()) out ["next_from"] = i;
  if (! w.triggers.empty ()) { out ["notifications"] = w.fired; if (w.fired) out ["last_notification"] = w.notified; }
  if (w.full)               out ["warning"]   = "Too many changes; the last ones were not kept";
  if (w.hang_seconds)
  {
    out ["hangs"] = w.hangs;
    if (! w.hang_note.empty ()) out ["hang_note"] = w.hang_note;
    if (! w.hangs.empty ())     out ["hang_warning"] = "The dumps hold the game's memory, which can include personal data. Delete them when done";
  }
  if (! w.vars.empty ())
  {
    out ["variable_samples"] = w.var_samples;
    if (! w.vars_error.empty ()) out ["variables_stopped"] = "Console variables are no longer read: " + w.vars_error;
  }
  ReleaseSRWLockExclusive (&w.lock);

  if (action == "stop") end_watch ();
  return out;
}

// ---- Code ------------------------------------------------------------------------

// Decodes instructions with the debugger engine that comes with Windows. It opens a copy of the
// module in a temporary file, and never touches the game.
class Disassembler
{
public:
  struct Line { u64 address = 0; std::vector <BYTE> bytes; string text; };

  Disassembler (const Image& image, const Reader& r) : m_image (image), m_reader (r)
  {
    wchar_t temp [MAX_PATH + 1] = { };
    GetTempPathW (MAX_PATH, temp);
    static int count = 0;
    m_dir = wstring (temp) + L"sk-devtools-" + std::to_wstring (GetCurrentProcessId ()) + L"-" + std::to_wstring (++count);
    if (! CreateDirectoryW (m_dir.c_str (), nullptr)) throw Error { "Could not create a temporary folder" };
    m_file = m_dir + L"\\module.exe";

    try { open (); }
    catch (...) { close (); throw; }
  }

  ~Disassembler () { close (); }
  Disassembler (const Disassembler&) = delete;

  Line line (u64 address)
  {
    const u64 rva = address - m_image.base;
    if (address < m_image.base || rva >= m_image.size) throw Error { "Outside the module" };

    char    s [512] = { };
    ULONG   n = 0;
    ULONG64 end = 0;
    if (FAILED (m_control->Disassemble (address, 0, s, sizeof (s), &n, &end)) || end <= address || end - address > 15)
      throw Error { "Cannot decode " + hex_text (address) };

    Line l;
    l.address = address;
    l.bytes.assign (m_image.b.begin () + (size_t)rva, m_image.b.begin () + (size_t)std::min <u64> (rva + (end - address), m_image.b.size ()));

    // "address bytes  text"
    string t = s;
    size_t p = t.find (' ');
    if (p != string::npos) p = t.find_first_not_of (' ', p);
    if (p != string::npos) p = t.find (' ', p);
    if (p != string::npos) p = t.find_first_not_of (' ', p);
    l.text = p == string::npos ? "" : t.substr (p);
    while (! l.text.empty () && strchr ("\r\n ", l.text.back ())) l.text.pop_back ();
    l.text = tidy (l.text);
    return l;
  }

private:
  // Turns "symbol+0x12 (00000001`40001234)" into "exe+0x1234": without symbols, names are only the nearest export
  string tidy (const string& t) const
  {
    string out;
    for (size_t i = 0; i < t.size ();)
    {
      const size_t open = t.find ('(', i);
      if (open == string::npos) { out += t.substr (i); break; }

      const size_t shut = t.find (')', open);
      string digits;
      if (shut != string::npos) for (char c : t.substr (open + 1, shut - open - 1)) if (c != '`') digits += c;

      if (shut == string::npos || digits.size () < 8 || digits.find_first_not_of ("0123456789abcdef") != string::npos)
      {
        out += t.substr (i, open + 1 - i);
        i = open + 1;
        continue;
      }

      size_t name = open;
      while (name > i && t [name - 1] == ' ') --name;
      while (name > i && ! strchr (" [,", t [name - 1])) --name;
      out += t.substr (i, name - i) + m_reader.text (strtoull (digits.c_str (), nullptr, 16));
      i = shut + 1;
    }
    return out;
  }

  void open (void)
  {
    // As laid out in memory, at the address it has there
    std::vector <BYTE> b = m_image.b;
    const size_t pe = m_image.at <DWORD> (0x3C), opt = pe + 24;

    if (m_image.x64) memcpy (b.data () + opt + 24, &m_image.base, 8);
    else             memcpy (b.data () + opt + 28, &m_image.base, 4);

    const DWORD align = m_image.at <DWORD> (opt + 32);
    memcpy (b.data () + opt + 36, &align, 4); // File alignment

    // No debug directory: symbols are not wanted
    memset (b.data () + opt + (m_image.x64 ? 112 : 96) + 6 * 8, 0, 8);

    size_t h = opt + m_image.at <WORD> (pe + 20);
    for (int n = m_image.at <WORD> (pe + 6); n > 0 && h + 40 <= b.size (); --n, h += 40)
    {
      DWORD rva, bytes;
      memcpy (&rva,   b.data () + h + 12, 4);
      memcpy (&bytes, b.data () + h +  8, 4);
      bytes = (bytes + align - 1) / align * align;
      if (rva >= b.size ()) bytes = 0;
      else bytes = (DWORD)std::min <u64> (bytes, b.size () - rva);
      memcpy (b.data () + h + 16, &bytes, 4);
      memcpy (b.data () + h + 20, &rva,   4);
    }

    FILE* f = _wfopen (m_file.c_str (), L"wb");
    if (! f) throw Error { "Could not write a temporary file" };
    const bool ok = fwrite (b.data (), 1, b.size (), f) == b.size ();
    if (fclose (f) || ! ok) throw Error { "Could not write a temporary file" };

    static HMODULE dll = g_debuggers.empty () ? LoadLibraryExW (L"dbgeng.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)
                                              : LoadLibraryExW ((g_debuggers + LR"(\dbgeng.dll)").c_str (), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    auto create = dll ? (HRESULT (WINAPI *)(REFIID, void **))GetProcAddress (dll, "DebugCreate") : nullptr;
    if (! create || FAILED (create (__uuidof (IDebugClient), (void **)&m_client))) throw Error { "The debugger engine of Windows is not available" };

    m_client->QueryInterface (__uuidof (IDebugControl), (void **)&m_control);
    m_client->QueryInterface (__uuidof (IDebugSymbols), (void **)&m_symbols);
    if (! m_control || ! m_symbols) throw Error { "The debugger engine of Windows is not available" };

    m_symbols->SetSymbolOptions (SYMOPT_UNDNAME_ | SYMOPT_DEFERRED_LOADS_ | SYMOPT_FAIL_CRITICAL_ERRORS_ | SYMOPT_IGNORE_NT_SYMPATH_);
    m_symbols->SetSymbolPath ("");
    m_symbols->SetImagePath  (utf8 (m_dir).c_str ());

    if (FAILED (m_client->OpenDumpFile (utf8 (m_file).c_str ())) || FAILED (m_control->WaitForEvent (0, 15000)))
      throw Error { "The module could not be opened for decoding" };
    m_symbols->Reload ("/f /i");

    ULONG64 base = 0;
    if (FAILED (m_symbols->GetModuleByIndex (0, &base)) || base != m_image.base) throw Error { "The module could not be mapped for decoding" };
  }

  void close (void)
  {
    if (m_client)  m_client->EndSession (DEBUG_END_PASSIVE);
    if (m_symbols) m_symbols->Release ();
    if (m_control) m_control->Release ();
    if (m_client)  m_client->Release ();
    m_symbols = nullptr; m_control = nullptr; m_client = nullptr;
    DeleteFileW (m_file.c_str ());
    RemoveDirectoryW (m_dir.c_str ());
  }

  // From dbghelp.h
  enum { SYMOPT_UNDNAME_ = 2, SYMOPT_DEFERRED_LOADS_ = 4, SYMOPT_FAIL_CRITICAL_ERRORS_ = 0x200, SYMOPT_IGNORE_NT_SYMPATH_ = 0x1000 };

  const Image&   m_image;
  const Reader&  m_reader;
  wstring        m_dir, m_file;
  IDebugClient*  m_client  = nullptr;
  IDebugControl* m_control = nullptr;
  IDebugSymbols* m_symbols = nullptr;
};

struct Pattern { std::vector <BYTE> bytes, mask; };

static Pattern parse_pattern (const string& text)
{
  Pattern p;
  string  word;
  for (char c : text + " ")
  {
    if (c != ' ') { word += c; continue; }
    if (word.empty ()) continue;
    if (word [0] == '?') { p.bytes.push_back (0); p.mask.push_back (0); }
    else
    {
      if (word.size () != 2 || word.find_first_not_of ("0123456789abcdefABCDEF") != string::npos) throw Error { "Not a byte: " + word + ". Example: 48 8B ?? 05" };
      p.bytes.push_back ((BYTE)strtoul (word.c_str (), nullptr, 16));
      p.mask.push_back (0xFF);
    }
    word.clear ();
  }
  if (p.bytes.size () < 2 || p.bytes.size () > 256) throw Error { "A pattern must have 2 to 256 bytes" };
  size_t known = 0;
  for (BYTE m : p.mask) known += m != 0;
  if (known < 2) throw Error { "A pattern needs at least two known bytes" };
  return p;
}

static string pattern_text (const Pattern& p)
{
  string s;
  char   c [8];
  for (size_t i = 0; i < p.bytes.size (); ++i)
  {
    if (p.mask [i]) sprintf_s (c, "%02X", p.bytes [i]); else strcpy_s (c, "??");
    s += (i ? " " : "") + string (c);
  }
  return s;
}

static std::vector <u64> find (const Image& i, const Pattern& p, bool code_only, size_t most)
{
  std::vector <u64> hits;
  size_t key = 0;
  while (! p.mask [key]) ++key;

  for (auto& s : i.sections)
  {
    if (code_only && ! s.code) continue;
    const u64 end = std::min <u64> (s.rva + s.size, i.b.size ());
    if (s.rva >= end) continue;

    for (u64 o = s.rva + key; o < end;)
    {
      const BYTE* f = (const BYTE *)memchr (i.b.data () + o, p.bytes [key], (size_t)(end - o));
      if (! f) break;
      const u64 start = (u64)(f - i.b.data ()) - key;
      o = start + key + 1;
      if (start + p.bytes.size () > end) break;

      bool ok = true;
      for (size_t k = key + 1; ok && k < p.bytes.size (); ++k) ok = ! p.mask [k] || i.b [(size_t)start + k] == p.bytes [k];
      if (! ok) continue;

      hits.push_back (start);
      if (hits.size () >= most) return hits;
    }
  }
  return hits;
}

struct Ref { Disassembler::Line line; u64 function = 0, disp = 0; };

// Where a 4-byte field at disp, in an instruction that ends at end, leads to
static u64 leads_to (const Image& i, u64 disp, u64 end)
{
  return i.x64 ? end + (long long)i.at <int> (disp) : (u64)i.at <DWORD> (disp) - i.base;
}

static std::vector <Ref> find_refs (const Reader& r, const Image& i, Disassembler& d, u64 rva, size_t most, bool* more)
{
  std::vector <Ref> list;
  std::map <u64, std::vector <Disassembler::Line>> decoded;
  *more = false;

  for (auto& s : i.sections)
  {
    if (! s.code) continue;
    const u64 end = std::min <u64> (s.rva + s.size, i.b.size ());

    for (u64 o = s.rva; o + 4 <= end; ++o)
    {
      bool maybe = false;
      if (i.x64) { for (int extra : { 0, 1, 2, 4 }) maybe |= leads_to (i, o, o + 4 + extra) == rva; }
      else       maybe = leads_to (i, o, 0) == rva;
      if (! maybe) continue;

      // Which instruction is it part of?
      Ref ref;
      const u64 fn = i.function (o);
      auto fits = [&](const Disassembler::Line& l)
      {
        const u64 at = l.address - i.base, stop = at + l.bytes.size ();
        return o > at && o + 4 <= stop && leads_to (i, o, stop) == rva;
      };

      // Its text must say so too, or it may only be a constant that happens to look like it
      auto refers = [&](const Disassembler::Line& l)
      {
        const string to = r.text (i.base + rva);
        const size_t at = l.text.find (to);
        return at != string::npos && ! isxdigit ((unsigned char)l.text [at + to.size ()]);
      };

      if (fn && o - fn < 0x20000)
      {
        auto& lines = decoded [fn];
        u64   next  = lines.empty () ? fn : lines.back ().address - i.base + lines.back ().bytes.size ();
        while (next <= o)
        {
          try { lines.push_back (d.line (i.base + next)); }
          catch (const Error&) { break; }
          next += lines.back ().bytes.size ();
        }
        for (auto& l : lines) if (fits (l) && refers (l)) { ref.line = l; ref.function = fn; break; }
      }
      if (ref.line.bytes.empty ())
      {
        // The shortest start that really refers to it, and the prefixes before that
        for (u64 back = 1; back <= 11 && back <= o; ++back)
        {
          const BYTE b      = i.b [(size_t)(o - back)];
          const bool prefix = (i.x64 && (b & 0xF0) == 0x40) || b == 0x66 || b == 0xF2 || b == 0xF3;
          if (! ref.line.bytes.empty () && ! prefix) break;

          try
          {
            auto l = d.line (i.base + o - back);
            if (fits (l) && refers (l)) ref.line = l;
          }
          catch (const Error&) { }
        }
      }
      if (ref.line.bytes.empty ()) continue; // Only looked like one

      ref.disp = o;
      if (list.size () >= most) { *more = true; return list; }
      list.push_back (ref);
    }
  }
  return list;
}

static json line_json (const Reader& r, const Disassembler::Line& l)
{
  return { { "at", r.text (l.address) }, { "bytes", hex_bytes (l.bytes.data (), l.bytes.size ()) }, { "code", l.text } };
}

// Assembles, and has the debugger engine decode the result where it would go, as a check
static json code_assemble (const Reader& r, const json& a)
{
  const u64 at = a.contains ("at") ? resolve (r, a ["at"]) : r.mods [0].base;
  std::vector <x86::Listed> list;
  const std::vector <BYTE> b = assemble (r, a.at ("code").get <string> (), at, &list);

  json lines = json::array ();
  for (auto& l : list)
    if (! l.bytes.empty ()) lines.push_back ({ { "at", r.text (l.at) }, { "bytes", hex_bytes (l.bytes.data (), l.bytes.size ()) }, { "source", l.source } });

  json out = { { "at", r.text (at) }, { "bytes", hex_bytes (b.data (), b.size ()) }, { "size", b.size () }, { "lines", lines } };

  const Mod* m = r.module_at (at);
  if (! m || at + b.size () > m->base + m->size) { out ["note"] = "Not checked: the debugger engine can only decode inside a module"; return out; }

  try
  {
    Image copy = live_image (r, *m);
    memcpy (copy.b.data () + (size_t)(at - m->base), b.data (), b.size ());
    Disassembler d (copy, r);
    json check = json::array ();
    for (u64 p = at; p < at + b.size ();)
    {
      const auto l = d.line (p);
      check.push_back (line_json (r, l));
      p += l.bytes.size ();
    }
    out ["check"] = check;
  }
  catch (const Error& e) { out ["check_error"] = e.text; }
  out ["note"] = "Nothing was written. check is what the debugger engine reads in these bytes";
  return out;
}

static json tool_code (const json& a)
{
  const Reader r      = reader ();
  const string action = a.at ("action");
  const size_t limit  = (size_t)std::clamp (a.value ("limit", 40), 1, 500);

  if (action == "find")
  {
    const Pattern p = parse_pattern (a.at ("pattern"));
    const Image   i = live_image (r, r.module (a.value ("module", "exe")));
    auto hits = find (i, p, ! a.value ("data", false), limit + 1);

    json list = json::array ();
    for (size_t k = 0; k < hits.size () && k < limit; ++k) list.push_back (r.text (i.base + hits [k]));
    return { { "hits", list }, { "more", hits.size () > limit } };
  }

  if (action == "assemble") return code_assemble (r, a);

  const u64  at = resolve (r, a.at ("at"));
  const Mod* m  = r.module_at (at);
  if (! m) throw Error { hex_text (at) + " is not inside a module" };

  const Image  i = live_image (r, *m);
  Disassembler d (i, r);

  if (action == "refs")
  {
    bool more = false;
    json list = json::array ();
    for (auto& x : find_refs (r, i, d, at - i.base, limit, &more))
    {
      json j = line_json (r, x.line);
      if (x.function) j ["function"] = r.text (i.base + x.function);
      list.push_back (j);
    }
    json out = { { "to", r.text (at) }, { "refs", list }, { "more", more } };
    if (list.empty ()) out ["note"] = "Nothing refers to it directly. It may be a field of an object: look for the object's start (lea), "
                                      "or at addresses a little below";
    return out;
  }

  if (action == "disassemble")
  {
    const int count = std::clamp (a.value ("count", 30), 1, 500);
    u64       from  = at;
    const u64 fn    = i.function (at - i.base);
    if (a.value ("function", false)) { if (! fn) throw Error { "The start of the function is not known" }; from = i.base + fn; }

    json list = json::array ();
    for (int k = 0; k < count; ++k)
    {
      const auto l = d.line (from);
      json j = line_json (r, l);
      if (l.address == at && from != at) j ["asked"] = true;
      list.push_back (j);
      from += l.bytes.size ();
    }
    json out = { { "code", list } };
    if (fn) out ["function"] = r.text (i.base + fn);
    return out;
  }

  throw Error { "action must be find, refs, disassemble or assemble" };
}

// Hides what differs from build to build: addresses of data and of other code
static void add_masked (const Image& i, const Disassembler::Line& l, Pattern* p)
{
  std::vector <BYTE> mask (l.bytes.size (), 0xFF);
  const u64 at = l.address - i.base, end = at + l.bytes.size ();
  const size_t n = l.bytes.size ();

  for (size_t o = 1; o + 4 <= n; ++o)
  {
    const BYTE op = l.bytes [0], two = n > 1 ? l.bytes [1] : 0;
    const bool branch = o + 4 == n && ((n == 5 && (op == 0xE8 || op == 0xE9)) || (n == 6 && op == 0x0F && (two & 0xF0) == 0x80));

    bool address = branch;
    if (! branch && i.x64)   address = (l.bytes [o - 1] & 0xC7) == 5 && leads_to (i, at + o, end) < i.size;
    if (! branch && ! i.x64) address = leads_to (i, at + o, end) < i.size;

    if (address) { for (size_t k = 0; k < 4; ++k) mask [o + k] = 0; o += 3; }
  }

  p->bytes.insert (p->bytes.end (), l.bytes.begin (), l.bytes.end ());
  p->mask.insert  (p->mask.end (),  mask.begin (),    mask.end ());
}

static json tool_signature (const json& a)
{
  const Reader r  = reader ();
  const u64    at = resolve (r, a.at ("at"));
  const Mod*   m  = r.module_at (at);
  if (! m) throw Error { hex_text (at) + " is not inside a module" };

  const Image  live = live_image (r, *m);
  Disassembler d (live, r);
  const size_t limit = (size_t)std::clamp (a.value ("limit", 5), 1, 30);

  std::vector <Image> files;
  if (a.contains ("files")) for (auto& f : strings_of (a, "files", 8)) files.push_back (file_image (wide (f)));
  for (auto& f : files) if (f.x64 != live.x64) throw Error { f.name + " is of another architecture" };

  const Section* where = live.section (at - live.base);
  const bool     code  = where && where->code;

  struct From { Disassembler::Line line; u64 disp; };
  std::vector <From> starts;
  bool more = false;

  if (code) starts.push_back ({ d.line (at), 0 });
  else
  {
    for (auto& x : find_refs (r, live, d, at - live.base, 60, &more)) starts.push_back ({ x.line, x.disp });
    if (starts.empty ()) throw Error { "Nothing refers to it directly, so there is nothing to make a pattern of. If it is a field of an "
                                       "object, use the address of the object" };
  }

  struct Sig { Pattern p; u64 rva, disp_offset, end_offset; std::vector <std::pair <int, u64>> in; bool everywhere; };
  std::vector <Sig> sigs;

  for (auto& s : starts)
  {
    Sig  x;
    u64  next   = s.line.address;
    bool unique = false;

    x.rva         = s.line.address - live.base;
    x.disp_offset = code ? 0 : s.disp - x.rva;
    x.end_offset  = s.line.bytes.size ();

    for (int k = 0; k < 16 && ! unique && x.p.bytes.size () < 64; ++k)
    {
      try
      {
        const auto l = k ? d.line (next) : s.line;
        if (l.text.find ("???") != string::npos || l.text.compare (0, 3, "int") == 0) break; // Padding
        add_masked (live, l, &x.p);
        next += l.bytes.size ();
      }
      catch (const Error&) { break; }

      size_t known = 0;
      for (BYTE b : x.p.mask) known += b != 0;
      unique = known >= 6 && find (live, x.p, true, 2).size () == 1;
    }
    if (! unique) continue;

    x.everywhere = true;
    for (auto& f : files)
    {
      const auto hits = find (f, x.p, true, 3);
      u64 target = 0;
      if (hits.size () == 1) target = code ? hits [0] : leads_to (f, hits [0] + x.disp_offset, hits [0] + x.end_offset);
      x.in.push_back ({ (int)hits.size (), target });
      x.everywhere &= hits.size () == 1;
    }
    sigs.push_back (x);
  }

  // Do the ones that match agree with each other in every file?
  std::vector <std::map <u64, int>> votes (files.size ());
  for (auto& x : sigs) for (size_t f = 0; f < files.size (); ++f) if (x.in [f].first == 1) ++votes [f] [x.in [f].second];

  std::stable_sort (sigs.begin (), sigs.end (), [](const Sig& x, const Sig& y)
  { return x.everywhere != y.everywhere ? x.everywhere : x.p.bytes.size () < y.p.bytes.size (); });

  json list = json::array ();
  for (size_t k = 0; k < sigs.size () && k < limit; ++k)
  {
    auto& x = sigs [k];
    json  j = { { "pattern", pattern_text (x.p) }, { "matches_at", r.text (live.base + x.rva) }, { "unique_everywhere", x.everywhere } };
    if (! code) { j ["disp_offset"] = x.disp_offset; j ["end_offset"] = x.end_offset; }
    json in = json::object ();
    for (size_t f = 0; f < files.size (); ++f)
      in [std::to_string (f + 1) + " " + files [f].name] = x.in [f].first == 1 ? json (hex_text (x.in [f].second))
                                                         : json (x.in [f].first ? "several matches" : "no match");
    if (! files.empty ()) j ["leads_to"] = in;
    list.push_back (j);
  }

  json out = { { "for", r.text (at) }, { "signatures", list }, { "tried", starts.size () }, { "unique_here", sigs.size () } };
  if (! files.empty ())
  {
    json v = json::object ();
    for (size_t f = 0; f < files.size (); ++f)
    {
      json n = json::object ();
      for (auto& x : votes [f]) n [hex_text (x.first)] = x.second;
      v [std::to_string (f + 1) + " " + files [f].name] = n;
    }
    out ["agreement"] = v;
  }
  if (! code) out ["note"] = live.x64
    ? "Address = match + end_offset + the signed 32-bit value at match + disp_offset. Offsets in files are relative to the module"
    : "Address = the 32-bit value at match + disp_offset. Offsets in files are relative to the module";
  if (sigs.empty ()) out ["hint"] = "None was unique. Try another address that leads to the same thing";
  return out;
}

// ---- Notifications --------------------------------------------------------------------

static json tool_notify (const json& a)
{
  require (OBSERVE, "Notifications");

  const string text = a.at ("text");
  if (text.empty () || text.size () > 400) throw Error { "text must have 1 to 400 bytes" };

  const string r = notify (text, a.value ("id", "note"), notify_type (a.value ("type", "info")), std::clamp (a.value ("seconds", 8), 1, 60) * 1000);
  if (r != "shown") throw Error { r };
  return { { "result", r } };
}

// ---- End of a connection ------------------------------------------------------------

static void forget_memory (void)
{
  disarm ();
  end_watch ();
  {
    Lock lock;
    g_captures.clear ();
  }
  if (g_game.memory) CloseHandle (g_game.memory);
  g_game.memory = nullptr;
}
