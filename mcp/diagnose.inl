// Tools that show what the game is doing: stacks of its threads, and input. Part of server.cpp.
//
// Nothing here runs in the game, and it also works while the game is hung.

// ---- Stacks: unwinding ----------------------------------------------------------------

struct RuntimeFunction { DWORD begin, end, unwind; };

struct StackModule
{
  Mod                           mod;
  bool                          loaded = false;
  std::vector <RuntimeFunction> functions; // 64-bit only, sorted
  std::map <DWORD, string>      exports;   // rva -> name
  int                           pdb = -1;  // With symbols from a server: whether it has a PDB, once looked at
};

// Where symbols come from with symbols: server. Only the dbghelp.dll of the Windows SDK's debuggers can download them
static string symbol_path (bool* can_download)
{
  *can_download = ! g_debuggers.empty () && GetModuleHandleW (L"symsrv.dll") != nullptr;

  wchar_t env [2048] = { };
  if (GetEnvironmentVariableW (L"_NT_SYMBOL_PATH", env, 2047)) return utf8 (env);

  wchar_t local [MAX_PATH] = { };
  GetEnvironmentVariableW (L"LOCALAPPDATA", local, MAX_PATH - 1);
  return "srv*" + utf8 (local) + "\\sk-devtools\\symbols*https://msdl.microsoft.com/download/symbols";
}

// Unity publishes the PDBs of its released players (UnityPlayer.dll), with lines. Asked only for that module's PDB, so that
// Unity's server does not learn which other modules the game has. Empty when the symbol path already has it
static string unity_symbol_path (const string& path)
{
  if (lower (path).find ("symbolserver.unity3d.com") != string::npos) return { };
  wchar_t local [MAX_PATH] = { };
  GetEnvironmentVariableW (L"LOCALAPPDATA", local, MAX_PATH - 1);
  return "srv*" + utf8 (local) + "\\sk-devtools\\symbols*http://symbolserver.unity3d.com/";
}

// What is needed to walk and to name stacks. Symbols are only used of Special K, from the PDB next to it: nothing is
// looked for elsewhere, and nothing is downloaded. Unless server: then of every module, from the symbol path, which
// can download them.
class Walker
{
public:
  Walker (const Reader& r, bool server = false) : m_r (r), m_server (server)
  {
    g_dbghelp.lock ();   // Until the walker goes
    for (auto& m : r.mods) m_mods.push_back ({ m });

    m_options = SymGetOptions ();
    SymSetOptions (server ? SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS | SYMOPT_DEFERRED_LOADS |
                            SYMOPT_IGNORE_NT_SYMPATH
                          : SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_EXACT_SYMBOLS | SYMOPT_FAIL_CRITICAL_ERRORS |
                            SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_NO_PROMPTS | SYMOPT_DISABLE_SYMSRV_AUTODETECT);

    if (server)
    {
      wstring sk_folder;
      for (auto& m : r.mods) if (is_special_k (m.path)) sk_folder = folder_of (m.path) + L";";
      m_path = symbol_path (&m_download);
      m_full = sk_folder + wide (m_path);
      if (! SymInitializeW (session (), m_full.c_str (), FALSE)) return;
      m_initialized = true;

      // Deferred: a PDB is only looked for once a frame is in its module
      for (auto& m : r.mods)
      {
        SymLoadModuleExW (session (), nullptr, m.path.c_str (), nullptr, m.base, (DWORD)m.size, nullptr, 0);
        if (is_special_k (m.path)) m_sk = m.base;
      }
      if (m_sk) // Loads its PDB now, to tell whether it has one
      {
        for (auto& m : m_mods) if (m.mod.base == m_sk) m_symbols = has_pdb (m, m_sk + 0x1000);
      }
      return;
    }

    // Any number that nothing else in this process uses: the process itself is read by m_r
    for (auto& m : r.mods)
    {
      if (! is_special_k (m.path)) continue;
      if (! SymInitializeW (session (), folder_of (m.path).c_str (), FALSE)) break;
      m_initialized = true;

      IMAGEHLP_MODULEW64 info = { sizeof (info) };
      m_symbols = SymLoadModuleExW (session (), nullptr, m.path.c_str (), nullptr, m.base, (DWORD)m.size, nullptr, 0) &&
                  SymGetModuleInfoW64 (session (), m.base, &info) && info.SymType == SymPdb && ! info.PdbUnmatched;
      m_sk = m.base;
      break;
    }
  }

  ~Walker ()
  {
    if (m_initialized) SymCleanup (session ());
    SymSetOptions (m_options);
    g_dbghelp.unlock ();
  }

  Walker (const Walker&) = delete;

  bool symbols (void) const { return m_symbols; }

  // Code outside every module, made while the game runs (JIT): the bridge says how to unwind it (64-bit), and if the
  // game runs Mono, which method it is. Asked once for each function. Needs level memory
  void use_game_code (void) { m_code = true; }

  // Asks for the names of these addresses at once, rather than one at a time while naming
  void prepare (const std::vector <u64>& pcs)
  {
    if (! m_code) return;
    std::vector <u64> ask;
    for (size_t i = 0; i < pcs.size (); ++i)
    {
      const u64 at = i == 0 ? pcs [i] : pcs [i] - 1;
      if (! jit_at (at) && ! m_not_jit.count (at) && ! module_of (at)) ask.push_back (at);
    }
    if (! ask.empty ()) ask_code (ask);
  }

  // What came of it, if any code was outside modules
  json code_report (void) const
  {
    if (! m_asked) return nullptr;
    json j = { { "mono", m_mono }, { "functions", m_jit.size () } };
    if (! m_code_note.empty ()) j ["note"] = m_code_note;
    return j;
  }

  // With server: what came of it
  json symbol_report (void) const
  {
    json named = json::array (), none = json::array ();
    for (auto& m : m_mods)
      if (m.pdb == 1) named.push_back (m.mod.name);
      else if (m.pdb == 0) none.push_back (m.mod.name);
    json j = { { "path", m_path }, { "with_pdb", named } };
    if (! m_unity.empty ()) j ["unity_path"] = m_unity + " (asked only for UnityPlayer.dll)";
    if (! none.empty ())  j ["without_pdb"] = none;
    if (! m_download)     j ["warning"] = "No symsrv.dll (it comes with the Windows SDK's debuggers): only PDBs already in the cache or "
                                          "folders of the path are used, and nothing is downloaded";
    return j;
  }

  // Addresses of the frames, the current one first. The thread is only paused while its registers and stack are copied.
  std::vector <u64> walk (DWORD tid, int depth)
  {
    HANDLE thread = OpenThread (THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (! thread) return { };

    alignas (16) CONTEXT c = { };
    WOW64_CONTEXT        w = { };
    bool                 ok;

    if (SuspendThread (thread) == (DWORD)-1) { CloseHandle (thread); return { }; }
    LARGE_INTEGER at;
    QueryPerformanceCounter (&at);
    m_paused_at = (u64)at.QuadPart;

    // For memory.ps1 only: keeps the thread paused, so that sk-mcp can be killed meanwhile
    static const DWORD hold = [] { wchar_t v [16] = { }; return GetEnvironmentVariableW (L"SK_DEVTOOLS_TEST_HOLD_MS", v, 15) ? (DWORD)_wtoi (v) : 0; } ();
    if (hold) Sleep (hold);

    if (m_r.x64) { c.ContextFlags = CONTEXT_FULL;       ok = GetThreadContext      (thread, &c); }
    else         { w.ContextFlags = WOW64_CONTEXT_FULL; ok = Wow64GetThreadContext (thread, &w); }

    m_low  = m_r.x64 ? c.Rsp : w.Esp;
    m_high = m_low;
    MEMORY_BASIC_INFORMATION b;
    if (ok && VirtualQueryEx (m_r.process, (LPCVOID)(uintptr_t)m_low, &b, sizeof (b)) && b.State == MEM_COMMIT)
    {
      const u64 top = (u64)(uintptr_t)b.BaseAddress + b.RegionSize;
      m_stack.resize ((size_t)std::min <u64> (top - m_low, 128 << 10));
      if (m_r.read (m_low, m_stack.data (), m_stack.size ())) m_high = m_low + m_stack.size ();
    }

    ResumeThread (thread);

    std::vector <u64> frames;
    if (ok)
    {
      STACKFRAME64 f = { };
      f.AddrPC.Offset    = m_r.x64 ? c.Rip : w.Eip;
      f.AddrStack.Offset = m_low;
      f.AddrFrame.Offset = m_r.x64 ? c.Rbp : w.Ebp;
      f.AddrPC.Mode      = f.AddrStack.Mode = f.AddrFrame.Mode = AddrModeFlat;

      s_this = this;
      for (int i = 0; i < depth; ++i)
      {
        if (! StackWalk64 (m_r.x64 ? IMAGE_FILE_MACHINE_AMD64 : IMAGE_FILE_MACHINE_I386, session (), thread, &f,
                           m_r.x64 ? (void *)&c : (void *)&w, read_memory, function_table, module_base, nullptr) || ! f.AddrPC.Offset)
          break;
        frames.push_back (f.AddrPC.Offset);
        if (frames.size () > 1 && f.AddrPC.Offset == f.AddrReturn.Offset) break;
      }
      s_this = nullptr;
    }
    CloseHandle (thread);
    return frames;
  }

  // When the last walk paused its thread, in QPC units
  u64 paused_at (void) const { return m_paused_at; }

  // Whether the address is in a module of Windows (system32...) or Special K, which hooks many of Windows' functions
  bool in_system (u64 address)
  {
    StackModule* m = module_of (address);
    return m && (in_windows (m->mod.path) || is_special_k (m->mod.path));
  }

  // Frames other than the first are return addresses: the call is before them
  const string& name (u64 address, bool first)
  {
    const u64 at = first ? address : address - 1;
    auto      it = m_names.find (at);
    if (it == m_names.end ()) it = m_names.emplace (at, make_name (address, at)).first;
    return it->second;
  }

private:
  HANDLE session (void) const { return (HANDLE)this; }

  // With server: looks up an address in the module once, which loads a deferred module's PDB (and may download it)
  bool has_pdb (StackModule& m, u64 at)
  {
    if (m.pdb < 0)
    {
      alignas (SYMBOL_INFOW) BYTE b [sizeof (SYMBOL_INFOW) + 64 * sizeof (wchar_t)] = { };
      auto s = (SYMBOL_INFOW *)b;
      s->SizeOfStruct = sizeof (SYMBOL_INFOW);
      s->MaxNameLen   = 64;
      DWORD64 disp = 0;
      const bool unity = lower (m.mod.name) == "unityplayer.dll" && ! (m_unity = unity_symbol_path (m_path)).empty ();
      if (unity) SymSetSearchPathW (session (), (m_full + L";" + wide (m_unity)).c_str ());
      SymFromAddrW (session (), at, &disp, s);
      if (unity) SymSetSearchPathW (session (), m_full.c_str ());
      IMAGEHLP_MODULEW64 info = { sizeof (info) };
      m.pdb = SymGetModuleInfoW64 (session (), m.mod.base, &info) && info.SymType == SymPdb && ! info.PdbUnmatched ? 1 : 0;
    }
    return m.pdb == 1;
  }

  struct JitFunction
  {
    u64             start = 0, end = 0, base = 0;
    RuntimeFunction rf    = { };   // Relative to base, when Windows has unwind data for it
    bool            unwind = false;
    string          name;          // The Mono method, if any
  };

  const JitFunction* jit_at (u64 at) const
  {
    auto it = m_jit.upper_bound (at);
    if (it == m_jit.begin ()) return nullptr;
    --it;
    return at < it->second.end ? &it->second : nullptr;
  }

  const JitFunction* jit (u64 at)
  {
    if (! m_code) return nullptr;
    if (auto f = jit_at (at)) return f;
    if (m_not_jit.count (at)) return nullptr;
    ask_code ({ at });
    return jit_at (at);
  }

  void ask_code (const std::vector <u64>& list)
  {
    m_asked = true;
    try
    {
      // quiet: left out of the bridge's log, as a walk can ask many times
      const json r = ask_bridge ({ { "op", "code" }, { "addresses", list }, { "names", true }, { "quiet", true } }, 5000);
      if (r.value ("busy", false))
      {
        m_code      = false;
        m_code_note = "Mono did not answer in time (one of the game's threads may hold its locks): code it compiled is not named";
        return;
      }
      if (r.value ("mono", false)) m_mono = true;
      for (auto& c : r.at ("code"))
      {
        const u64   at = c.at ("at").get <u64> ();
        JitFunction f;
        if (c.contains ("unwind"))
        {
          auto& u  = c ["unwind"];
          f.base   = u.at ("base").get <u64> ();
          f.rf     = { u.at ("begin").get <DWORD> (), u.at ("end").get <DWORD> (), u.at ("data").get <DWORD> () };
          f.unwind = true;
          f.start  = f.base + f.rf.begin;
          f.end    = f.base + f.rf.end;
        }
        if (c.contains ("start"))
        {
          f.start = c ["start"].get <u64> ();
          f.end   = f.start + c.value ("size", 0);
          f.name  = c.value ("name", "");
        }
        if (! f.start || at < f.start || at >= f.end) { m_not_jit.insert (at); continue; }
        m_jit [f.start] = f;
      }
    }
    catch (const Error& e)
    {
      m_code      = false;
      m_code_note = e.text.find ("Unknown operation") != string::npos
                  ? "The game's bridge is from an older sk-devtools: restart the game for names of code made while it runs (Mono)"
                  : "Code made while the game runs is not named: " + e.text;
    }
  }

  StackModule* module_of (u64 address)
  {
    for (auto& m : m_mods)
      if (address >= m.mod.base && address < m.mod.base + m.mod.size) { load (m); return &m; }
    return nullptr;
  }

  void load (StackModule& m)
  {
    if (m.loaded) return;
    m.loaded = true;

    std::vector <BYTE> h (4096);
    if (! m_r.read (m.mod.base, h.data (), h.size ())) return;
    DWORD pe;
    memcpy (&pe, h.data () + 0x3C, 4);
    if (pe > h.size () - 400) return;

    // Directories: 0 exports, 3 functions. A 32-bit module in a 64-bit process, and the other way around, has neither here
    WORD magic;
    memcpy (&magic, h.data () + pe + 24, 2);
    const DWORD dirs = pe + 24 + (magic == 0x20b ? 112 : 96);
    DWORD exp [2], fun [2];
    memcpy (exp, h.data () + dirs,          8);
    memcpy (fun, h.data () + dirs + 3 * 8,  8);

    if (magic == 0x20b && fun [0] && fun [1] < (64 << 20) && fun [0] + (u64)fun [1] <= m.mod.size)
    {
      m.functions.resize (fun [1] / sizeof (RuntimeFunction));
      if (! m_r.read (m.mod.base + fun [0], m.functions.data (), m.functions.size () * sizeof (RuntimeFunction))) m.functions.clear ();
    }

    if (exp [0] && exp [1] >= 40 && exp [1] < (16 << 20) && exp [0] + (u64)exp [1] <= m.mod.size)
    {
      std::vector <BYTE> e (exp [1]);
      if (m_r.read (m.mod.base + exp [0], e.data (), e.size ()))
      {
        auto d = [&](u64 rva) -> DWORD { DWORD v = 0; if (rva >= exp [0] && rva + 4 <= exp [0] + e.size ()) memcpy (&v, e.data () + (rva - exp [0]), 4); return v; };
        const DWORD count = d (exp [0] + 24), functions = d (exp [0] + 28), names = d (exp [0] + 32), ordinals = d (exp [0] + 36);

        for (DWORD i = 0; i < count && i < 100000; ++i)
        {
          const DWORD name = d (names + 4ull * i);
          const u64   o    = ordinals + 2ull * i;
          if (name < exp [0] || name >= exp [0] + e.size () || o < exp [0] || o + 2 > exp [0] + e.size ()) continue;
          WORD ordinal;
          memcpy (&ordinal, e.data () + (o - exp [0]), 2);
          const DWORD rva = d (functions + 4ull * ordinal);
          if (! rva || (rva >= exp [0] && rva < exp [0] + e.size ())) continue; // Forwarded
          const char* s = (const char *)e.data () + (name - exp [0]);
          m.exports.emplace (rva, string (s, strnlen (s, e.size () - (name - exp [0]))));
        }
      }
    }
  }

  const RuntimeFunction* function_at (StackModule& m, DWORD rva) const
  {
    auto it = std::upper_bound (m.functions.begin (), m.functions.end (), rva, [](DWORD v, const RuntimeFunction& f) { return v < f.begin; });
    if (it == m.functions.begin ()) return nullptr;
    --it;
    return rva < it->end ? &*it : nullptr;
  }

  string make_name (u64 address, u64 at)
  {
    StackModule* m = module_of (at);
    if (! m)
    {
      if (const JitFunction* j = jit (at))
        return j->name.empty () ? hex_text (address) + " (in " + hex_text (j->start) + ")"   // Made while running, with unwind data
                                : "mono!" + j->name + "+" + hex_text (address - j->start);
      return hex_text (address) + " (no module)";
    }

    const string place = m_r.text (address);

    if (m_server) has_pdb (*m, at);

    if (m_server ? m->pdb == 1 : m_symbols && m->mod.base == m_sk)
    {
      alignas (SYMBOL_INFOW) BYTE buf [sizeof (SYMBOL_INFOW) + 512 * sizeof (wchar_t)] = { };
      auto s = (SYMBOL_INFOW *)buf;
      s->SizeOfStruct = sizeof (SYMBOL_INFOW);
      s->MaxNameLen   = 512;
      DWORD64 disp    = 0;
      if (SymFromAddrW (session (), at, &disp, s))
      {
        string n = m->mod.name + "!" + utf8 (s->Name) + "+" + hex_text (address - s->Address);
        IMAGEHLP_LINEW64 l = { sizeof (l) };
        DWORD            d = 0;
        if (SymGetLineFromAddrW64 (session (), at, &d, &l) && l.LineNumber < 0xf00000)
          n += " (" + utf8 (file_of (l.FileName)) + ":" + std::to_string (l.LineNumber) + ")";
        return n;
      }
    }

    const DWORD rva = (DWORD)(at - m->mod.base);
    auto        e   = m->exports.upper_bound (rva);
    if (e != m->exports.begin ())
    {
      --e;
      // Only if it is that function, and not merely the last one that has a name. Small functions have no unwind data
      const RuntimeFunction* f = function_at (*m, rva);
      if (rva == e->first || (f ? f->begin == e->first : ! m_r.x64 && rva - e->first < 0x80))
        return m->mod.name + "!" + e->second + "+" + hex_text (address - m->mod.base - e->first);
    }

    // Without a name, at least which function: sk_code can disassemble it
    if (const RuntimeFunction* f = function_at (*m, rva))
      if (f->begin != rva) return place + " (in " + m_r.text (m->mod.base + f->begin) + ")";
    return place;
  }

  // Called by StackWalk64. The stack is the copy, taken while the thread was paused
  static BOOL CALLBACK read_memory (HANDLE, DWORD64 at, PVOID to, DWORD bytes, LPDWORD done)
  {
    Walker& w = *s_this;
    *done = 0;
    if (at >= w.m_low && at < w.m_high)
    {
      if (bytes > w.m_high - at) return FALSE;
      memcpy (to, w.m_stack.data () + (size_t)(at - w.m_low), bytes);
    }
    else if (! w.m_r.read (at, to, bytes)) return FALSE;
    *done = bytes;
    return TRUE;
  }

  static PVOID CALLBACK function_table (HANDLE, DWORD64 at)
  {
    Walker& w = *s_this;
    if (! w.m_r.x64) return w.m_symbols || w.m_server ? SymFunctionTableAccess64 (w.session (), at) : nullptr;

    StackModule* m = w.module_of (at);
    if (m) return (PVOID)w.function_at (*m, (DWORD)(at - m->mod.base));
    const JitFunction* j = w.jit (at);
    return j && j->unwind && at >= j->base + j->rf.begin && at < j->base + j->rf.end ? (PVOID)&j->rf : nullptr;
  }

  static DWORD64 CALLBACK module_base (HANDLE, DWORD64 at)
  {
    StackModule* m = s_this->module_of (at);
    if (m) return m->mod.base;
    const JitFunction* j = s_this->m_r.x64 ? s_this->jit (at) : nullptr;
    return j && j->unwind ? j->base : 0;
  }

  static inline Walker* s_this = nullptr;

  const Reader&              m_r;
  std::vector <StackModule>  m_mods;
  std::map <u64, string>     m_names;
  std::vector <BYTE>         m_stack;
  u64                        m_low = 0, m_high = 0, m_sk = 0, m_paused_at = 0;
  DWORD                      m_options     = 0;
  bool                       m_initialized = false, m_symbols = false, m_server = false, m_download = false;
  std::map <u64, JitFunction> m_jit;     // By start
  std::set <u64>             m_not_jit;  // Addresses outside modules that are not known code either
  bool                       m_code = false, m_mono = false, m_asked = false;
  string                     m_code_note;
  wstring                    m_full;   // With server: the symbol path given to dbghelp
  string                     m_unity;  // With server: Unity's symbol server, once UnityPlayer.dll was looked up
  string                     m_path;
};

// ---- Stacks: the tool ---------------------------------------------------------------

static std::vector <DWORD> threads_of (DWORD pid)
{
  std::vector <DWORD> list;
  HANDLE        snap = CreateToolhelp32Snapshot (TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 e    = { sizeof (e) };
  if (snap == INVALID_HANDLE_VALUE) return list;
  if (Thread32First (snap, &e)) do if (e.th32OwnerProcessID == pid) list.push_back (e.th32ThreadID); while (Thread32Next (snap, &e));
  CloseHandle (snap);
  return list;
}

struct ThreadInfo
{
  DWORD  tid;
  string name;
  bool   window = false;
  double cpu = 0, used = 0; // Milliseconds in all, and while sampled

  static double time (DWORD tid)
  {
    FILETIME a, b, k, u;
    HANDLE   h  = OpenThread (THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    double   ms = 0;
    if (h && GetThreadTimes (h, &a, &b, &k, &u))
      ms = (double)((((u64)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((u64)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000;
    if (h) CloseHandle (h);
    return ms;
  }

  static string name_of (DWORD tid)
  {
    string s;
    PWSTR  w = nullptr;
    HANDLE h = OpenThread (THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (h && SUCCEEDED (GetThreadDescription (h, &w)) && w) { s = utf8 (w); LocalFree (w); }
    if (h) CloseHandle (h);
    return s.substr (0, 100);
  }
};

// Which thread waits for which other one. Windows knows this of mutexes, critical sections and sent messages, but not of
// events or slim locks.
static json wait_chain (HWCT session, DWORD tid, const std::map <DWORD, string>& names)
{
  WAITCHAIN_NODE_INFO n [WCT_MAX_NODE_COUNT] = { };
  DWORD count = WCT_MAX_NODE_COUNT;
  BOOL  cycle = FALSE;
  if (! GetThreadWaitChain (session, 0, WCTP_GETINFO_ALL_FLAGS, tid, &count, n, &cycle) || count < 2) return nullptr;

  static const char* types [] = { "?", "critical section", "sent message", "mutex", "ALPC", "COM", "thread wait", "process wait", "thread",
                                  "COM activation", "unknown", "socket", "SMB" };
  json chain = json::array ();
  bool other = false;
  for (DWORD i = 1; i < std::min <DWORD> (count, WCT_MAX_NODE_COUNT); ++i)
  {
    if (n [i].ObjectType == WctThreadType)
    {
      const DWORD t = n [i].ThreadObject.ThreadId;
      json j = { { "thread", t } };
      auto it = names.find (t);
      if (it == names.end ()) j ["process"] = n [i].ThreadObject.ProcessId;
      else if (! it->second.empty ()) j ["name"] = it->second;
      chain.push_back (j);
      other = true;
    }
    else chain.push_back (types [(unsigned)n [i].ObjectType < _countof (types) ? n [i].ObjectType : 0]);
  }
  if (! other) return nullptr;
  return { { "waits_for", chain }, { "deadlock", cycle != FALSE } };
}

// While sk-mcp pauses threads of the game: if sk-mcp is killed meanwhile, the bridge resumes them (bridge/guard.inl)
struct PauseGuard
{
  bool   on     = false;
  DWORD  thread = 0;      // The bridge's guard thread, which must never be paused
  string why;             // Why there is none

  PauseGuard ()
  {
    string d = R"({"op":"guard","on":true,"quiet":true})";
    const Exchange e = exchange (&d, 2000);
    const json     g = e == EXCHANGED ? json::parse (d, nullptr, false) : json ();
    if (g.is_object () && g.value ("ok", false)) { on = true; thread = g.value ("guard_thread", 0u); return; }
    why = e == NOT_CONNECTED                                         ? "the bridge is not connected" :
          e != EXCHANGED                                             ? "the bridge did not answer" :
          g.is_object () && g.value ("error", "").find ("Unknown operation") == 0 ? "the game's bridge is from an older sk-devtools (restart the game)" :
          g.is_object ()                                             ? g.value ("error", "unknown") : "unknown";
  }
  ~PauseGuard ()
  {
    if (! on) return;
    string d = R"({"op":"guard","on":false,"quiet":true})";
    exchange (&d, 2000);
  }
};

// The function of a frame's name, without where in it
static string function_of (const string& n)
{
  const size_t in   = n.find (" (in ");
  const size_t plus = n.rfind ('+', n.find (" ("));
  return in != string::npos                                   ? n.substr (in + 5, n.size () - in - 6) :
         n.find ('!') != string::npos && plus != string::npos ? n.substr (0, plus) : n;
}

static json tool_stacks (const json& a)
{
  require (MEMORY, "Reading stacks");
  const Reader r = reader ();

  // slow_ms: samples for a while, and keeps those taken during frames that took longer
  const bool   slow     = a.contains ("slow_ms");
  const double slow_ms  = slow ? std::clamp (a ["slow_ms"].get <double> (), 1.0, 10000.0) : 0;
  const double for_s    = std::clamp (a.value ("seconds", 10.0), 1.0, 60.0);
  if (slow && a.contains ("samples")) throw Error { "slow_ms samples for seconds: leave samples out" };
  if (! slow && a.contains ("seconds")) throw Error { "seconds goes with slow_ms" };

  const int    samples  = slow ? INT_MAX : std::clamp (a.value ("samples", 1), 1, 2000),
               interval = std::clamp (a.value ("interval_ms", slow ? 2 : 10), 1, 1000),
               depth    = std::clamp (a.value ("depth", 24), 1, 100);
  const bool   sampling = slow || samples > 1;
  const size_t limit    = (size_t)std::clamp (a.value ("limit", sampling ? 5 : 30), 1, 500);
  const string filter   = lower (a.value ("filter", ""));

  if (! slow && (long long)samples * interval > 20000) throw Error { "Samples times interval must be at most 20 seconds" };

  const string symbols = a.value ("symbols", "special_k");
  if (symbols != "special_k" && symbols != "server") throw Error { "symbols must be special_k or server" };

  // Before the threads are listed, so that the guard knows all of them
  PauseGuard guard;

  // Threads
  std::vector <ThreadInfo> all;
  std::map <DWORD, string> names;
  const DWORD gui = GetWindowThreadProcessId (main_window (g_game.pid), nullptr);
  for (DWORD t : threads_of (g_game.pid))
  {
    if (guard.on && t == guard.thread) continue;
    ThreadInfo i { t, ThreadInfo::name_of (t), t == gui };
    i.cpu = ThreadInfo::time (t);
    names [t] = i.name;
    all.push_back (i);
  }
  if (all.empty ()) throw Error { "The game's threads cannot be listed" };

  std::vector <ThreadInfo> chosen;
  if (a.contains ("threads"))
  {
    for (auto& s : strings_of (a, "threads", 64))
    {
      const DWORD tid = strtoul (s.c_str (), nullptr, 0);
      size_t before = chosen.size ();
      for (auto& t : all) if (tid ? t.tid == tid : lower (t.name).find (lower (s)) != string::npos) chosen.push_back (t);
      if (chosen.size () == before) throw Error { "The game has no thread " + s };
    }
  }
  else if (sampling)
  {
    // The ones that are busy, and the one with the window
    Sleep (250);
    for (auto& t : all) t.used = ThreadInfo::time (t.tid) - t.cpu;
    std::stable_sort (all.begin (), all.end (), [](const ThreadInfo& x, const ThreadInfo& y) { return x.used > y.used; });
    for (auto& t : all) if (t.window || (chosen.size () < 8 && t.used > 0)) chosen.push_back (t);
  }
  else
  {
    chosen = all;
    std::stable_sort (chosen.begin (), chosen.end (), [](const ThreadInfo& x, const ThreadInfo& y)
                      { return x.window != y.window ? x.window : x.cpu > y.cpu; });
  }

  // When each frame was seen: the bridge records it on its own thread, while the stacks are sampled here
  if (slow)
  {
    json q = { { "op", "frames" }, { "record", "start" }, { "ms", (int)(for_s * 1000) + 3000 }, { "quiet", true } };
    json g;
    try { g = ask_bridge (q, 5000); }
    catch (const Error& e)
    {
      if (e.text.find ("record must") != string::npos) throw Error { "The game's bridge is older than this tool: restart the game for slow_ms" };
      throw;
    }
    if (! g.contains ("recording")) throw Error { "The game's bridge is older than this tool: restart the game for slow_ms" };
  }

  Walker walker (r, symbols == "server");
  walker.use_game_code ();
  json   out;

  auto about = [&](const ThreadInfo& t)
  {
    json j = { { "thread", t.tid }, { "cpu_ms", (long long)t.cpu } };
    if (! t.name.empty ()) j ["name"]   = t.name;
    if (t.window)          j ["window"] = true;
    return j;
  };
  auto text = [&](const std::vector <u64>& pcs)
  {
    json f = json::array ();
    walker.prepare (pcs);
    for (size_t i = 0; i < pcs.size (); ++i) f.push_back (walker.name (pcs [i], i == 0));
    return f;
  };
  auto shown = [&](const ThreadInfo& t, const json& frames)
  {
    if (filter.empty () || lower (t.name).find (filter) != string::npos) return true;
    for (auto& f : frames) if (lower (f.get <string> ()).find (filter) != string::npos) return true;
    return false;
  };

  if (! sampling)
  {
    HWCT wct = OpenThreadWaitChainSession (0, nullptr);
    std::vector <json> groups;
    size_t hidden = 0;

    for (auto& t : chosen)
    {
      const json frames = text (walker.walk (t.tid, depth));
      if (! shown (t, frames)) continue;

      json j = about (t), wait = wct ? wait_chain (wct, t.tid, names) : json ();
      if (! wait.is_null ()) j.update (wait);

      // Threads with the same stack, such as idle workers
      json* same = nullptr;
      for (auto& g : groups) if (! frames.empty () && g ["frames"] == frames) same = &g;
      if (same) (*same) ["threads"].push_back (j);
      else if (groups.size () >= limit && wait.is_null ()) ++hidden;
      else groups.push_back ({ { "threads", json::array ({ j }) }, { "frames", frames } });
    }
    if (wct) CloseThreadWaitChainSession (wct);

    out = { { "total_threads", all.size () }, { "stacks", groups } };
    if (hidden) out ["not_shown"] = hidden;
  }
  else
  {
    struct Seen   { std::map <std::vector <u64>, int> stacks; int count = 0; };
    struct Sample { size_t thread; u64 at; std::vector <u64> pcs; };
    std::vector <Seen>   seen (chosen.size ());
    std::vector <Sample> taken_list;   // slow_ms: all of them, until it is known which frame each was in

    for (auto& t : chosen) t.used = -ThreadInfo::time (t.tid);

    LARGE_INTEGER f, start, now;
    QueryPerformanceFrequency (&f);
    QueryPerformanceCounter   (&start);
    timeBeginPeriod (1);
    int taken = 0;
    for (; taken < samples; ++taken)
    {
      for (size_t i = 0; i < chosen.size (); ++i)
      {
        auto pcs = walker.walk (chosen [i].tid, depth);
        if (pcs.empty ()) continue;
        if (slow) { if (taken_list.size () < 400000) taken_list.push_back ({ i, walker.paused_at (), std::move (pcs) }); continue; }
        ++seen [i].stacks [pcs];
        ++seen [i].count;
      }
      QueryPerformanceCounter (&now);
      const double ms = (double)(now.QuadPart - start.QuadPart) * 1000 / (double)f.QuadPart, next = (taken + 1.0) * interval;
      if (ms > (slow ? for_s * 1000 : 30000) || ! running ()) { ++taken; break; }
      if (next > ms) Sleep ((DWORD)(next - ms) + 1);
    }
    timeEndPeriod (1);
    QueryPerformanceCounter (&now);
    const double seconds = (double)(now.QuadPart - start.QuadPart) / (double)f.QuadPart;

    // Which samples were in slow frames
    json   frames_j, slow_list = json::array ();
    std::map <string, std::pair <int, int>> compare; // Function: samples in slow frames, in others
    int    in_slow = 0, in_other = 0;
    if (slow)
    {
      const json rec = ask_bridge ({ { "op", "frames" }, { "record", "stop" }, { "quiet", true } }, 10000);
      const auto stamps = rec.value ("stamps", std::vector <u64> ());
      const u64  end    = rec.value ("now", (u64)now.QuadPart);
      const double fq   = (double)rec.value ("frequency", (long long)f.QuadPart);
      auto ms_between = [&](u64 a, u64 b) { return (double)(b - a) * 1000 / fq; };

      std::vector <double> d;
      for (size_t k = 1; k < stamps.size (); ++k) d.push_back (ms_between (stamps [k - 1], stamps [k]));
      struct Frame { double at, ms; int samples = 0; bool unfinished = false; };
      std::map <size_t, Frame> slow_frames; // By the index of the stamp that ends it (stamps.size (): not ended yet)
      for (size_t k = 1; k < stamps.size (); ++k)
        if (d [k - 1] > slow_ms) slow_frames [k] = { ms_between ((u64)start.QuadPart, stamps [k - 1]), d [k - 1] };
      if (! stamps.empty () && ms_between (stamps.back (), end) > slow_ms)
        slow_frames [stamps.size ()] = { ms_between ((u64)start.QuadPart, stamps.back ()), ms_between (stamps.back (), end), 0, true };

      // The functions of each distinct stack, once
      std::map <std::vector <u64>, std::vector <string>> fns;
      for (auto& s : taken_list)
      {
        const size_t k  = std::upper_bound (stamps.begin (), stamps.end (), s.at) - stamps.begin ();
        if (k == 0) continue;   // Before the first frame that was seen
        auto it = slow_frames.find (k);
        const bool is_slow = it != slow_frames.end ();

        auto& list = fns [s.pcs];
        if (list.empty ())
        {
          const json names_j = text (s.pcs);
          std::set <string> once;
          for (auto& n : names_j) { string fn = function_of (n.get <string> ()); if (once.insert (fn).second) list.push_back (fn); }
        }
        for (auto& fn : list) (is_slow ? compare [fn].first : compare [fn].second) += 1;
        if (is_slow) { ++it->second.samples; ++in_slow; ++seen [s.thread].stacks [s.pcs]; ++seen [s.thread].count; }
        else ++in_other;
      }

      std::vector <Frame> sf;
      for (auto& x : slow_frames) sf.push_back (x.second);
      std::stable_sort (sf.begin (), sf.end (), [](const Frame& x, const Frame& y) { return x.ms > y.ms; });
      auto r2 = [](double v) { return (double)(long long)(v * 100 + .5) / 100; };
      for (size_t i = 0; i < sf.size () && i < 10; ++i)
      {
        json j = { { "at_ms", r2 (sf [i].at) }, { "ms", r2 (sf [i].ms) }, { "samples", sf [i].samples } };
        if (sf [i].unfinished) j ["unfinished"] = true;
        slow_list.push_back (j);
      }
      double median = 0;
      if (! d.empty ()) { auto m = d; std::nth_element (m.begin (), m.begin () + m.size () / 2, m.end ()); median = m [m.size () / 2]; }
      frames_j = { { "count", d.size () }, { "slow", slow_frames.size () }, { "slow_ms", slow_ms }, { "median_ms", r2 (median) } };
      if (! d.empty ()) frames_j ["longest_ms"] = r2 (*std::max_element (d.begin (), d.end ()));
      if (rec.value ("missed", 0ull) > d.size () / 20) frames_j ["note"] = "Many frames came too fast to tell apart; only long ones are real";
    }

    json list = json::array ();
    std::map <string, std::pair <int, int>> functions; // Self, total
    int total = 0;

    for (size_t i = 0; i < chosen.size (); ++i)
    {
      auto& t = chosen [i];
      t.used += ThreadInfo::time (t.tid);

      // The same calls, whatever the exact instruction in the current function
      std::map <std::vector <string>, int> merged;
      for (auto& s : seen [i].stacks)
      {
        json frames = text (s.first);
        if (! shown (t, frames)) continue;
        std::set <string> once;
        for (size_t k = 0; k < frames.size (); ++k)
        {
          const string fn = function_of (frames [k]);
          if (k == 0) { functions [fn].first += s.second; frames [0] = fn; }
          if (once.insert (fn).second) functions [fn].second += s.second;
        }
        merged [frames.get <std::vector <string>> ()] += s.second;
        total += s.second;
      }
      if (merged.empty () && ! slow) continue;

      std::vector <std::pair <int, std::vector <string>>> top;
      for (auto& m : merged) top.push_back (std::make_pair (m.second, m.first));
      std::stable_sort (top.begin (), top.end (), [](auto& x, auto& y) { return x.first > y.first; });

      json j = about (t), s = json::array ();
      j.erase ("cpu_ms");
      j ["cpu_percent"] = (int)(t.used / (seconds * 10) + .5);
      j ["samples"]     = seen [i].count;
      for (size_t k = 0; k < top.size () && k < limit; ++k)
        s.push_back ({ { "percent", (int)(100.0 * top [k].first / seen [i].count + .5) }, { "frames", json (top [k].second) } });
      j ["stacks"] = s;
      if (top.size () > limit) j ["other_stacks"] = top.size () - limit;
      list.push_back (j);
    }

    json fn = json::array ();
    if (slow)
    {
      // What is in the samples of slow frames more often than in the others
      std::vector <std::pair <string, std::pair <double, double>>> top;
      for (auto& c : compare)
        if (in_slow) top.push_back ({ c.first, { 100.0 * c.second.first / in_slow, in_other ? 100.0 * c.second.second / in_other : 0.0 } });
      std::stable_sort (top.begin (), top.end (), [](auto& x, auto& y) { return x.second.first - x.second.second > y.second.first - y.second.second; });
      for (size_t i = 0; i < top.size () && i < 25; ++i)
        fn.push_back ({ { "function", top [i].first }, { "slow_percent", (int)(top [i].second.first + .5) }, { "other_percent", (int)(top [i].second.second + .5) } });

      out = { { "seconds", seconds }, { "samples_in_slow_frames", in_slow }, { "samples_in_other_frames", in_other }, { "frames", frames_j },
              { "slow_frames", slow_list }, { "threads", list }, { "functions", fn },
              { "note", "stacks are only of samples taken during frames over slow_ms. functions lists what is in those samples more often than in "
                        "the others: slow_percent against other_percent. Samples count time, also while waiting" } };
      if (! in_slow) out ["note"] = frames_j.value ("slow", 0) ? "Slow frames came, but no sample fell in them: lower interval_ms, or sample longer"
                                                               : "No frame took longer than slow_ms while sampling";
    }
    else
    {
      std::vector <std::pair <string, std::pair <int, int>>> top (functions.begin (), functions.end ());
      std::stable_sort (top.begin (), top.end (), [](auto& x, auto& y) { return x.second.second > y.second.second; });
      for (size_t i = 0; i < top.size () && i < 25; ++i)
        fn.push_back ({ { "function", top [i].first }, { "self", top [i].second.first }, { "total", top [i].second.second } });

      out = { { "samples", taken }, { "seconds", seconds }, { "threads", list }, { "all_samples", total }, { "functions", fn },
              { "note", "Samples count time, also while waiting. Use cpu_percent to tell working from waiting" } };
    }
  }

  if (symbols == "server")     out ["symbols"] = walker.symbol_report ();
  else if (! walker.symbols ()) out ["symbols"] = "No matching PDB next to Special K: its functions have no names";
  const json code = walker.code_report ();
  if (! code.is_null ())       out ["code_outside_modules"] = code;
  if (! guard.on)              out ["unguarded"] = "If sk-mcp were killed while it paused a thread, the thread would stay paused: " + guard.why;
  if (! r.x64)             out ["warning"] = "32-bit stacks can be incomplete, or have frames that are not real. Who waits for whom is mostly unknown: no deadlock shown does not mean that there is none";
  return out;
}

// ---- Input -------------------------------------------------------------------------

static string key_name (int vk)
{
  static const std::map <int, const char*> names = {
    { 1, "left mouse" }, { 2, "right mouse" }, { 4, "middle mouse" }, { 5, "mouse 4" }, { 6, "mouse 5" }, { 8, "backspace" }, { 9, "tab" },
    { 13, "enter" }, { 16, "shift" }, { 17, "ctrl" }, { 18, "alt" }, { 20, "caps lock" }, { 27, "escape" }, { 32, "space" }, { 33, "page up" },
    { 34, "page down" }, { 35, "end" }, { 36, "home" }, { 37, "left" }, { 38, "up" }, { 39, "right" }, { 40, "down" }, { 45, "insert" },
    { 46, "delete" }, { 91, "left windows" }, { 92, "right windows" }, { 160, "left shift" }, { 161, "right shift" }, { 162, "left ctrl" },
    { 163, "right ctrl" }, { 164, "left alt" }, { 165, "right alt" } };

  auto it = names.find (vk);
  if (it != names.end ()) return it->second;
  if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return string (1, (char)vk);
  if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string (vk - VK_F1 + 1);
  char s [16];
  sprintf_s (s, "key %02Xh", vk);
  return s;
}

struct Pad { WORD buttons; BYTE lt, rt; short lx, ly, rx, ry; };

static string pad_buttons (WORD b)
{
  static const char* names [] = { "up", "down", "left", "right", "start", "back", "left stick", "right stick", "LB", "RB", "guide", "?", "A", "B", "X", "Y" };
  string s;
  for (int i = 0; i < 16; ++i) if (b & (1 << i)) s += (s.empty () ? "" : ", ") + string (names [i]);
  return s;
}

static json tool_input (const json& a)
{
  require (MEMORY, "Reading input");

  const double seconds = std::clamp (a.value ("seconds", 1.0), 0.1, 30.0);

  Reader             r;
  std::vector <Item> items;
  if (a.contains ("items"))
  {
    r = reader ();
    for (auto& s : strings_of (a, "items", 64))
    {
      items.push_back (item_of (r, s));
      if (items.back ().count != 1) throw Error { "Single values only: " + s };
    }
  }

  // Not linked, as the game may be the only one that uses it
  struct State { DWORD packet; Pad pad; };
  static HMODULE xinput = LoadLibraryExW (L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  auto get = xinput ? (DWORD (WINAPI *)(DWORD, State *))GetProcAddress (xinput, "XInputGetState") : nullptr;

  const HWND hwnd = main_window (g_game.pid);

  std::map <int, int>    held;
  std::map <string, int> gui_flags;
  struct Value { json first, last; int changes = 0; };
  std::vector <Value> values (items.size ());
  struct PadSeen { bool on = false; std::map <WORD, int> buttons; Pad last = { }, most = { }; DWORD first = 0, packet = 0; } pads [4];
  for (DWORD i = 0; get && i < 4; ++i)
  {
    State s = { };
    if (get (i, &s) == ERROR_SUCCESS) { pads [i].on = true; pads [i].first = s.packet; }
  }

  int samples = 0, front = 0;
  for (const ULONGLONG end = GetTickCount64 () + (ULONGLONG)(seconds * 1000); samples == 0 || GetTickCount64 () < end; Sleep (15))
  {
    ++samples;

    // Keys pressed in other programs are nobody's business
    DWORD owner = 0;
    GetWindowThreadProcessId (GetForegroundWindow (), &owner);
    const bool mine = owner == g_game.pid;
    front += mine;

    for (int vk = 1; vk < 255; ++vk)
    {
      const bool harmless = (vk <= 6 && vk != 3) || (vk >= VK_SHIFT && vk <= VK_MENU) || (vk >= VK_LSHIFT && vk <= VK_RMENU);
      if ((mine || harmless) && (GetAsyncKeyState (vk) & 0x8000)) ++held [vk];
    }

    for (DWORD i = 0; get && i < 4; ++i)
    {
      State s = { };
      if (! pads [i].on || get (i, &s) != ERROR_SUCCESS) continue;
      auto& p = pads [i];
      ++p.buttons [s.pad.buttons];
      p.packet = s.packet;
      p.last   = s.pad;
      auto most = [](auto& m, auto v) { if (abs ((int)v) > abs ((int)m)) m = v; };
      most (p.most.lx, s.pad.lx); most (p.most.ly, s.pad.ly); most (p.most.rx, s.pad.rx); most (p.most.ry, s.pad.ry);
      most (p.most.lt, s.pad.lt); most (p.most.rt, s.pad.rt);
    }

    for (size_t i = 0; i < items.size (); ++i)
    {
      json v;
      try
      {
        BYTE b [8] = { };
        if (! r.read (resolve (r, items [i].address), b, (size_t)size_of (r, items [i].type))) throw Error { "" };
        v = value_json (r, items [i].type, b);
      }
      catch (const Error&) { v = "unreadable"; }
      if (samples == 1) values [i].first = v;
      else if (v != values [i].last) ++values [i].changes;
      values [i].last = v;
    }
  }

  auto percent = [&](int n) { return (int)(100.0 * n / samples + .5); };

  json keys = json::array (), pad = json::array (), notes = json::array ();
  for (auto& k : held) keys.push_back ({ { "key", key_name (k.first) }, { "down_percent", percent (k.second) } });

  for (int i = 0; i < 4; ++i)
  {
    auto& p = pads [i];
    if (! p.on) continue;
    json down = json::object ();
    std::map <string, int> each;
    for (auto& b : p.buttons) for (int k = 0; k < 16; ++k) if (b.first & (1 << k)) each [pad_buttons ((WORD)(1 << k))] += b.second;
    for (auto& e : each) down [e.first] = percent (e.second);
    pad.push_back ({ { "slot", i }, { "buttons_down_percent", down },
                     { "now",  { { "left", { p.last.lx, p.last.ly } }, { "right", { p.last.rx, p.last.ry } }, { "triggers", { p.last.lt, p.last.rt } } } },
                     { "most", { { "left", { p.most.lx, p.most.ly } }, { "right", { p.most.rx, p.most.ry } }, { "triggers", { p.most.lt, p.most.rt } } } },
                     { "packets", p.packet - p.first } });
  }

  json out = { { "seconds", seconds }, { "samples", samples }, { "game_in_front_percent", percent (front) }, { "keys_and_mouse", keys }, { "xinput", pad } };

  if (front < samples)
    notes.push_back ("The game was not in front all the time. Meanwhile, only mouse buttons and shift, ctrl and alt were looked at");
  if (hwnd)
  {
    GUITHREADINFO g = { sizeof (g) };
    POINT         c;
    RECT          clip;
    if (GetGUIThreadInfo (GetWindowThreadProcessId (hwnd, nullptr), &g))
    {
      auto which = [&](HWND h) -> json { if (! h) return nullptr; return h == hwnd ? json ("game") : json (title_of (h).empty () ? "other" : title_of (h)); };
      out ["window"] = { { "active", which (g.hwndActive) }, { "focus", which (g.hwndFocus) }, { "capture", which (g.hwndCapture) } };
      if (g.flags & (GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE))
        notes.push_back ("The window is in a menu: its thread does not return until that ends. Alt can open one");
      if (g.flags & GUI_INMOVESIZE) notes.push_back ("The window is being moved or resized: its thread does not return until that ends");
    }
    if (GetCursorPos (&c) && ScreenToClient (hwnd, &c)) out ["cursor_in_client_area"] = { c.x, c.y };
    if (GetClipCursor (&clip)) out ["cursor_limited_to"] = rect_json (clip);
    if (IsHungAppWindow (hwnd)) notes.push_back ("The window does not respond. sk_stacks shows what its thread does");
  }

  if (! items.empty ())
  {
    json list = json::array ();
    for (size_t i = 0; i < items.size (); ++i)
    {
      json j = { { "item", items [i].text }, { "value", values [i].last }, { "changes", values [i].changes } };
      if (values [i].changes) j ["first"] = values [i].first;
      list.push_back (j);
    }
    out ["game"] = list;
  }

  try
  {
    json s = json::object (), found = ask_bridge ({ { "op", "get" }, { "names", known_names ("Input") } }, 3000) ["found"];
    for (auto& x : found.items ()) if (x.value ().contains ("value")) s [x.key ()] = x.value () ["value"];
    out ["special_k"] = s;
  }
  catch (const Error& e) { notes.push_back ("Special K's input settings: " + e.text); }

  if (! notes.empty ()) out ["notes"] = notes;
  return out;
}
