// Traces the game's file opens and reads. Part of bridge.cpp.
//
// Hooks ntdll's NtCreateFile, NtOpenFile and NtReadFile through Special K's hook functions: everything that opens or reads
// a file goes through them (CreateFileW, CreateFile2, fopen, ReadFile...). Special K hooks CreateFileW and ReadFile itself
// for HID input, so those are left alone. Each call is noted in a fixed buffer, without locks or allocations, with its
// time, thread and a few return addresses. Frames are recorded at the same time (g_rec), so reads can be put in frames.
// The hooks are made once, and only disabled on stop or disconnect: a game thread may be in one of them, about to call the
// original through its trampoline, which must stay.

#include <intrin.h>

enum { IO_OPEN = 1, IO_READ = 2 };
static const int IO_FRAMES = 6;

struct IoEvent
{
  LONGLONG            t0, t1;
  unsigned long long  handle, size, offset;
  unsigned long long  stack [IO_FRAMES];
  LONG                status;
  DWORD               tid;
  DWORD               path;      // For opens: 1 + its index in g_io.paths, or 0
  volatile LONG       done;      // Written last
  BYTE                kind;
  BYTE                relative;  // The path is relative to another handle
};

static const LONG IO_EVENTS = 1 << 16, IO_PATHS = 1 << 13, IO_PATH_CHARS = 260;

static struct Io
{
  IoEvent*        events = nullptr;
  wchar_t*        paths  = nullptr;     // IO_PATHS of IO_PATH_CHARS
  volatile LONG   next = 0, next_path = 0, dropped = 0;
  volatile LONG   on = 0;
  LONGLONG        start = 0, until = 0, freq = 1;
  DWORD           skip [4] = { };      // The bridge's own threads
  bool            hooked = false;
} g_io;

struct NtUnicodeString { USHORT length, maximum; wchar_t* buffer; };
struct NtObjectAttributes { ULONG length; HANDLE root; NtUnicodeString* name; ULONG attributes; void* sd; void* qos; };
struct NtIoStatus { union { LONG status; void* pointer; }; ULONG_PTR information; };

using NtCreateFile_t = LONG (NTAPI *)(HANDLE*, ACCESS_MASK, NtObjectAttributes*, NtIoStatus*, LARGE_INTEGER*, ULONG, ULONG, ULONG, ULONG, void*, ULONG);
using NtOpenFile_t   = LONG (NTAPI *)(HANDLE*, ACCESS_MASK, NtObjectAttributes*, NtIoStatus*, ULONG, ULONG);
using NtReadFile_t   = LONG (NTAPI *)(HANDLE, HANDLE, void*, void*, NtIoStatus*, void*, ULONG, LARGE_INTEGER*, ULONG*);

static NtCreateFile_t o_NtCreateFile;
static NtOpenFile_t   o_NtOpenFile;
static NtReadFile_t   o_NtReadFile;

static bool io_wanted (LONGLONG* t0)
{
  if (! g_io.on) return false;
  const DWORD tid = GetCurrentThreadId ();
  for (DWORD s : g_io.skip) if (s == tid) return false;
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  *t0 = now.QuadPart;
  return now.QuadPart < g_io.until;
}

// Copies a path the game passed; it may be bad, which the call itself then reports
static DWORD io_path (const NtObjectAttributes* a, BYTE* relative)
{
  __try
  {
    if (! a || ! a->name || ! a->name->buffer) return 0;
    const LONG i = InterlockedIncrement (&g_io.next_path) - 1;
    if (i >= IO_PATHS) return 0;
    wchar_t*     to = g_io.paths + (size_t)i * IO_PATH_CHARS;
    const size_t n  = std::min <size_t> (a->name->length / sizeof (wchar_t), IO_PATH_CHARS - 1);
    memcpy (to, a->name->buffer, n * sizeof (wchar_t));
    to [n]    = 0;
    *relative = a->root != nullptr;
    return (DWORD)i + 1;
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static void io_note (BYTE kind, LONGLONG t0, unsigned long long handle, unsigned long long size, unsigned long long offset, LONG status,
                     DWORD path, BYTE relative, void** stack)
{
  const LONG i = InterlockedIncrement (&g_io.next) - 1;
  if (i >= IO_EVENTS) { InterlockedIncrement (&g_io.dropped); return; }
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  IoEvent& e = g_io.events [i];
  e.t0 = t0; e.t1 = now.QuadPart; e.handle = handle; e.size = size; e.offset = offset; e.status = status;
  e.tid = GetCurrentThreadId (); e.path = path; e.kind = kind; e.relative = relative;
  for (int k = 0; k < IO_FRAMES; ++k) e.stack [k] = (unsigned long long)(uintptr_t)stack [k];
  MemoryBarrier ();
  e.done = 1;
}

static LONG NTAPI t_NtCreateFile (HANDLE* h, ACCESS_MASK access, NtObjectAttributes* a, NtIoStatus* io, LARGE_INTEGER* alloc,
                                  ULONG attributes, ULONG share, ULONG disposition, ULONG options, void* ea, ULONG ea_size)
{
  LONGLONG t0;
  if (! io_wanted (&t0)) return o_NtCreateFile (h, access, a, io, alloc, attributes, share, disposition, options, ea, ea_size);
  void* stack [IO_FRAMES] = { };
  RtlCaptureStackBackTrace (1, IO_FRAMES, stack, nullptr);
  BYTE  relative = 0;
  DWORD path     = io_path (a, &relative);
  const LONG r = o_NtCreateFile (h, access, a, io, alloc, attributes, share, disposition, options, ea, ea_size);
  HANDLE got = nullptr;
  __try { if (r >= 0 && h) got = *h; } __except (EXCEPTION_EXECUTE_HANDLER) { }
  io_note (IO_OPEN, t0, (unsigned long long)(uintptr_t)got, 0, 0, r, path, relative, stack);
  return r;
}

static LONG NTAPI t_NtOpenFile (HANDLE* h, ACCESS_MASK access, NtObjectAttributes* a, NtIoStatus* io, ULONG share, ULONG options)
{
  LONGLONG t0;
  if (! io_wanted (&t0)) return o_NtOpenFile (h, access, a, io, share, options);
  void* stack [IO_FRAMES] = { };
  RtlCaptureStackBackTrace (1, IO_FRAMES, stack, nullptr);
  BYTE  relative = 0;
  DWORD path     = io_path (a, &relative);
  const LONG r = o_NtOpenFile (h, access, a, io, share, options);
  HANDLE got = nullptr;
  __try { if (r >= 0 && h) got = *h; } __except (EXCEPTION_EXECUTE_HANDLER) { }
  io_note (IO_OPEN, t0, (unsigned long long)(uintptr_t)got, 0, 0, r, path, relative, stack);
  return r;
}

static LONG NTAPI t_NtReadFile (HANDLE h, HANDLE event, void* apc, void* context, NtIoStatus* io, void* buffer, ULONG length,
                                LARGE_INTEGER* offset, ULONG* key)
{
  LONGLONG t0;
  if (! io_wanted (&t0)) return o_NtReadFile (h, event, apc, context, io, buffer, length, offset, key);
  void* stack [IO_FRAMES] = { };
  RtlCaptureStackBackTrace (1, IO_FRAMES, stack, nullptr);
  unsigned long long at = ~0ull;
  __try { if (offset) at = (unsigned long long)offset->QuadPart; } __except (EXCEPTION_EXECUTE_HANDLER) { }
  const LONG r = o_NtReadFile (h, event, apc, context, io, buffer, length, offset, key);
  unsigned long long got = length;
  __try { if (r == 0 && io) got = io->information; } __except (EXCEPTION_EXECUTE_HANDLER) { }
  io_note (IO_READ, t0, (unsigned long long)(uintptr_t)h, got, at, r, 0, 0, stack);
  return r;
}

// ---- Hooks ----

using SkCreateHook_t = int (__stdcall *)(const wchar_t*, void*, void*, void**);
using SkHook_t       = int (__stdcall *)(void*);

struct IoHook { const char* name; const wchar_t* label; void* detour; void** original; void* target; bool on; };
static IoHook g_io_hooks [] = {
  { "NtCreateFile", L"sk-bridge NtCreateFile", (void *)t_NtCreateFile, (void **)&o_NtCreateFile, nullptr, false },
  { "NtOpenFile",   L"sk-bridge NtOpenFile",   (void *)t_NtOpenFile,   (void **)&o_NtOpenFile,   nullptr, false },
  { "NtReadFile",   L"sk-bridge NtReadFile",   (void *)t_NtReadFile,   (void **)&o_NtReadFile,   nullptr, false } };

static void io_unhook (void)
{
  InterlockedExchange (&g_io.on, 0);
  auto disable = (SkHook_t)GetProcAddress (g_sk, "SK_DisableHook");
  for (auto& h : g_io_hooks)
    if (h.on && disable && disable (h.target) == 0) h.on = false;
  g_io.hooked = false;
}

static json io_hook (void)
{
  auto create = (SkCreateHook_t)GetProcAddress (g_sk, "SK_CreateFuncHook");
  auto enable = (SkHook_t)      GetProcAddress (g_sk, "SK_EnableHook");
  if (! create || ! enable) throw Error { "This Special K does not export SK_CreateFuncHook and SK_EnableHook" };

  HMODULE ntdll = GetModuleHandleW (L"ntdll");
  json not_hooked = json::object ();
  for (auto& h : g_io_hooks)
  {
    if (h.target)   // Made before: only enabled again
    {
      const int r = h.on ? 0 : enable (h.target);
      if (r == 0) h.on = true; else not_hooked [h.name] = "MinHook status " + std::to_string (r);
      continue;
    }
    BYTE* code = (BYTE *)GetProcAddress (ntdll, h.name);
    if (! code) { not_hooked [h.name] = "not found"; continue; }
    // Hooked by another program already: hooking it again through Special K could take that hook away
    if (code [0] == 0xE9 || code [0] == 0xEB || (code [0] == 0xFF && code [1] == 0x25) || code [0] == 0x68)
    { not_hooked [h.name] = "already hooked by something else"; continue; }
    int r = create (h.label, code, h.detour, h.original);   // Special K may keep the name
    if (r == 0) h.target = code;
    if (r == 0) r = enable (code);
    if (r == 0) h.on = true;
    else        not_hooked [h.name] = "MinHook status " + std::to_string (r);
  }
  g_io.hooked = true;
  return not_hooked;
}

// ---- What it saw ----

struct IoFile { std::string path; unsigned long long opens = 0, reads = 0, bytes = 0; double read_ms = 0, first_ms = -1, last_ms = 0; };

static std::string io_text (const wchar_t* w)
{
  std::wstring s (w);
  if (s.rfind (L"\\??\\", 0) == 0) s = s.substr (4);
  if (s.rfind (L"UNC\\", 0) == 0) s = L"\\\\" + s.substr (4);
  return utf8 (s);
}

// Of handles the game opened before the trace: what they are now, on another thread, as asking can block on some pipes
struct IoNames { std::vector <unsigned long long> handles; std::vector <std::string> names; volatile LONG users = 2; };

static DWORD WINAPI io_name_thread (void* p)
{
  IoNames* n = (IoNames *)p;
  for (auto h : n->handles)
  {
    std::string s;
    if (GetFileType ((HANDLE)(uintptr_t)h) == FILE_TYPE_DISK)
    {
      wchar_t b [1024];
      const DWORD k = GetFinalPathNameByHandleW ((HANDLE)(uintptr_t)h, b, 1023, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
      if (k && k < 1023) s = io_text (b);
    }
    n->names.push_back (s);
  }
  if (InterlockedDecrement (&n->users) == 0) delete n;
  return 0;
}

static std::map <unsigned long long, std::string> io_names_now (const std::vector <unsigned long long>& handles)
{
  std::map <unsigned long long, std::string> out;
  if (handles.empty ()) return out;
  IoNames* n = new IoNames;
  n->handles = handles;
  HANDLE t = CreateThread (nullptr, 0, io_name_thread, n, 0, nullptr);
  if (! t) { delete n; return out; }
  const bool done = WaitForSingleObject (t, 2000) == WAIT_OBJECT_0;
  CloseHandle (t);
  if (done) for (size_t i = 0; i < n->names.size (); ++i) out [n->handles [i]] = n->names [i];
  if (InterlockedDecrement (&n->users) == 0) delete n;
  return out;
}

static json io_report (const json& q)
{
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  const double freq = (double)g_io.freq;
  auto ms_of   = [&](LONGLONG t) { return (double)(t - g_io.start) * 1000 / freq; };
  auto rounded = [](double v) { return (double)(long long)(v * 100 + (v < 0 ? -.5 : .5)) / 100; };
  const bool all   = q.value ("all", false);
  const int  limit = std::clamp (q.value ("limit", 30), 1, 500);

  // Events in order of when they started
  const LONG n = std::min ((LONG)g_io.next, IO_EVENTS);
  std::vector <const IoEvent*> list;
  if (g_io.events)
    for (LONG i = 0; i < n; ++i)
      if (g_io.events [i].done && g_io.events [i].t0 >= g_io.start) list.push_back (&g_io.events [i]);
  std::stable_sort (list.begin (), list.end (), [](const IoEvent* a, const IoEvent* b) { return a->t0 < b->t0; });

  // A read's file is the last open, before it, that returned its handle: a handle is only reused after it was closed
  std::map <unsigned long long, std::string> open_now;
  std::vector <std::string> path_of (list.size ());
  std::set <unsigned long long> unknown;
  for (size_t i = 0; i < list.size (); ++i)
  {
    const IoEvent& e = *list [i];
    if (e.kind == IO_OPEN)
    {
      std::string p = e.path ? io_text (g_io.paths + (size_t)(e.path - 1) * IO_PATH_CHARS) : "(no name)";
      if (e.relative) p = "(relative) " + p;
      path_of [i] = p;
      if (e.status >= 0 && e.handle) open_now [e.handle] = p;
    }
    else
    {
      auto it = open_now.find (e.handle);
      if (it != open_now.end ()) path_of [i] = it->second;
      else unknown.insert (e.handle);
    }
  }
  std::vector <unsigned long long> ask (unknown.begin (), unknown.end ());
  if (ask.size () > 256) ask.resize (256);
  const auto now_names = io_names_now (ask);
  for (size_t i = 0; i < list.size (); ++i)
    if (path_of [i].empty ())
    {
      auto it = now_names.find (list [i]->handle);
      path_of [i] = it != now_names.end () && ! it->second.empty () ? it->second + " (opened before the trace)" : "";
    }

  // Disk files only, unless all: not pipes, devices, or handles that are not files (any more)
  auto shown = [&](const std::string& p)
  {
    if (all) return true;
    if (p.empty ()) return false;
    const std::string s = p.rfind ("(relative) ", 0) == 0 ? p.substr (11) : p;
    return (s.size () > 2 && s [1] == ':' && s [2] == '\\') || s.rfind ("\\\\", 0) == 0 || p.rfind ("(relative) ", 0) == 0;
  };
  auto name_of = [&](size_t i) { return path_of [i].empty () ? "handle " + address_text ((uintptr_t)list [i]->handle) : path_of [i]; };

  // Frames, and which are slow: over slow_ms, or twice the median
  unsigned long long missed = 0;
  const auto stamps = record_take (RECORD_FILES, false, &missed);
  std::vector <double> durations;
  for (size_t k = 1; k < stamps.size (); ++k) durations.push_back ((double)(stamps [k] - stamps [k - 1]) * 1000 / freq);
  double median = 0;
  if (! durations.empty ()) { auto d = durations; std::nth_element (d.begin (), d.begin () + d.size () / 2, d.end ()); median = d [d.size () / 2]; }
  const double slow_ms = q.contains ("slow_ms") ? std::max (q ["slow_ms"].get <double> (), 1.0) : std::max (median * 2, 5.0);

  struct Slow { size_t frame; double at, ms; unsigned long long opens = 0, reads = 0, bytes = 0; double io_ms = 0; std::map <std::string, double> files; };
  std::vector <Slow> slow;
  std::vector <int>  slow_of (stamps.size (), -1);
  for (size_t k = 1; k < stamps.size (); ++k)
    if (durations [k - 1] > slow_ms) { slow_of [k] = (int)slow.size (); slow.push_back ({ k, ms_of ((LONGLONG)stamps [k - 1]), durations [k - 1] }); }

  std::map <std::string, IoFile> files;
  json   in_slow = json::array (), slowest = json::array ();
  std::vector <size_t> by_time;
  unsigned long long total_opens = 0, total_reads = 0, total_bytes = 0, hidden = 0;
  for (size_t i = 0; i < list.size (); ++i)
  {
    const IoEvent& e = *list [i];
    const std::string p = name_of (i);
    if (! shown (path_of [i])) { ++hidden; continue; }
    const double t = ms_of (e.t0), d = (double)(e.t1 - e.t0) * 1000 / freq;
    IoFile& f = files [p];
    f.path = p;
    if (f.first_ms < 0) f.first_ms = t;
    f.last_ms = t;
    if (e.kind == IO_OPEN) { ++f.opens; ++total_opens; }
    else { ++f.reads; ++total_reads; f.bytes += e.size; total_bytes += e.size; f.read_ms += d; }
    by_time.push_back (i);

    // In which frame it started
    const size_t k = std::upper_bound (stamps.begin (), stamps.end (), (unsigned long long)e.t0) - stamps.begin ();
    if (k > 0 && k < stamps.size () && slow_of [k] >= 0)
    {
      Slow& s = slow [slow_of [k]];
      if (e.kind == IO_OPEN) ++s.opens; else { ++s.reads; s.bytes += e.size; }
      s.io_ms += d;
      s.files [p] += d;
    }
  }

  auto event_json = [&](size_t i)
  {
    const IoEvent& e = *list [i];
    json j = { { "call", e.kind == IO_OPEN ? "open" : "read" }, { "file", name_of (i) }, { "t_ms", rounded (ms_of (e.t0)) },
               { "ms", rounded ((double)(e.t1 - e.t0) * 1000 / freq) }, { "thread", e.tid } };
    if (e.kind == IO_READ) { j ["bytes"] = e.size; if (e.offset != ~0ull) j ["offset"] = e.offset; }
    if (e.status < 0 || (e.kind == IO_READ && e.status != 0)) { char s [16]; sprintf_s (s, "0x%08lX", (unsigned long)e.status); j ["status"] = s; }
    json st = json::array ();
    for (auto a : e.stack) if (a) st.push_back (a);
    j ["stack"] = st;
    return j;
  };

  // The slowest calls
  auto order = by_time;
  std::stable_sort (order.begin (), order.end (), [&](size_t a, size_t b) { return list [a]->t1 - list [a]->t0 > list [b]->t1 - list [b]->t0; });
  for (size_t i = 0; i < order.size () && i < (size_t)limit; ++i) slowest.push_back (event_json (order [i]));

  // Slow frames, the slowest first, with what was opened and read in them
  std::stable_sort (slow.begin (), slow.end (), [](const Slow& a, const Slow& b) { return a.ms > b.ms; });
  for (size_t i = 0; i < slow.size () && i < 20; ++i)
  {
    const Slow& s = slow [i];
    std::vector <std::pair <double, std::string>> top;
    for (auto& f : s.files) top.push_back ({ f.second, f.first });
    std::sort (top.begin (), top.end (), [](auto& a, auto& b) { return a.first > b.first; });
    json fl = json::array ();
    for (size_t k = 0; k < top.size () && k < 5; ++k) fl.push_back ({ { "file", top [k].second }, { "ms", rounded (top [k].first) } });
    json calls = json::array ();
    for (size_t k : by_time)
    {
      if (calls.size () >= 10) break;
      const LONGLONG t = list [k]->t0;
      if ((unsigned long long)t >= stamps [s.frame - 1] && (unsigned long long)t < stamps [s.frame]) calls.push_back (event_json (k));
    }
    in_slow.push_back ({ { "at_ms", rounded (s.at) }, { "ms", rounded (s.ms) }, { "opens", s.opens }, { "reads", s.reads }, { "bytes", s.bytes },
                         { "io_ms", rounded (s.io_ms) }, { "files", fl }, { "calls", calls } });
  }

  std::vector <IoFile> fs;
  for (auto& f : files) fs.push_back (f.second);
  std::stable_sort (fs.begin (), fs.end (), [](const IoFile& a, const IoFile& b) { return a.read_ms != b.read_ms ? a.read_ms > b.read_ms : a.opens > b.opens; });
  json fj = json::array ();
  for (size_t i = 0; i < fs.size () && i < (size_t)limit; ++i)
    fj.push_back ({ { "file", fs [i].path }, { "opens", fs [i].opens }, { "reads", fs [i].reads }, { "bytes", fs [i].bytes },
                    { "read_ms", rounded (fs [i].read_ms) }, { "first_ms", rounded (fs [i].first_ms) }, { "last_ms", rounded (fs [i].last_ms) } });

  const double elapsed = ms_of (now.QuadPart);
  json frames = { { "count", durations.size () }, { "slow", slow.size () }, { "slow_ms", rounded (slow_ms) }, { "median_ms", rounded (median) } };
  if (! durations.empty ()) frames ["longest_ms"] = rounded (*std::max_element (durations.begin (), durations.end ()));
  if (missed > durations.size () / 20) frames ["note"] = "Many frames came too fast to tell apart; only long ones are real";

  json r = { { "recording", g_io.on && now.QuadPart < g_io.until }, { "seconds", rounded (std::min (elapsed, (double)(g_io.until - g_io.start) * 1000 / freq) / 1000) },
             { "opens", total_opens }, { "reads", total_reads }, { "bytes", total_bytes }, { "files", fj }, { "total_files", fs.size () },
             { "slowest", slowest }, { "frames", frames }, { "slow_frames", in_slow } };
  if (hidden)        r ["not_files"] = hidden;
  if (g_io.dropped)  r ["dropped"]   = g_io.dropped;
  return r;
}

static json op_files (const json& q)
{
  const std::string action = q.value ("action", "start");

  if (action == "start")
  {
    io_unhook ();
    if (! g_io.events)
    {
      // Once, and kept: a game thread may still be about to write to it
      g_io.events = (IoEvent *)VirtualAlloc (nullptr, sizeof (IoEvent) * IO_EVENTS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      g_io.paths  = (wchar_t *)VirtualAlloc (nullptr, sizeof (wchar_t) * IO_PATH_CHARS * IO_PATHS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (! g_io.events || ! g_io.paths) throw Error { "Out of memory" };
    }
    const double seconds = std::clamp (q.value ("seconds", 10.0), .1, 120.0);
    record_start (RECORD_FILES, (int)(seconds * 1000) + 500);

    for (LONG i = 0; i < IO_EVENTS; ++i) g_io.events [i].done = 0;
    g_io.next = g_io.next_path = g_io.dropped = 0;
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency (&f);
    QueryPerformanceCounter   (&now);
    g_io.freq  = f.QuadPart;
    g_io.start = now.QuadPart;
    g_io.until = now.QuadPart + (LONGLONG)(seconds * (double)f.QuadPart);
    g_io.skip [0] = GetCurrentThreadId ();
    g_io.skip [1] = g_rec.tid;
    g_io.skip [2] = g_guard_tid;

    const json not_hooked = io_hook ();
    if (not_hooked.size () == std::size (g_io_hooks)) { io_unhook (); record_take (RECORD_FILES, true, nullptr); throw Error { "Nothing could be hooked: " + not_hooked.dump () }; }
    MemoryBarrier ();
    InterlockedExchange (&g_io.on, 1);
    audit ("file trace started for " + std::to_string ((int)seconds) + " s");

    json r = { { "recording", true }, { "seconds", seconds } };
    if (! not_hooked.empty ()) r ["not_hooked"] = not_hooked;
    return r;
  }

  if (action == "read") return io_report (q);

  if (action == "stop")
  {
    InterlockedExchange (&g_io.on, 0);
    json r = io_report (q);
    io_unhook ();
    record_take (RECORD_FILES, true, nullptr);
    r ["recording"] = false;
    audit ("file trace stopped");
    return r;
  }

  throw Error { "action must be start, read or stop" };
}
