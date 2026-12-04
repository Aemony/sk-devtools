// Guard for threads that sk-mcp pauses. Part of bridge.cpp.
//
// sk-mcp pauses each thread of the game for a moment to copy its registers and stack. If sk-mcp is killed in that moment,
// nothing would resume the thread. So before pausing anything, sk-mcp asks for "guard": the bridge notes how often each
// thread is suspended now, and its own guard thread (which sk-mcp never pauses) watches sk-mcp's process. If that process
// ends while the guard is on, every thread that is suspended more often than noted is resumed that many times.

struct Guarded { DWORD tid; HANDLE thread; ULONG count; };

static SRWLOCK                g_guard_lock   = SRWLOCK_INIT;
static std::vector <Guarded>  g_guarded;
static HANDLE                 g_guard_client = nullptr;   // sk-mcp's process, while the guard is on
static HANDLE                 g_guard_thread = nullptr;
static DWORD                  g_guard_tid    = 0;

static bool suspend_count (HANDLE thread, ULONG* count)
{
  using Query = LONG (NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);
  static auto query = (Query)GetProcAddress (GetModuleHandleW (L"ntdll"), "NtQueryInformationThread");
  *count = 0;
  return query && query (thread, 35 /* ThreadSuspendCount, Windows 8.1 and later */, count, sizeof (*count), nullptr) >= 0;
}

// Needs the lock
static void guard_clear (void)
{
  for (auto& g : g_guarded) CloseHandle (g.thread);
  g_guarded.clear ();
  if (g_guard_client) CloseHandle (g_guard_client);
  g_guard_client = nullptr;
}

// Needs the lock. Returns how many times threads were resumed
static int guard_release (void)
{
  int resumed = 0;
  for (auto& g : g_guarded)
  {
    ULONG now;
    if (! suspend_count (g.thread, &now)) continue;
    for (; now > g.count; --now)
    {
      if (ResumeThread (g.thread) == (DWORD)-1) break;
      ++resumed;
    }
  }
  guard_clear ();
  return resumed;
}

static DWORD WINAPI guard_watch (void*)
{
  while (! g_stop)
  {
    int  resumed = -1;
    AcquireSRWLockExclusive (&g_guard_lock);
    if (g_guard_client && WaitForSingleObject (g_guard_client, 0) == WAIT_OBJECT_0) resumed = guard_release ();
    ReleaseSRWLockExclusive (&g_guard_lock);
    if (resumed >= 0) audit ("sk-mcp ended while threads could be paused: resumed " + std::to_string (resumed) + " time(s)");
    Sleep (50);
  }
  return 0;
}

static json op_guard (const json& q)
{
  if (! q.value ("on", true))
  {
    AcquireSRWLockExclusive (&g_guard_lock);
    guard_clear ();
    ReleaseSRWLockExclusive (&g_guard_lock);
    return { { "guard", false } };
  }

  ULONG count;
  if (! suspend_count (GetCurrentThread (), &count)) throw Error { "Windows does not tell how often a thread is suspended (before Windows 8.1)" };

  if (! g_guard_thread)
  {
    g_guard_thread = CreateThread (nullptr, 0, guard_watch, nullptr, 0, &g_guard_tid);
    if (! g_guard_thread) throw Error { "Could not start the guard's thread" };
  }

  ULONG client = 0;
  HANDLE process = GetNamedPipeClientProcessId (g_pipe, &client) ? OpenProcess (SYNCHRONIZE, FALSE, client) : nullptr;
  if (! process) throw Error { "sk-mcp's process cannot be watched" };

  std::vector <Guarded> list;
  HANDLE        snap = CreateToolhelp32Snapshot (TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 e    = { sizeof (e) };
  if (snap != INVALID_HANDLE_VALUE)
  {
    if (Thread32First (snap, &e))
      do
      {
        if (e.th32OwnerProcessID != GetCurrentProcessId () || e.th32ThreadID == g_guard_tid) continue;
        HANDLE t = OpenThread (THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME, FALSE, e.th32ThreadID);
        if (! t) continue;
        if (suspend_count (t, &count)) list.push_back ({ e.th32ThreadID, t, count });
        else CloseHandle (t);
      }
      while (Thread32Next (snap, &e));
    CloseHandle (snap);
  }

  AcquireSRWLockExclusive (&g_guard_lock);
  guard_clear ();
  g_guarded      = std::move (list);
  g_guard_client = process;
  const size_t n = g_guarded.size ();
  ReleaseSRWLockExclusive (&g_guard_lock);

  return { { "guard", true }, { "guard_thread", g_guard_tid }, { "threads", n } };
}
