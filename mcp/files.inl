// Tools that work with files about the game: minidumps of it, and Special K's INI files. Part of server.cpp.
//
// Nothing here runs in the game.

// ---- Dump ----------------------------------------------------------------------------

struct DumpFilter
{
  std::set    <DWORD>                    threads;
  std::vector <std::pair <u64, ULONG>>   memory;   // Added to the dump: the 32-bit stacks of a WOW64 game
  size_t                                 next = 0;
  int                                    stacks = 0;
  std::vector <std::pair <DWORD, u64>>   contexts; // Thread, and where WOW64 saved its 32-bit registers
  bool                                   snapshot = false;
};

static BOOL CALLBACK dump_callback (PVOID p, const PMINIDUMP_CALLBACK_INPUT in, PMINIDUMP_CALLBACK_OUTPUT out)
{
  DumpFilter& f = *(DumpFilter *)p;
  if (in->CallbackType == IncludeThreadCallback) return f.threads.empty () || f.threads.count (in->IncludeThread.ThreadId);
  if (in->CallbackType == IsProcessSnapshotCallback) { if (f.snapshot) out->Status = S_FALSE; return TRUE; }
  if (in->CallbackType == MemoryCallback)
  {
    if (f.next >= f.memory.size ()) return FALSE;
    out->MemoryBase = f.memory [f.next].first;
    out->MemorySize = f.memory [f.next].second;
    ++f.next;
    return TRUE;
  }
  return TRUE;
}

// A dump written by a 64-bit program holds only the 64-bit side of a 32-bit game's threads: the 32-bit stack,
// the 32-bit TEB and the 32-bit registers that WOW64 saved are left out unless the dump has all of memory.
// They are found through each thread's 64-bit TEB.
static void add_wow64_stacks (HANDLE p, const std::set <DWORD>& threads, DumpFilter& f)
{
  using Query = LONG (NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);
  static auto query = (Query)GetProcAddress (GetModuleHandleW (L"ntdll"), "NtQueryInformationThread");
  if (! query) return;

  const auto read = [&] (u64 at, void *to, SIZE_T n) { SIZE_T got = 0; return ReadProcessMemory (p, (LPCVOID)at, to, n, &got) && got == n; };

  for (DWORD tid : threads)
  {
    HANDLE t = OpenThread (THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (! t) continue;
    struct { LONG status; u64 teb; u64 client [2]; u64 affinity; LONG priority, base; } info = { };
    const bool ok = query (t, 0 /* ThreadBasicInformation */, &info, sizeof (info), nullptr) >= 0 && info.teb;
    CloseHandle (t);
    if (! ok) continue;

    // In WOW64, the 64-bit TEB's exception list field holds the 32-bit TEB
    u64 first = 0;
    const u64 teb32 = read (info.teb, &first, 8) && first ? first : info.teb + 0x2000;
    DWORD tib [3] = { };   // ExceptionList, StackBase, StackLimit
    if (! read (teb32, tib, sizeof (tib)) || tib [1] <= tib [2]) continue;

    const ULONG size = (ULONG)std::min <u64> (tib [1] - tib [2], 1ull << 20);
    f.memory.push_back ({ (u64)tib [1] - size, size });
    ++f.stacks;
    f.memory.push_back ({ teb32, 0x1000 });

    // WOW64's saved 32-bit registers: TLS slot 1 of the 64-bit TEB (WOW64_TLS_CPURESERVED)
    u64 cpu = 0;
    if (read (info.teb + 0x1480 + 8, &cpu, 8) && cpu)
    {
      f.memory.push_back   ({ cpu, 0x400 });
      f.contexts.push_back ({ tid, cpu + 4 });   // After USHORT Flags, Machine
    }
  }
}

static wstring tools_temp (void)
{
  wchar_t temp [MAX_PATH + 1] = { };
  GetTempPathW (MAX_PATH, temp);
  const wstring dir = wstring (temp) + L"sk-devtools";
  CreateDirectoryW (dir.c_str (), nullptr);
  return dir;
}

static json tool_dump (const json& a)
{
  require (MEMORY, "Writing a dump");

  const string kind = a.value ("kind", "stacks");
  if (kind != "stacks" && kind != "full") throw Error { "kind must be stacks or full" };

  // PROCESS_CREATE_PROCESS: for a snapshot (a copy-on-write clone of its memory), so that the game is paused only while that is made
  HANDLE p = OpenProcess (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE | PROCESS_CREATE_PROCESS, FALSE, g_game.pid);
  bool   handles = p != nullptr, can_clone = p != nullptr;
  if (! p) p = OpenProcess (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, g_game.pid);
  if (! p) { handles = false; p = OpenProcess (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, g_game.pid); }
  if (! p) throw Error { "The game cannot be opened for reading" };
  struct Closer { HANDLE h; ~Closer () { CloseHandle (h); } } closer { p };

  // A full dump is as big as what the game has in memory
  PROCESS_MEMORY_COUNTERS_EX m = { sizeof (m) };
  GetProcessMemoryInfo (p, (PROCESS_MEMORY_COUNTERS *)&m, sizeof (m));
  const u64 need = kind == "full" ? (u64)m.PrivateUsage + (256ull << 20) : 256ull << 20;

  const wstring dir = tools_temp ();
  ULARGE_INTEGER free_bytes = { };
  if (GetDiskFreeSpaceExW (dir.c_str (), &free_bytes, nullptr, nullptr) && free_bytes.QuadPart < need)
    throw Error { "Not enough free space in " + utf8 (dir) + ": about " + std::to_string (need >> 20) + " MB are needed" };

  DumpFilter filter;
  json       chosen = json::array ();
  if (a.contains ("threads"))
  {
    std::map <DWORD, string> all;
    for (DWORD t : threads_of (g_game.pid)) all [t] = ThreadInfo::name_of (t);
    for (auto& s : strings_of (a, "threads", 64))
    {
      const DWORD  tid    = strtoul (s.c_str (), nullptr, 0);
      const size_t before = filter.threads.size ();
      for (auto& t : all) if (tid ? t.first == tid : lower (t.second).find (lower (s)) != string::npos) filter.threads.insert (t.first);
      if (filter.threads.size () == before) throw Error { "The game has no thread " + s };
    }
    for (DWORD t : filter.threads) chosen.push_back (t);
  }

  MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithFullMemoryInfo |
                                       MiniDumpWithProcessThreadData | MiniDumpWithIndirectlyReferencedMemory | MiniDumpIgnoreInaccessibleMemory);
  if (handles)        type = (MINIDUMP_TYPE)(type | MiniDumpWithHandleData);
  if (kind == "full") type = (MINIDUMP_TYPE)(type | MiniDumpWithFullMemory | MiniDumpWithTokenInformation);

  const bool wow64 = g_game.hello.value ("bits", 64) == 32;
  if (wow64 && kind != "full")
  {
    std::set <DWORD> all;
    if (filter.threads.empty ()) for (DWORD t : threads_of (g_game.pid)) all.insert (t);
    add_wow64_stacks (p, filter.threads.empty () ? all : filter.threads, filter);
  }

  SYSTEMTIME s;
  GetLocalTime (&s);
  wstring exe = wide (g_game.hello.value ("exe", "game"));
  exe = exe.substr (exe.find_last_of (L"\\/") + 1);
  wchar_t name [96];
  swprintf_s (name, L"-%04u%02u%02u-%02u%02u%02u-%s.dmp", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond, kind == "full" ? L"full" : L"stacks");
  const wstring file = dir + L"\\" + exe.substr (0, exe.rfind (L'.')) + name;

  HANDLE f = CreateFileW (file.c_str (), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) throw Error { "Could not create " + utf8 (file) };

  // Why, for whoever opens it: cdb and WinDbg show the comment when they open the dump
  const wstring comment = L"sk-devtools: " + wide (a.value ("comment", string ("dump on request")));
  MINIDUMP_USER_STREAM       stream = { CommentStreamW, (ULONG)((comment.size () + 1) * sizeof (wchar_t)), (PVOID)comment.c_str () };
  MINIDUMP_USER_STREAM_INFORMATION streams = { 1, &stream };
  MINIDUMP_CALLBACK_INFORMATION    cb      = { dump_callback, &filter };

  // A snapshot pauses the game only while Windows makes it, in one call: nothing stays paused if sk-mcp is killed. Without
  // one, dbghelp pauses every thread while it writes
  LARGE_INTEGER t0, t1, fq;
  QueryPerformanceFrequency (&fq);
  QueryPerformanceCounter (&t0);
  HPSS snap = nullptr;
  if (can_clone)
  {
    DWORD flags = PSS_CAPTURE_VA_CLONE | PSS_CAPTURE_THREADS | PSS_CAPTURE_THREAD_CONTEXT | PSS_CAPTURE_THREAD_CONTEXT_EXTENDED |
                  PSS_CREATE_BREAKAWAY | PSS_CREATE_BREAKAWAY_OPTIONAL | PSS_CREATE_USE_VM_ALLOCATIONS;
    if (handles) flags |= PSS_CAPTURE_HANDLES | PSS_CAPTURE_HANDLE_NAME_INFORMATION | PSS_CAPTURE_HANDLE_BASIC_INFORMATION |
                          PSS_CAPTURE_HANDLE_TYPE_SPECIFIC_INFORMATION | PSS_CAPTURE_HANDLE_TRACE;
    if (PssCaptureSnapshot (p, (PSS_CAPTURE_FLAGS)flags, CONTEXT_ALL, &snap) != ERROR_SUCCESS) snap = nullptr;
    QueryPerformanceCounter (&t1);
  }

  // The clone is a process with the game's name, which Windows ends after the snapshot is freed, but not at once: wait for that, so
  // that nothing finds two of the game afterwards
  auto free_snapshot = [&]
  {
    HANDLE clone = nullptr;
    PSS_VA_CLONE_INFORMATION vi = { };
    if (PssQuerySnapshot (snap, PSS_QUERY_VA_CLONE_INFORMATION, &vi, sizeof (vi)) == ERROR_SUCCESS && vi.VaCloneHandle)
      DuplicateHandle (GetCurrentProcess (), vi.VaCloneHandle, GetCurrentProcess (), &clone, SYNCHRONIZE, FALSE, 0);
    PssFreeSnapshot (GetCurrentProcess (), snap);
    snap = nullptr;
    if (clone) { WaitForSingleObject (clone, 5000); CloseHandle (clone); }
  };
  BOOL  ok;
  DWORD err;
  {
    std::lock_guard <std::recursive_mutex> only_one (g_dbghelp);
    filter.snapshot = snap != nullptr;
    ok  = MiniDumpWriteDump (snap ? (HANDLE)snap : p, g_game.pid, f, type, nullptr, &streams, &cb);
    err = GetLastError ();
    if (! ok && snap)
    {
      // Without the snapshot then
      free_snapshot ();
      filter.snapshot = false;
      filter.next     = 0;
      LARGE_INTEGER zero = { };
      SetFilePointerEx (f, zero, nullptr, FILE_BEGIN);
      SetEndOfFile (f);
      QueryPerformanceCounter (&t0);
      ok  = MiniDumpWriteDump (p, g_game.pid, f, type, nullptr, &streams, &cb);
      err = GetLastError ();
    }
  }
  const bool snapshot = snap != nullptr;
  if (snap) free_snapshot ();
  else      QueryPerformanceCounter (&t1);

  LARGE_INTEGER size = { };
  GetFileSizeEx (f, &size);
  CloseHandle (f);
  if (! ok)
  {
    DeleteFileW (file.c_str ());
    throw Error { "MiniDumpWriteDump failed: error " + hex_text (err) };
  }

  json out = { { "file", utf8 (file) }, { "kind", kind }, { "mb", (double)(long long)(size.QuadPart * 10 / (1 << 20)) / 10 },
               { "paused_ms", (long long)((t1.QuadPart - t0.QuadPart) * 1000 / fq.QuadPart) },
               { "open_with", "cdb -z \"" + utf8 (file) + "\" (or WinDbg); then ~*k for all stacks" } };
  if (! chosen.empty ())                             out ["threads"] = chosen;
  if (! handles)                                     out ["note"]    = "Without handle data: the game's handles could not be duplicated";
  if (! snapshot)                                    out ["paused"]  = "Without a snapshot of the game: it was paused while the dump was written";
  if (wow64)                                         out ["wow64"]   = kind == "full"
    ? "A 32-bit game dumped by a 64-bit program: in cdb, .effmach x86 (or !wow64exts.sw) shows its 32-bit stacks"
    : "A 32-bit game dumped by a 64-bit program: in cdb, .effmach x86 alone does not find its 32-bit registers; open it with the x86_script, "
      "which points .cxr at each thread's saved ones. Delete the script with the dump";
  if (wow64 && kind != "full")
  {
    // cdb takes a WOW64 thread's 32-bit registers from WOW64's saved copy only when the dump has all of memory.
    // Otherwise .cxr has to be pointed at that copy, thread by thread: a command file does it.
    out ["stacks_32bit"] = filter.stacks;
    if (! filter.contexts.empty ())
    {
      const wstring script = file.substr (0, file.rfind (L'.')) + L"-x86.txt";
      string text = ".effmach x86\n";
      for (auto& [tid, at] : filter.contexts)
      {
        string name = ThreadInfo::name_of (tid);
        for (auto& c : name) if (c == '\r' || c == '\n') c = ' ';
        text += ".echo ---- thread " + std::to_string (tid) + " (" + hex_text (tid) + ") " + name + "\n"
                "~~[" + hex_text (tid) + "]s\n.cxr " + hex_text (at) + "\nk 100\n";
      }
      if (FILE* sf = _wfopen (script.c_str (), L"wb")) { fwrite (text.data (), 1, text.size (), sf); fclose (sf);
        out ["open_with"] = "cdb -z \"" + utf8 (file) + "\" -cf \"" + utf8 (script) + "\": shows the 32-bit stack of each thread (add a line q to the file to quit after)";
        out ["x86_script"] = utf8 (script); }
    }
  }
  out ["warning"] = "The dump holds the game's memory, which can include personal data such as names, paths and account tokens. Keep it to yourself; "
                    "delete it when done";
  return out;
}

// ---- Files the game opens and reads ----------------------------------------------------

static json tool_files (const json& a)
{
  const string action = a.value ("action", "start");
  if (action != "start" && action != "read" && action != "stop") throw Error { "action must be start, read or stop" };
  require (action == "start" ? FULL : OBSERVE, "Tracing files, which hooks three functions of ntdll for a while,");

  json q = { { "op", "files" }, { "action", action } };
  if (a.contains ("seconds")) q ["seconds"] = std::clamp (a ["seconds"].get <double> (), .1, 120.);
  if (a.contains ("slow_ms")) q ["slow_ms"] = std::clamp (a ["slow_ms"].get <double> (), 1., 10000.);
  q ["limit"] = std::clamp (a.value ("limit", 30), 1, 500);
  q ["all"]   = a.value ("all", false);

  json r;
  try { r = ask_bridge (q, 30000); }
  catch (const Error& e)
  {
    if (e.text.find ("Unknown operation") == 0) throw Error { "The game's bridge is older than this tool: restart the game to load the new one" };
    throw;
  }

  // Who called, by name: the first frame outside Windows' own modules and Special K, and the whole stack
  Reader reader_of_game; // Before the walker, which keeps a reference to it
  std::unique_ptr <Walker> walker;
  if (g_game.level >= MEMORY)
  {
    reader_of_game = reader ();
    walker = std::make_unique <Walker> (reader_of_game);
  }
  std::map <DWORD, string> threads;
  auto name_call = [&](json& e)
  {
    const DWORD tid = e.value ("thread", 0u);
    if (! threads.count (tid)) threads [tid] = ThreadInfo::name_of (tid);
    if (! threads [tid].empty ()) e ["thread_name"] = threads [tid];
    if (! e.contains ("stack")) return;
    json named = json::array ();
    string caller;
    for (auto& x : e ["stack"])
    {
      const u64 at = x.get <u64> ();
      const string n = walker ? walker->name (at, false) : hex_text (at);
      if (caller.empty () && walker && ! walker->in_system (at)) caller = n;
      named.push_back (n);
    }
    if (! caller.empty ()) e ["caller"] = caller;
    e ["stack"] = named;
  };
  if (r.contains ("slowest"))     for (auto& e : r ["slowest"]) name_call (e);
  if (r.contains ("slow_frames")) for (auto& s : r ["slow_frames"]) for (auto& e : s ["calls"]) name_call (e);

  if (action == "start")
    r ["note"] = "Recording in the game. Have the user do what stutters or loads slowly, then read or stop. Stop disables the hooks; so "
                 "does sk_detach";
  else
    r ["about"] = "files: what was opened and read, the most time reading first. slow_frames: frames over slow_ms (default twice the "
                  "median) with what was opened and read in them. Memory-mapped files are not seen. ms is how long the call took in the "
                  "game's thread; a read that returned at once (asynchronous) took its time elsewhere";
  return r;
}

// ---- Config --------------------------------------------------------------------------

struct IniFile
{
  string                                     role;
  wstring                                    path;
  bool                                       exists = false;
  FILETIME                                   written = { };
  std::map <string, std::map <string, string>> sections;
  std::vector <std::pair <string, string>>   order; // Section and key, as in the file
};

// Reads an INI as Special K does: UTF-16 with or without a BOM, or UTF-8
static IniFile read_ini (const string& role, const wstring& path)
{
  IniFile ini { role, path };
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (! GetFileAttributesExW (path.c_str (), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return ini;
  ini.exists  = true;
  ini.written = d.ftLastWriteTime;

  FILE* f = _wfsopen (path.c_str (), L"rb", _SH_DENYNO);
  if (! f) return ini;
  string b;
  char   buf [65536];
  for (size_t n; (n = fread (buf, 1, sizeof (buf), f)) && b.size () < (16 << 20);) b.append (buf, n);
  fclose (f);

  wstring text;
  if (b.size () >= 2 && (BYTE)b [0] == 0xFF && (BYTE)b [1] == 0xFE)      text.assign ((const wchar_t *)(b.data () + 2), (b.size () - 2) / 2);
  else if (b.size () >= 2 && (BYTE)b [0] == 0xFE && (BYTE)b [1] == 0xFF)
  {
    text.assign ((const wchar_t *)(b.data () + 2), (b.size () - 2) / 2);
    for (auto& c : text) c = _byteswap_ushort (c);
  }
  else if (b.size () >= 2 && b [1] == 0 && b [0] != 0)                    text.assign ((const wchar_t *)b.data (), b.size () / 2);
  else text = wide (b.size () >= 3 && (BYTE)b [0] == 0xEF && (BYTE)b [1] == 0xBB && (BYTE)b [2] == 0xBF ? b.substr (3) : b);

  string section;
  size_t at = 0;
  while (at <= text.size ())
  {
    size_t end = text.find (L'\n', at);
    if (end == wstring::npos) end = text.size ();
    wstring line = text.substr (at, end - at);
    at = end + 1;
    while (! line.empty () && (line.back () == L'\r' || line.back () == L' ' || line.back () == L'\t')) line.pop_back ();
    if (line.empty () || line [0] == L';' || line [0] == L'#') continue;

    if (line [0] == L'[' && line.back () == L']') { section = utf8 (line.substr (1, line.size () - 2)); ini.sections [section]; continue; }
    const size_t eq = line.find (L'=');
    if (eq == wstring::npos || section.empty ()) continue;
    const string key = utf8 (line.substr (0, eq));
    if (! ini.sections [section].count (key)) ini.order.push_back ({ section, key });
    ini.sections [section] [key] = utf8 (line.substr (eq + 1));
  }
  return ini;
}

// Where Special K keeps its global files, worked out the way it does. The game's environment may differ from this one
static wstring sk_install_path (const wstring& dll, string* how)
{
  const wstring file = lower (dll.substr (dll.find_last_of (L"\\/") + 1));
  if (file == L"specialk64.dll" || file == L"specialk32.dll") { *how = "the folder of Special K's DLL"; return folder_of (dll); }

  wchar_t p [MAX_PATH + 1] = { };
  if (GetEnvironmentVariableW (L"SPECIALK_PATH", p, MAX_PATH)) { *how = "SPECIALK_PATH (as this program sees it)"; return p; }

  DWORD size = sizeof (p) - sizeof (wchar_t);
  if (RegGetValueW (HKEY_CURRENT_USER, LR"(Software\Kaldaien\Special K)", L"Path", RRF_RT_REG_SZ, nullptr, p, &size) == ERROR_SUCCESS && *p)
  { *how = "the registry (HKCU\\Software\\Kaldaien\\Special K, Path)"; return p; }

  PWSTR docs = nullptr;
  wstring r;
  if (SUCCEEDED (SHGetKnownFolderPath (FOLDERID_Documents, 0, nullptr, &docs))) r = wstring (docs) + L"\\My Mods\\SpecialK";
  CoTaskMemFree (docs);
  *how = "Documents\\My Mods\\SpecialK";
  return r;
}

static long long ms_between (const FILETIME& from, const FILETIME& to)
{
  auto v = [](const FILETIME& f) { return (long long)(((u64)f.dwHighDateTime << 32) | f.dwLowDateTime); };
  return (v (to) - v (from)) / 10000;
}

static json tool_config (const json& a)
{
  require (OBSERVE, "Reading Special K's INI files");

  const wstring dll    = wide (g_game.hello.value ("sk_dll", ""));
  wstring       folder = wide (g_game.hello.value ("config", ""));
  if (! folder.empty () && folder.back () != L'\\' && folder.back () != L'/') folder += L'\\';
  if (folder.empty () || dll.empty ()) throw Error { "The bridge did not say where Special K's config is" };

  // The game's INI is named after the DLL: SpecialK64.dll and SpecialK32.dll use SpecialK.ini
  wstring name = dll.substr (dll.find_last_of (L"\\/") + 1);
  name = name.substr (0, name.rfind (L'.'));
  if (lower (name).rfind (L"specialk", 0) == 0) name = L"SpecialK";

  string        how;
  const wstring install = sk_install_path (dll, &how);
  const wstring global  = install + L"\\Global\\";

  // In the order Special K applies them: master_ and custom_ are read over the game's INI, and win
  std::vector <IniFile> files {
    read_ini ("game",          folder + name + L".ini"),
    read_ini ("master",        global + L"master_" + name + L".ini"),
    read_ini ("custom",        folder + L"custom_" + name + L".ini"),
    read_ini ("osd",           global + L"osd.ini"),
    read_ini ("input",         global + L"input.ini"),
    read_ini ("platform",      global + L"platform.ini"),
    read_ini ("macros",        global + L"macros.ini"),
    read_ini ("notifications", global + L"notifications.ini") };

  FILETIME started = { }, x1, x2, x3;
  const bool know_start = GetProcessTimes (g_game.process, &started, &x1, &x2, &x3) != 0;
  FILETIME now;
  GetSystemTimeAsFileTime (&now);

  json list = json::array ();
  for (auto& f : files)
  {
    json j = { { "role", f.role }, { "path", utf8 (f.path) }, { "exists", f.exists } };
    if (f.exists)
    {
      size_t keys = 0;
      for (auto& s : f.sections) keys += s.second.size ();
      j ["keys"] = keys;
      j ["written_minutes_ago"] = (double)(ms_between (f.written, now) / 6000) / 10;
      if (know_start) j ["written_since_game_started"] = ms_between (started, f.written) > 0;
    }
    list.push_back (j);
  }

  // Values of a key in every file, and which one is in effect
  auto layered = [&](const string& section, const string& key)
  {
    json j = { { "section", section }, { "key", key } };
    string effect, from;
    for (auto& f : files)
    {
      auto s = f.sections.find (section);
      if (s == f.sections.end ()) continue;
      auto k = s->second.find (key);
      if (k == s->second.end ()) continue;
      j [f.role] = k->second;
      const bool layer = f.role == "game" || f.role == "master" || f.role == "custom";
      if (layer || from.empty ()) { effect = k->second; from = f.role; }
    }
    j ["in_effect"] = effect;
    j ["from"]      = from;
    return j;
  };

  json out = { { "files", list }, { "global_folder", utf8 (install) + " (from " + how + ")" } };
  const size_t limit = (size_t)std::clamp (a.value ("limit", 100), 1, 1000);

  if (a.contains ("compare"))
  {
    const wstring other = wide (a ["compare"].get <string> ());
    if (lower (other).size () < 4 || lower (other).substr (other.size () - 4) != L".ini") throw Error { "compare must be the path of an .ini file" };
    const IniFile o = read_ini ("other", other);
    if (! o.exists) throw Error { "There is no file " + utf8 (other) };

    // The game's INI with master_ and custom_ over it, against the other file
    std::map <string, std::map <string, string>> mine;
    for (size_t i = 0; i < 3; ++i) for (auto& s : files [i].sections) for (auto& k : s.second) mine [s.first] [k.first] = k.second;

    // Each list has its own limit: a short file would otherwise only show what it lacks
    json differ = json::array (), only_game = json::array (), only_other = json::array ();
    size_t not_shown = 0;
    auto add = [&](json& list, json v) { if (list.size () < limit) list.push_back (v); else ++not_shown; };
    for (auto& s : mine)
      for (auto& k : s.second)
      {
        auto os = o.sections.find (s.first);
        const bool there = os != o.sections.end () && os->second.count (k.first);
        if (there && os->second.at (k.first) == k.second) continue;
        if (there) add (differ, { { "section", s.first }, { "key", k.first }, { "game", k.second }, { "other", os->second.at (k.first) } });
        else       add (only_game, s.first + "/" + k.first + "=" + k.second);
      }
    for (auto& s : o.sections)
      for (auto& k : s.second)
        if (! mine.count (s.first) || ! mine [s.first].count (k.first)) add (only_other, s.first + "/" + k.first + "=" + k.second);

    out ["compare"] = { { "with", utf8 (other) }, { "different", differ }, { "only_in_other", only_other }, { "only_in_game", only_game } };
    if (not_shown) out ["compare"] ["not_shown"] = not_shown;
  }
  else if (a.contains ("filter"))
  {
    // Section/key, or part of either
    const string f = lower (a ["filter"].get <string> ());
    std::set <std::pair <string, string>> seen;
    json   found = json::array ();
    size_t total = 0;
    for (auto& file : files)
      for (auto& sk : file.order)
        if (lower (sk.first + "/" + sk.second).find (f) != string::npos && seen.insert (sk).second)
          if (++total <= limit) found.push_back (layered (sk.first, sk.second));
    out ["values"] = found;
    if (total > limit) out ["more"] = total - limit;
    if (found.empty ()) out ["note"] = "No key has that in its section or name";
  }
  else
  {
    // What master_ and custom_ change of the game's INI
    json over = json::array ();
    for (size_t i = 1; i <= 2; ++i)
      for (auto& sk : files [i].order)
      {
        json j = layered (sk.first, sk.second);
        if (j.value ("from", "") == files [i].role && over.size () < limit) over.push_back (j);
      }
    out ["overridden"] = over;
  }

  out ["note"] = string (out.contains ("note") ? out ["note"].get <string> () + ". " : "") +
                 "These are the files on disk. Special K reads them at start and writes them when settings change and at exit, so "
                 "live values can differ: see sk_get";
  return out;
}
