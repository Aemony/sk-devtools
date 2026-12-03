// Tools that show how the game was put together: the modules Windows loaded, and when, why and for whom; one timeline of
// threads, modules and Special K's logs; and which functions something has hooked. Part of server.cpp.
//
// Nothing here runs in the game, and it also works while the game is hung. It reads what Windows' loader keeps in the
// game's memory, which is not documented: the layout below is that of Windows 8 to 11.

// ---- Windows' loader ---------------------------------------------------------------

struct LoadedModule
{
  int      order  = 0;        // In which they were loaded, from 1
  string   name;
  wstring  path;
  u64      base   = 0, size = 0, entry = 0, parent = 0;
  u64      loaded = 0;        // When, as FILETIME (UTC); 0 if not known
  int      reason = -1;       // LDR_DLL_LOAD_REASON
  DWORD    flags  = 0;
  ULONG    refs   = 0;
};

struct Loader
{
  std::vector <LoadedModule> modules;
  DWORD lock_owner = 0;       // Thread that holds the loader lock, or 0
  LONG  lock_depth = 0;
};

// Offsets in PEB, PEB_LDR_DATA, LDR_DATA_TABLE_ENTRY, UNICODE_STRING and RTL_CRITICAL_SECTION
struct LoaderLayout { u64 ldr, lock, list, base, entry, size, path, name, flags, parent, time, reason, refs, buffer, owner, depth; };

static const LoaderLayout LAYOUT64 = { 0x18, 0x110, 0x10, 0x30, 0x38, 0x40, 0x48, 0x58, 0x68, 0xB8, 0x100, 0x10C, 0x114, 8, 0x10, 0x0C };
static const LoaderLayout LAYOUT32 = { 0x0C, 0x0A0, 0x0C, 0x18, 0x1C, 0x20, 0x24, 0x2C, 0x34, 0x60, 0x088, 0x094, 0x09C, 4, 0x0C, 0x08 };

enum : DWORD { LDR_IMAGE_DLL = 0x4, LDR_LOAD_IN_PROGRESS = 0x1000, LDR_ATTACH_CALLED = 0x80000, LDR_ATTACH_FAILED = 0x100000 };

static const char* load_reason (int r)
{
  static const char* names [] = { "static", "static (forwarder)", "dynamic (forwarder)", "delay-load", "dynamic", "as image", "as data",
                                  "enclave", "enclave dependency", "patch" };
  return r >= 0 && r < (int)_countof (names) ? names [r] : "unknown";
}

static u64 now_filetime (void)
{
  FILETIME t;
  GetSystemTimeAsFileTime (&t);
  return ((u64)t.dwHighDateTime << 32) | t.dwLowDateTime;
}

// Milliseconds since the game started, to a tenth
static double since_start (u64 filetime) { return (double)(long long)(((long long)filetime - (long long)g_game.start) / 1000) / 10; }

static Loader read_loader (const Reader& r)
{
  using Query = LONG (NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);
  static auto query = (Query)GetProcAddress (GetModuleHandleW (L"ntdll"), "NtQueryInformationProcess");
  if (! query) throw Error { "NtQueryInformationProcess is missing" };

  const LoaderLayout& o = r.x64 ? LAYOUT64 : LAYOUT32;
  u64 peb = 0;
  if (r.x64)
  {
    struct { LONG_PTR exit; u64 peb; ULONG_PTR affinity; LONG_PTR priority; ULONG_PTR pid, parent; } basic = { };
    if (query (r.process, 0 /* ProcessBasicInformation */, &basic, sizeof (basic), nullptr) < 0) throw Error { "The game's PEB cannot be found" };
    peb = basic.peb;
  }
  else
  {
    ULONG_PTR peb32 = 0;
    if (query (r.process, 26 /* ProcessWow64Information */, &peb32, sizeof (peb32), nullptr) < 0 || ! peb32) throw Error { "The game's PEB cannot be found" };
    peb = peb32;
  }

  Loader l;
  const u64 ldr  = r.pointer (peb + o.ldr);
  const u64 head = ldr + o.list;
  const u64 now  = now_filetime ();

  auto text = [&](u64 at) -> wstring
  {
    WORD bytes = 0;
    if (! r.read (at, &bytes, 2) || ! bytes) return L"";
    wstring s (std::min <WORD> (bytes, 4096) / 2, L'\0');
    return r.read (r.pointer (at + o.buffer), s.data (), s.size () * 2) ? s : L"";
  };

  u64 link = r.pointer (head);
  for (int i = 0; link != head && link && i < 4096; ++i, link = r.pointer (link))
  {
    LoadedModule m;
    m.order  = i + 1;
    m.base   = r.pointer (link + o.base);
    m.entry  = r.pointer (link + o.entry);
    m.parent = r.pointer (link + o.parent);
    m.path   = text (link + o.path);
    m.name   = utf8 (text (link + o.name));

    DWORD size = 0, flags = 0, reason = 0, refs = 0;
    u64   time = 0;
    r.read (link + o.size,   &size,   4);
    r.read (link + o.flags,  &flags,  4);
    r.read (link + o.time,   &time,   8);
    r.read (link + o.reason, &reason, 4);
    r.read (link + o.refs,   &refs,   4);
    m.size   = size;
    m.flags  = flags;
    m.refs   = refs;
    m.reason = reason <= 9 ? (int)reason : -1;
    // Not set for the exe, and not by older Windows
    m.loaded = time >= g_game.start - 10000000ull && time <= now + 10000000ull ? time : 0;
    l.modules.push_back (m);
  }
  if (l.modules.empty ()) throw Error { "The game's list of modules cannot be read" };

  const u64 lock = r.pointer (peb + o.lock);
  u64       owner = 0;
  LONG      depth = 0;
  if (lock && r.read (lock + o.owner, &owner, r.x64 ? 8 : 4) && r.read (lock + o.depth, &depth, 4) && owner && depth > 0)
  {
    l.lock_owner = (DWORD)owner;
    l.lock_depth = depth;
  }
  return l;
}

static const LoadedModule* loaded_at (const Loader& l, u64 base)
{
  for (auto& m : l.modules) if (m.base == base) return &m;
  return nullptr;
}

// Windows ran its DllMain, or is about to
static const char* module_state (const LoadedModule& m)
{
  if (m.order == 1)                                                    return nullptr; // The exe has no DllMain
  if (m.flags & LDR_ATTACH_FAILED)                                     return "DllMain failed";
  if (m.flags & LDR_LOAD_IN_PROGRESS)                                  return "loading";
  if ((m.flags & LDR_IMAGE_DLL) && m.entry && ! (m.flags & LDR_ATTACH_CALLED)) return "DllMain not run yet";
  return nullptr;
}

static json thread_json (DWORD tid)
{
  json j = { { "thread", tid } };
  const string name = ThreadInfo::name_of (tid);
  if (! name.empty ()) j ["name"] = name;
  return j;
}

static json loader_lock_json (const Loader& l)
{
  if (! l.lock_owner) return nullptr;
  json j = thread_json (l.lock_owner);
  j ["depth"] = l.lock_depth;
  j ["note"]  = "Held while a DLL loads or unloads, and while any DllMain runs. Long held, or held by a waiting thread, stops every "
                "other load and every new thread: sk_stacks with this thread shows what it does";
  return j;
}

// ---- Special K's logs --------------------------------------------------------------

struct LogLine { u64 time; string file, text; };

static string squeeze (const string& s)
{
  string out;
  for (char c : s)
  {
    if (c == '\t') c = ' ';
    if (c == ' ' && (out.empty () || out.back () == ' ')) continue;
    out += c;
  }
  while (! out.empty () && out.back () == ' ') out.pop_back ();
  return out;
}

// "11/03/2026 20:42:01.123: " as written by SK_Timestamp: UTC on Windows 8 and later, local time before
static bool log_time (const string& line, SYSTEMTIME* t)
{
  unsigned mo, d, y, h, mi, s, ms;
  char     colon;
  if (line.size () < 25 || sscanf_s (line.c_str (), "%2u/%2u/%4u %2u:%2u:%2u.%3u%c", &mo, &d, &y, &h, &mi, &s, &ms, &colon, 1) != 8 || colon != ':')
    return false;
  *t = { (WORD)y, (WORD)mo, 0, (WORD)d, (WORD)h, (WORD)mi, (WORD)s, (WORD)ms };
  return true;
}

static u64 filetime_of (const SYSTEMTIME& t, bool local)
{
  SYSTEMTIME utc = t;
  FILETIME   f;
  if (local && ! TzSpecificLocalTimeToSystemTime (nullptr, &t, &utc)) return 0;
  if (! SystemTimeToFileTime (&utc, &f)) return 0;
  return ((u64)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

static string read_text_file (const wstring& path, size_t most)
{
  HANDLE h = CreateFileW (path.c_str (), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return "";
  LARGE_INTEGER size = { };
  GetFileSizeEx (h, &size);
  string text ((size_t)std::min <long long> (size.QuadPart, (long long)most) & ~(size_t)1, '\0');
  DWORD  got = 0;
  ReadFile (h, text.data (), (DWORD)text.size (), &got, nullptr);
  CloseHandle (h);
  text.resize (got);
  if (text.compare (0, 2, "\xFF\xFE") == 0)         text = utf8 (wstring ((const wchar_t *)text.data () + 1, text.size () / 2 - 1));
  else if (text.compare (0, 3, "\xEF\xBB\xBF") == 0) text.erase (0, 3);
  return text;
}

// The lines of this run of the game, from logs written since it started. Lines without a time of their own get the one
// before. Notes say which files were left out.
static std::vector <LogLine> read_sk_logs (const std::vector <string>& only, json& notes)
{
  std::vector <LogLine> lines;
  const wstring config = wide (g_game.hello.value ("config", "")), logs = config + L"\\logs";

  std::set <string> wanted;
  for (auto& f : only) wanted.insert (lower (f));

  for (auto& dir : { logs, config })
  {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW ((dir + L"\\*.log").c_str (), &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do
    {
      const string file = utf8 (fd.cFileName);
      if (! wanted.empty () && ! wanted.count (lower (file))) continue;
      const u64 written = ((u64)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
      if (written < g_game.start) continue;
      if (file == "sk-bridge.log") continue; // The assistant's own requests

      const string text = read_text_file (dir + L"\\" + fd.cFileName, 32 << 20);
      int    local = -1; // Unknown yet
      u64    last  = 0;

      for (size_t at = 0; at < text.size ();)
      {
        size_t end = text.find ('\n', at);
        if (end == string::npos) end = text.size ();
        string line = text.substr (at, end - at);
        at = end + 1;
        while (! line.empty () && strchr ("\r\n", line.back ())) line.pop_back ();

        SYSTEMTIME t;
        if (log_time (line, &t))
        {
          if (local < 0)
          {
            // Whichever puts the first line just after the start
            const long long utc = (long long)filetime_of (t, false) - (long long)g_game.start,
                            loc = (long long)filetime_of (t, true)  - (long long)g_game.start, early = -50000000;
            const bool u = utc >= early, l = loc >= early;
            if (! u && ! l) break; // From an earlier run
            local = l && (! u || loc < utc) ? 1 : 0;
          }
          last = filetime_of (t, local == 1);
          const size_t colon = line.find (": ", 20);
          line = colon == string::npos ? "" : line.substr (colon + 2);
        }
        line = squeeze (line);
        if (line.empty () || ! last || last < g_game.start - 50000000ull) continue;
        lines.push_back ({ last, file, line.substr (0, 400) });
      }
    }
    while (FindNextFileW (h, &fd));
    FindClose (h);
  }

  std::stable_sort (lines.begin (), lines.end (), [](const LogLine& a, const LogLine& b) { return a.time < b.time; });
  return lines;
}

// What Special K's loader log says about a load: "[DLL Loader] ( caller ) loaded 'path' <LoadLibraryA> { 'symbol' }".
// Special K writes these unless its debug option for loads is off.
struct LoadSeen { string caller, path, api, symbol; u64 time = 0; int times = 0; };

static string between (const string& s, const char* a, const char* b, size_t from = 0)
{
  const size_t i = s.find (a, from);
  if (i == string::npos) return "";
  const size_t j = s.find (b, i + strlen (a));
  if (j == string::npos) return "";
  return squeeze (s.substr (i + strlen (a), j - i - strlen (a)));
}

static std::map <string, LoadSeen> loads_seen (const std::vector <LogLine>& lines, std::vector <std::pair <string, LogLine>>* freed)
{
  std::map <string, LoadSeen> seen;
  for (auto& l : lines)
  {
    if (l.text.find ("[DLL Loader]") == string::npos) continue;

    if (l.text.find (") loaded '") != string::npos)
    {
      LoadSeen s { between (l.text, "( ", " )"), between (l.text, "loaded '", "' <"), between (l.text, "<", ">"), between (l.text, "{ '", "' }"), l.time };
      if (s.path.empty ()) continue;
      while (! s.path.empty () && s.path [0] == ' ') s.path.erase (0, 1);
      const string key = lower (utf8 (file_of (wide (s.path))));
      auto it = seen.find (key);
      if (it == seen.end ()) { s.times = 1; seen [key] = s; }
      else ++it->second.times;
    }
    else if (freed && l.text.find (") freed '") != string::npos)
      freed->push_back ({ between (l.text, "freed '", "' from"), l });
  }
  return seen;
}

static json load_seen_json (const LoadSeen& s)
{
  json j = { { "by", s.caller }, { "api", s.api } };
  if (! s.symbol.empty () && s.symbol != "(null)") j ["call_in"] = s.symbol;
  j ["asked_for"] = s.path;
  if (s.times > 1) j ["times"] = s.times;
  return j;
}

// ---- sk_modules --------------------------------------------------------------------

static json tool_modules (const json& a)
{
  require (MEMORY, "Reading the game's loader");
  const Reader r = reader ();
  const Loader l = read_loader (r);

  const string filter  = lower (a.value ("filter", ""));
  const bool   windows = a.value ("windows", true);
  const size_t limit   = (size_t)std::clamp (a.value ("limit", 400), 1, 4096);

  json notes = json::array ();
  std::vector <std::pair <string, LogLine>> freed;
  const auto seen = loads_seen (read_sk_logs ({ }, notes), &freed);

  json list = json::array ();
  size_t matching = 0, with_time = 0;
  std::vector <const LoadedModule*> stuck;

  for (auto& m : l.modules)
  {
    const char* state = module_state (m);
    if (state) stuck.push_back (&m);
    if (m.loaded) ++with_time;

    const bool system = in_windows (m.path);
    if (! windows && system && ! state) continue;
    if (! filter.empty () && lower (utf8 (m.path)).find (filter) == string::npos) continue;
    if (++matching > limit) continue;

    json j = { { "n", m.order }, { "name", m.name } };
    if (! system)  j ["path"] = utf8 (m.path);
    if (m.loaded)  j ["ms"]   = since_start (m.loaded);
    j ["reason"] = m.order == 1 ? "the game's exe" : load_reason (m.reason);
    if (m.parent) if (auto p = loaded_at (l, m.parent)) j ["for"] = p->name;
    if (is_special_k (m.path)) j ["kind"] = "Special K";
    else if (const char* k = module_kind (lower (wide (m.name)))) j ["kind"] = k;
    if (state) j ["state"] = state;

    auto s = seen.find (lower (m.name));
    if (s != seen.end ()) j ["special_k_saw"] = load_seen_json (s->second);
    list.push_back (j);
  }

  json out = { { "modules", list }, { "total", l.modules.size () } };
  if (matching > limit) out ["not_shown"] = matching - limit;
  out ["loader_lock"] = loader_lock_json (l);

  if (! stuck.empty ())
  {
    json s = json::array ();
    for (auto m : stuck) s.push_back ({ { "name", m->name }, { "state", module_state (*m) } });
    out ["not_ready"] = s;
  }

  if (! freed.empty ())
  {
    json f = json::array ();
    for (auto& x : freed) f.push_back ({ { "module", x.first }, { "ms", since_start (x.second.time) } });
    out ["freed"] = f;
  }

  if (! with_time) notes.push_back ("Windows did not say when modules were loaded (it does from Windows 8)");
  if (seen.empty ())
    notes.push_back ("Special K's log says nothing about who loaded what: its debug option for loads may be off");
  notes.push_back ("ms: since the process started. for: the module that needed it, if Windows knows. n: order of loading");
  out ["notes"] = notes;
  return out;
}

// ---- sk_timeline -------------------------------------------------------------------

static u64 thread_start_address (DWORD tid)
{
  using Query = LONG (NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);
  static auto query = (Query)GetProcAddress (GetModuleHandleW (L"ntdll"), "NtQueryInformationThread");

  u64    start = 0;
  HANDLE h     = OpenThread (THREAD_QUERY_INFORMATION, FALSE, tid);
  if (h && query)
  {
    ULONG_PTR p = 0;
    if (query (h, 9 /* ThreadQuerySetWin32StartAddress */, &p, sizeof (p), nullptr) >= 0) start = p;
  }
  if (h) CloseHandle (h);
  return start;
}

static u64 thread_created (DWORD tid)
{
  FILETIME a, b, c, d;
  HANDLE   h = OpenThread (THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
  u64      t = 0;
  if (h && GetThreadTimes (h, &a, &b, &c, &d)) t = ((u64)a.dwHighDateTime << 32) | a.dwLowDateTime;
  if (h) CloseHandle (h);
  return t;
}

static json tool_timeline (const json& a)
{
  require (MEMORY, "Reading the game's loader");
  const Reader r = reader ();
  const Loader l = read_loader (r);

  const double from   = a.value ("from_ms", 0.0), to = a.value ("to_ms", 1e12);
  const string filter = lower (a.value ("filter", ""));
  const size_t limit  = (size_t)std::clamp (a.value ("limit", 200), 1, 5000);

  std::set <string> kinds = { "thread", "module", "log" };
  if (a.contains ("kinds"))
  {
    kinds.clear ();
    for (auto& k : strings_of (a, "kinds", 3))
    {
      if (k != "thread" && k != "module" && k != "log") throw Error { "kinds are thread, module and log" };
      kinds.insert (k);
    }
  }

  json notes = json::array ();
  std::vector <string> files;
  if (a.contains ("logs")) files = strings_of (a, "logs", 32);
  const auto lines = kinds.count ("log") || kinds.count ("module") ? read_sk_logs (files, notes) : std::vector <LogLine> ();
  const auto seen  = loads_seen (lines, nullptr);

  struct Event { u64 time; const char* kind; json what; string text; };
  std::vector <Event> events;
  Walker walker (r);

  if (kinds.count ("module"))
    for (auto& m : l.modules)
    {
      if (! m.loaded) continue;
      string t = m.name + " (" + (m.order == 1 ? "the game's exe" : load_reason (m.reason));
      if (m.parent) if (auto p = loaded_at (l, m.parent)) t += ", for " + p->name;
      auto s = seen.find (lower (m.name));
      if (s != seen.end ()) t += ", " + s->second.api + " by " + s->second.caller;
      t += ")";
      if (const char* st = module_state (m)) t += string (" [") + st + "]";
      events.push_back ({ m.loaded, "module", nullptr, t });
    }

  if (kinds.count ("thread"))
    for (DWORD tid : threads_of (g_game.pid))
    {
      const u64 t = thread_created (tid);
      if (! t) continue;
      json   j    = thread_json (tid);
      const u64 at = thread_start_address (tid);
      if (at) j ["starts_in"] = walker.name (at, true);
      string text = "thread " + std::to_string (tid);
      if (j.contains ("name")) text += " \"" + j ["name"].get <string> () + "\"";
      if (at) text += " starts in " + j ["starts_in"].get <string> ();
      events.push_back ({ t, "thread", nullptr, text });
    }

  if (kinds.count ("log"))
    for (auto& x : lines) events.push_back ({ x.time, "log", x.file, x.text });

  std::stable_sort (events.begin (), events.end (), [](const Event& x, const Event& y) { return x.time < y.time; });

  json list = json::array ();
  size_t total = 0;
  double more_at = -1;
  struct Gap { double ms, after; string before, next; };
  std::vector <Gap> gaps;
  const Event* prev = nullptr;

  for (auto& e : events)
  {
    const double ms = since_start (e.time);
    if (ms < from || ms > to) continue;
    if (! filter.empty () && lower (e.text).find (filter) == string::npos && (! e.what.is_string () || lower (e.what.get <string> ()).find (filter) == string::npos)) continue;

    if (prev)
    {
      const double gap = ms - since_start (prev->time);
      if (gap >= 100) gaps.push_back ({ (double)(long long)(gap * 10 + .5) / 10, since_start (prev->time), prev->text.substr (0, 120), e.text.substr (0, 120) });
    }
    prev = &e;

    if (++total > limit) { if (more_at < 0) more_at = ms; continue; }
    json j = { { "ms", ms }, { "kind", e.kind }, { "text", e.text } };
    if (e.what.is_string ()) j ["log"] = e.what;
    list.push_back (j);
  }

  std::stable_sort (gaps.begin (), gaps.end (), [](const Gap& x, const Gap& y) { return x.ms > y.ms; });
  json g = json::array ();
  for (size_t i = 0; i < gaps.size () && i < 5; ++i)
    g.push_back ({ { "ms", gaps [i].ms }, { "from_ms", gaps [i].after }, { "after", gaps [i].before }, { "before", gaps [i].next } });

  json out = { { "events", list }, { "shown", list.size () }, { "matching", total }, { "longest_gaps", g } };
  if (more_at >= 0) out ["more_from_ms"] = more_at;

  // What holds things up at the moment
  json now = { { "ms", since_start (now_filetime ()) }, { "threads", threads_of (g_game.pid).size () }, { "loader_lock", loader_lock_json (l) } };
  json stuck = json::array ();
  for (auto& m : l.modules) if (const char* s = module_state (m)) stuck.push_back ({ { "name", m.name }, { "state", s } });
  if (! stuck.empty ()) now ["modules_not_ready"] = stuck;
  out ["now"] = now;

  notes.push_back ("Threads that have ended are not listed, and nor is what waits on events or slim locks: sk_stacks shows that");
  if (kinds.count ("log") && lines.empty ()) notes.push_back ("No log of Special K has lines of this run");
  out ["notes"] = notes;
  return out;
}

// ---- sk_hooks ----------------------------------------------------------------------

// Where a jump at this address goes, and how long it is; 0 if it is not one of the kinds that hooks use
static u64 jump_target (const Reader& r, u64 at, const BYTE* b, size_t n, size_t* len)
{
  auto i32  = [&](size_t o) { int v; memcpy (&v, b + o, 4); return (long long)v; };
  auto u32  = [&](size_t o) { DWORD v; memcpy (&v, b + o, 4); return (u64)v; };
  auto fit  = [&](u64 v) { return r.x64 ? v : v & 0xFFFFFFFF; };
  auto slot = [&](u64 p) { u64 v = 0; return r.read (p, &v, r.x64 ? 8 : 4) ? v : 0ull; };

  if (n >= 5 && b [0] == 0xE9)                                   { *len = 5;  return fit (at + 5 + i32 (1)); }
  if (n >= 2 && b [0] == 0xEB)                                   { *len = 2;  return fit (at + 2 + (signed char)b [1]); }
  if (n >= 6 && b [0] == 0xFF && b [1] == 0x25)                  { *len = 6;  return slot (r.x64 ? at + 6 + i32 (2) : u32 (2)); }
  if (r.x64 && n >= 7 && b [0] == 0x48 && b [1] == 0xFF && b [2] == 0x25) { *len = 7; return slot (at + 7 + i32 (3)); }
  if (r.x64 && n >= 12 && b [0] == 0x48 && b [1] == 0xB8 && b [10] == 0xFF && b [11] == 0xE0)
  { u64 v; memcpy (&v, b + 2, 8); *len = 12; return v; }
  if (r.x64 && n >= 13 && b [0] == 0x49 && b [1] == 0xBB && b [10] == 0x41 && b [11] == 0xFF && b [12] == 0xE3)
  { u64 v; memcpy (&v, b + 2, 8); *len = 13; return v; }
  if (r.x64 && n >= 14 && b [0] == 0x68 && b [5] == 0xC7 && b [6] == 0x44 && b [7] == 0x24 && b [8] == 0x04 && b [13] == 0xC3)
  { *len = 14; return u32 (1) | (u32 (9) << 32); }
  if (n >= 6 && b [0] == 0x68 && b [5] == 0xC3)                  { *len = 6;  return u32 (1); }
  return 0;
}

static string owner_kind (const Reader& r, const Mod* m)
{
  if (! m)                                       return "no module: memory made while running";
  if (m == &r.mods [0])                          return "the game";
  if (is_special_k (m->path))                    return "Special K";
  if (lower (m->name).find ("sk-bridge") == 0 || lower (m->name).find ("sk-probe") == 0) return "sk-devtools";
  if (const char* k = module_kind (lower (wide (m->name)))) return k;
  return in_windows (m->path) ? "Windows" : "other";
}

static const std::set <string>& default_hook_modules (void)
{
  static const std::set <string> s = {
    "ntdll.dll", "kernel32.dll", "kernelbase.dll", "user32.dll", "win32u.dll", "gdi32.dll", "gdi32full.dll", "dxgi.dll", "d3d11.dll",
    "d3d12.dll", "d3d12core.dll", "d3d9.dll", "d3d10.dll", "d3d10_1.dll", "d3d10core.dll", "d3d8.dll", "ddraw.dll", "opengl32.dll",
    "vulkan-1.dll", "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll", "dinput8.dll", "dinput.dll", "hid.dll", "setupapi.dll",
    "winmm.dll", "combase.dll", "ole32.dll", "dwmapi.dll", "ws2_32.dll", "steam_api.dll", "steam_api64.dll", "nvapi.dll", "nvapi64.dll",
    "amdxc64.dll", "gameinput.dll", "dbghelp.dll", "shell32.dll" };
  return s;
}

// Relocates a module read from its file to where it is in the game
static void relocate (Image& f, u64 base)
{
  const u64 delta = base - f.base, pe = f.at <DWORD> (0x3C), dirs = pe + 24 + (f.x64 ? 112 : 96);
  const u64 rva   = f.at <DWORD> (dirs + 5 * 8), size = f.at <DWORD> (dirs + 5 * 8 + 4);
  if (! delta || ! rva || ! size) return;

  for (u64 block = rva; block + 8 <= rva + size && block + 8 <= f.b.size ();)
  {
    const u64 page = f.at <DWORD> (block), bytes = f.at <DWORD> (block + 4);
    if (bytes < 8) break;
    for (u64 e = block + 8; e + 2 <= block + bytes && e + 2 <= f.b.size (); e += 2)
    {
      const WORD w = f.at <WORD> (e);
      const u64  at = page + (w & 0xFFF);
      if ((w >> 12) == IMAGE_REL_BASED_HIGHLOW && at + 4 <= f.b.size ()) { DWORD v; memcpy (&v, &f.b [at], 4); v += (DWORD)delta; memcpy (&f.b [at], &v, 4); }
      if ((w >> 12) == IMAGE_REL_BASED_DIR64   && at + 8 <= f.b.size ()) { u64 v;   memcpy (&v, &f.b [at], 8); v += delta;        memcpy (&f.b [at], &v, 8); }
    }
    block += bytes;
  }
  f.base = base;
}

struct HookCheck { json hooks = json::array (); size_t changes = 0; bool widely = false; string error; };

// Compares a module's code in the game with its file, and says where each change leads
static HookCheck check_code (const Reader& r, Walker& walker, const Mod& m, size_t most)
{
  HookCheck c;
  Image f;
  try { f = file_image (m.path); }
  catch (const Error& e) { c.error = e.text; return c; }
  if (f.x64 != r.x64 || f.size != m.size) { c.error = "the file is not the one loaded"; return c; }
  relocate (f, m.base);

  const u64 pe = f.at <DWORD> (0x3C), dirs = pe + 24 + (f.x64 ? 112 : 96);
  const u64 iat = f.at <DWORD> (dirs + 12 * 8), iat_size = f.at <DWORD> (dirs + 12 * 8 + 4);

  struct Range { u64 begin, end; };
  std::vector <Range> ranges;
  std::vector <BYTE> live (4096);

  for (auto& s : f.sections)
  {
    if (! s.code || s.writable || s.name == "fothk") continue; // Windows 11 rewrites its function override thunks when it loads a module
    for (u64 page = s.rva & ~0xFFFull; page < s.rva + s.size && page < f.b.size (); page += 4096)
    {
      const size_t n = (size_t)std::min <u64> (4096, f.b.size () - page);
      if (! r.read (m.base + page, live.data (), n)) continue;
      for (size_t i = 0; i < n; ++i)
      {
        const u64 rva = page + i;
        if (rva < s.rva || rva >= s.rva + s.size || live [i] == f.b [(size_t)rva]) continue;
        if (rva >= iat && rva < iat + iat_size) continue;
        if (! ranges.empty () && rva <= ranges.back ().end + 8) ranges.back ().end = rva + 1;
        else ranges.push_back ({ rva, rva + 1 });
      }
    }
  }

  c.changes = ranges.size ();
  if (ranges.size () > 300) { c.widely = true; return c; } // Packed, or made while running

  for (auto& g : ranges)
  {
    if (c.hooks.size () >= most) break;

    // The jump may begin a little before the first changed byte, if that byte happened to be the same
    u64 start = 0, to = 0;
    size_t len = 0;
    for (u64 back = 0; back <= 5 && back <= g.begin && ! to; ++back)
    {
      BYTE b [16] = { };
      const u64 at = m.base + g.begin - back;
      if (! r.read (at, b, sizeof (b))) continue;
      const u64 t = jump_target (r, at, b, sizeof (b), &len);
      if (t && at + len > m.base + g.begin) { start = at; to = t; }
    }

    BYTE before [16] = { }, after [16] = { };
    const size_t shown = (size_t)std::min <u64> (16, g.end - g.begin);
    memcpy (before, &f.b [(size_t)g.begin], shown);
    r.read (m.base + g.begin, after, shown);

    json h = { { "at", walker.name (start ? start : m.base + g.begin, true) }, { "address", r.text (start ? start : m.base + g.begin) } };
    if (! to)
    {
      h ["kind"]   = "changed";
      h ["was"]    = hex_bytes (before, shown);
      h ["now"]    = hex_bytes (after, shown);
      h ["bytes"]  = g.end - g.begin;
      c.hooks.push_back (h);
      continue;
    }

    // Through relays, to the code that does the work
    json chain = json::array ();
    u64  at    = to;
    for (int hop = 0; hop < 8 && at; ++hop)
    {
      chain.push_back (walker.name (at, true));
      BYTE   b [16];
      size_t l = 0;
      const u64 next = r.read (at, b, sizeof (b)) ? jump_target (r, at, b, sizeof (b), &l) : 0;
      if (! next) break;
      at = next;
    }
    const Mod* owner = r.module_at (at);
    h ["kind"]       = "jump";
    h ["to"]         = chain;
    h ["owner"]      = owner ? owner->name : "none";
    h ["owner_kind"] = owner_kind (r, owner);
    c.hooks.push_back (h);
  }
  return c;
}

// Pointers in a module's import table that lead somewhere else than to the module it imports from
static json check_imports (const Reader& r, Walker& walker, const Mod& m, size_t most)
{
  json list = json::array ();
  BYTE h [4096];
  if (! r.read (m.base, h, sizeof (h))) return list;
  DWORD pe;
  memcpy (&pe, h + 0x3C, 4);
  if (pe > sizeof (h) - 256) return list;
  const u64 dirs = pe + 24 + (r.x64 ? 112 : 96);
  DWORD imp;
  memcpy (&imp, h + dirs + 8, 4);
  if (! imp) return list;

  const size_t ptr = r.x64 ? 8 : 4;
  for (u64 d = m.base + imp;; d += 20)
  {
    DWORD desc [5];
    if (! r.read (d, desc, sizeof (desc)) || ! desc [3] || ! desc [4]) break;

    char dll [256] = { };
    r.read (m.base + desc [3], dll, 255);
    const Mod* expected = nullptr;
    for (auto& x : r.mods) if (_stricmp (x.name.c_str (), dll) == 0) { expected = &x; break; }
    const bool api_set = _strnicmp (dll, "api-", 4) == 0 || _strnicmp (dll, "ext-", 4) == 0;

    for (u64 i = 0; i < 65536; ++i)
    {
      u64 to = 0, name = 0;
      if (! r.read (m.base + desc [4] + i * ptr, &to, ptr) || ! to) break;
      if (desc [0]) r.read (m.base + desc [0] + i * ptr, &name, ptr);

      const Mod* now = r.module_at (to);
      bool fine = now && (now == expected || (in_windows (now->path) && (api_set || (expected && in_windows (expected->path)))));
      if (fine) continue;

      string fn;
      const u64 high = r.x64 ? 1ull << 63 : 1ull << 31;
      if (name & high) fn = "#" + std::to_string (name & 0xFFFF);
      else if (name)
      {
        char s [128] = { };
        r.read (m.base + name + 2, s, 127);
        fn = s;
      }

      json j = { { "in", m.name }, { "imports", string (dll) + "!" + fn }, { "points_to", walker.name (to, true) },
                 { "owner", now ? now->name : "none" }, { "owner_kind", owner_kind (r, now) } };
      list.push_back (j);
      if (list.size () >= most) return list;
    }
  }
  return list;
}

static json tool_hooks (const json& a)
{
  require (MEMORY, "Reading the game's code");
  const Reader r = reader ();

  const size_t limit = (size_t)std::clamp (a.value ("limit", 100), 1, 2000);
  const string owner = lower (a.value ("owner", ""));

  // A 32-bit game also has 64-bit modules of Windows, and can be listed twice
  std::vector <const Mod*> usable;
  std::set <u64> bases;
  for (auto& m : r.mods)
  {
    BYTE h [1024];
    DWORD pe = 0;
    WORD  magic = 0;
    if (! r.read (m.base, h, sizeof (h))) continue;
    memcpy (&pe, h + 0x3C, 4);
    if (pe > sizeof (h) - 32) continue;
    memcpy (&magic, h + pe + 24, 2);
    if ((magic == 0x20B) == r.x64 && bases.insert (m.base).second) usable.push_back (&m);
  }
  auto ours = [](const Mod* m) { return is_special_k (m->path) || lower (m->name).find ("sk-") == 0; };

  std::vector <const Mod*> chosen;
  bool all = false;
  if (a.contains ("modules"))
  {
    for (auto& s : strings_of (a, "modules", 256))
    {
      if (s == "*") { all = true; continue; }
      const Mod* found = nullptr;
      for (auto m : usable) if (lower (m->name) == lower (s) || lower (m->name) == lower (s) + ".dll") { found = m; break; }
      if (! found) throw Error { "No module " + s + " is loaded in the game" };
      chosen.push_back (found);
    }
  }
  if (all || ! a.contains ("modules"))
    for (auto m : usable)
    {
      if (ours (m)) continue;
      if (all ? m != &r.mods [0] : default_hook_modules ().count (lower (m->name)) != 0) chosen.push_back (m);
    }
  std::sort (chosen.begin (), chosen.end ());
  chosen.erase (std::unique (chosen.begin (), chosen.end ()), chosen.end ());

  Walker walker (r);
  json   hooks = json::array (), checked = json::array (), imports = json::array (), notes = json::array ();
  std::map <string, int> by_owner;
  size_t hidden = 0;

  auto keep = [&](json& list, const json& h)
  {
    const string o = h.value ("owner", "") + " " + h.value ("owner_kind", "");
    if (! owner.empty () && lower (o).find (owner) == string::npos) return;
    ++by_owner [h.contains ("owner") ? h ["owner"].get <string> () + " (" + h.value ("owner_kind", "") + ")" : "changed, not a jump"];
    if (hooks.size () + imports.size () >= limit) { ++hidden; return; }
    list.push_back (h);
  };

  for (auto m : chosen)
  {
    HookCheck c = check_code (r, walker, *m, limit + 64);
    json j = { { "module", m->name }, { "changes", c.changes } };
    if (! c.error.empty ()) j ["error"] = c.error;
    if (c.widely) j ["note"] = "Changed in too many places to list: packed, or code made while running";
    checked.push_back (j);
    for (auto& h : c.hooks) keep (hooks, h);
  }

  if (a.value ("imports", true))
  {
    // The game's import tables, and those of other modules that are not part of Windows
    for (auto m : usable)
    {
      if (ours (m) || (m != &r.mods [0] && in_windows (m->path))) continue;
      for (auto& h : check_imports (r, walker, *m, limit + 64)) keep (imports, h);
    }
  }

  json out = { { "hooks", hooks }, { "import_hooks", imports }, { "by_owner", by_owner }, { "checked", checked } };
  if (hidden) out ["not_shown"] = hidden;
  notes.push_back ("Only the first hook of each function shows: one that something else put in later is reached from its owner's code, not from the function");
  notes.push_back ("Special K's own code and import table, and code that is writable, are not checked. Changes in a module's file on disk since it loaded look like hooks");
  if (! walker.symbols ()) notes.push_back ("No matching PDB next to Special K: its functions have no names");
  out ["notes"] = notes;
  return out;
}
