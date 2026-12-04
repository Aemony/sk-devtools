// Code that is made while the game runs (JIT), which belongs to no module: what Windows knows to unwind it (64-bit),
// and, if the game runs Mono (Unity's Mono games, and others that embed it), the method it was compiled from. For
// sk-mcp's stack walker, which works from outside the game. Part of bridge.cpp.
//
// Only reads. Mono is asked on a thread of its own, attached to Mono for the lookup and detached after: Mono's locks can
// be held by a hung thread, which is when stacks are needed most, so the answer comes after 2 seconds at most.

struct MonoApi
{
  HMODULE module = nullptr;
  void* (__cdecl* root_domain)   (void)                        = nullptr;
  void* (__cdecl* thread_attach) (void *)                      = nullptr;
  void  (__cdecl* thread_detach) (void *)                      = nullptr;
  void  (__cdecl* domain_foreach)(void (__cdecl*)(void *, void *), void *) = nullptr;
  void* (__cdecl* jit_find)      (void *, void *)              = nullptr;
  void* (__cdecl* jit_method)    (void *)                      = nullptr;
  void* (__cdecl* jit_start)     (void *)                      = nullptr;
  int   (__cdecl* jit_size)      (void *)                      = nullptr;
  char* (__cdecl* full_name)     (void *, int)                 = nullptr;
  void  (__cdecl* release)       (void *)                      = nullptr;
};

static MonoApi g_mono;

// Mono can be loaded late, so it is looked for until it is found
static bool find_mono (void)
{
  if (g_mono.module) return true;

  HMODULE mods [1024];
  DWORD   need = 0;
  if (! K32EnumProcessModules (GetCurrentProcess (), mods, sizeof (mods), &need)) return false;

  for (DWORD i = 0; i < need / sizeof (HMODULE) && i < 1024; ++i)
  {
    HMODULE m = mods [i];
    if (! GetProcAddress (m, "mono_jit_info_table_find")) continue;

    MonoApi a;
    a.module         = m;
    a.root_domain    = (decltype (a.root_domain))    GetProcAddress (m, "mono_get_root_domain");
    a.thread_attach  = (decltype (a.thread_attach))  GetProcAddress (m, "mono_thread_attach");
    a.thread_detach  = (decltype (a.thread_detach))  GetProcAddress (m, "mono_thread_detach");
    a.domain_foreach = (decltype (a.domain_foreach)) GetProcAddress (m, "mono_domain_foreach");
    a.jit_find       = (decltype (a.jit_find))       GetProcAddress (m, "mono_jit_info_table_find");
    a.jit_method     = (decltype (a.jit_method))     GetProcAddress (m, "mono_jit_info_get_method");
    a.jit_start      = (decltype (a.jit_start))      GetProcAddress (m, "mono_jit_info_get_code_start");
    a.jit_size       = (decltype (a.jit_size))       GetProcAddress (m, "mono_jit_info_get_code_size");
    a.full_name      = (decltype (a.full_name))      GetProcAddress (m, "mono_method_full_name");
    a.release        = (decltype (a.release))        GetProcAddress (m, "mono_free");
    if (! a.release) a.release = (decltype (a.release)) GetProcAddress (m, "g_free");

    if (a.root_domain && a.thread_attach && a.thread_detach && a.jit_method && a.jit_start && a.jit_size && a.full_name && a.release)
    {
      g_mono = a;
      return true;
    }
  }
  return false;
}

// Plain functions, without C++ objects, so that SEH can guard them

static void __cdecl add_domain (void* domain, void* list)
{
  void** l = (void **)list;
  for (int i = 0; i < 16; ++i) if (! l [i]) { l [i] = domain; return; }
}

static void* mono_attach_guarded (void** domains)
{
  __try
  {
    void* root = g_mono.root_domain ();
    if (! root) return nullptr;
    void* thread = g_mono.thread_attach (root);
    domains [0] = root;
    if (g_mono.domain_foreach) { void* more [16] = { }; g_mono.domain_foreach (add_domain, more);
                                 for (int i = 0, n = 1; i < 16 && n < 16; ++i) if (more [i] && more [i] != root) domains [n++] = more [i]; }
    return thread;
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static void mono_detach_guarded (void* thread)
{
  __try                                { g_mono.thread_detach (thread); }
  __except (EXCEPTION_EXECUTE_HANDLER) { }
}

// Name to be released with g_mono.release
static bool mono_lookup_guarded (void* const* domains, uintptr_t at, uintptr_t* start, int* size, char** name)
{
  __try
  {
    for (int i = 0; i < 16 && domains [i]; ++i)
    {
      void* ji = g_mono.jit_find (domains [i], (void *)at);
      if (! ji) continue;
      *start = (uintptr_t)g_mono.jit_start (ji);
      *size  = g_mono.jit_size (ji);
      void* method = g_mono.jit_method (ji);
      *name  = method ? g_mono.full_name (method, 0) : nullptr;
      return true;
    }
    return false;
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void mono_release_guarded (char* p)
{
  __try                                { g_mono.release (p); }
  __except (EXCEPTION_EXECUTE_HANDLER) { }
}

#ifdef _WIN64
static bool unwind_lookup_guarded (DWORD64 at, DWORD64* base, DWORD* begin, DWORD* end, DWORD* data)
{
  __try
  {
    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry (at, base, nullptr);
    if (! f) return false;
    *begin = f->BeginAddress; *end = f->EndAddress; *data = f->UnwindData;
    return true;
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
#endif

struct CodeJob
{
  std::vector <unsigned long long> at;
  bool                             names = true;
  json                             out   = json::array ();
  bool                             mono  = false;
  volatile LONG                    users = 2;   // The pipe's thread and the job's thread: the last one deletes it
};

static void code_job_run (CodeJob& job)
{
  void* domains [16] = { };
  void* thread       = job.names && find_mono () ? mono_attach_guarded (domains) : nullptr;
  job.mono = thread != nullptr;

  for (unsigned long long at : job.at)
  {
    json j = { { "at", at } };
#ifdef _WIN64
    DWORD64 base = 0;
    DWORD   b = 0, e = 0, d = 0;
    if (unwind_lookup_guarded (at, &base, &b, &e, &d))
      j ["unwind"] = { { "base", (unsigned long long)base }, { "begin", b }, { "end", e }, { "data", d } };
#endif
    uintptr_t start = 0;
    int       size  = 0;
    char*     name  = nullptr;
    if (thread && mono_lookup_guarded (domains, (uintptr_t)at, &start, &size, &name))
    {
      j ["start"] = (unsigned long long)start;
      j ["size"]  = size;
      j ["name"]  = name ? std::string (name) : std::string ("(Mono code without a method, such as a trampoline)");
      if (name) mono_release_guarded (name);
    }
    job.out.push_back (j);
  }

  if (thread) mono_detach_guarded (thread);
}

static DWORD WINAPI code_job_thread (void* p)
{
  CodeJob* job = (CodeJob *)p;
  try { code_job_run (*job); } catch (...) { }
  if (InterlockedDecrement (&job->users) == 0) delete job;
  return 0;
}

static volatile LONG g_code_stuck = 0; // A lookup that did not finish in time: no other is started while it runs

static json op_code (const json& q)
{
  if (g_code_stuck) return { { "code", json::array () }, { "busy", true } };

  CodeJob* job = new CodeJob;
  for (auto& a : q.at ("addresses")) job->at.push_back (a.get <unsigned long long> ());
  if (job->at.size () > 4096) { delete job; throw Error { "At most 4096 addresses" }; }
  job->names = q.value ("names", true);

  HANDLE t = CreateThread (nullptr, 0, code_job_thread, job, 0, nullptr);
  if (! t) { delete job; throw Error { "Could not start a thread" }; }

  json r;
  if (WaitForSingleObject (t, 2000) == WAIT_OBJECT_0)
  {
    CloseHandle (t);
    r = { { "code", job->out }, { "mono", job->mono } };
  }
  else
  {
    // No other lookup until this one is done: a second thread waits for it, and takes over its handle
    InterlockedExchange (&g_code_stuck, 1);
    r = { { "code", json::array () }, { "busy", true } };
    struct Watch { static DWORD WINAPI run (void* h) { WaitForSingleObject ((HANDLE)h, INFINITE); CloseHandle ((HANDLE)h);
                                                       InterlockedExchange (&g_code_stuck, 0); return 0; } };
    HANDLE w = CreateThread (nullptr, 0, Watch::run, t, 0, nullptr);
    if (w) CloseHandle (w);
    else   CloseHandle (t);   // Then it stays marked as stuck
  }
  if (InterlockedDecrement (&job->users) == 0) delete job;
  return r;
}
