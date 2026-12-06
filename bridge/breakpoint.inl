// Hardware breakpoints for sk_breakpoint. Part of bridge.cpp.
//
// One breakpoint at a time, in one of the processor's four debug registers, in every thread of the game. Writes (or
// reads and writes) of 1, 2, 4 or 8 bytes, or the execution of an instruction. A vectored exception handler notes each
// hit: the instruction, a few return addresses, the thread, and the value after a write. It never stops the game.
//
// A thread of its own sets the registers, also in threads that start later, and takes them out of every thread when the
// time is up (by the clock), on stop, after too many hits, and on disconnect. It can first wait until the value meets a
// condition. The handler stays installed, as a hit can still be on its way after the registers are cleared: it then
// clears the register in that thread too.
//
// Nothing is allocated in the handler, and the lock it takes is never held while threads are paused.

#include <math.h>

static const int BP_SITES = 128, BP_STACKS = 4, BP_FRAMES = 8;

struct BpStack { unsigned long long frames [BP_FRAMES]; LONG hits; DWORD tid; };

struct BpSite
{
  unsigned long long ip;          // After the instruction for data breakpoints (where the processor reports it)
  LONG               hits, other; // other: hits with a stack that did not fit
  LONG               stacks;
  DWORD              tid;
  unsigned long long value;       // Of the watched bytes, after the last hit
  LONGLONG           first, last; // QPC
  BpStack            stack [BP_STACKS];
};

static struct Breakpoint
{
  // Read by the handler
  volatile LONG  armed = 0;       // Hits are recorded
  volatile LONG  used  = 0;       // Since the first breakpoint: the handler takes what is left of ours
  int            slot  = -1;
  uintptr_t      address = 0;
  int            size = 4, kind = 1;   // kind: 0 execute, 1 write, 3 read or write (as in DR7)
  int            depth = 6;
  LONG           max_hits = 0;
  volatile LONG  total = 0, dropped = 0;
  volatile LONG  spin = 0;
  LONG           sites = 0;
  BpSite         site [BP_SITES];

  // Only the thread and requests
  HANDLE         thread = nullptr;
  volatile LONG  stop = 0;
  ULONGLONG      deadline = 0;    // GetTickCount64
  LONGLONG       armed_at = 0, ended_at = 0;
  int            when = 0;        // 0 none, 1 equals, 2 changes by more than threshold
  std::vector <BYTE> equals;
  std::string    type;
  double         threshold = 0, start_value = 0;
  std::string    state;           // waiting, armed, ended: ...
  int            threads = 0, refused = 0, still_set = 0;
} g_bp;

static SRWLOCK g_bp_lock = SRWLOCK_INIT; // state, threads, refused, still_set

static PVOID g_bp_handler;

static DWORD_PTR* dr_of (CONTEXT& c) { return (DWORD_PTR *)&c.Dr0; } // Dr0 to Dr3 follow each other

static DWORD_PTR dr7_bits (int slot, int kind, int size)
{
  const DWORD_PTR len = size == 1 ? 0 : size == 2 ? 1 : size == 8 ? 2 : 3;
  return ((DWORD_PTR)1 << (slot * 2)) | ((DWORD_PTR)kind << (16 + slot * 4)) | (len << (18 + slot * 4));
}

static DWORD_PTR dr7_mask (int slot) { return ((DWORD_PTR)3 << (slot * 2)) | ((DWORD_PTR)0xF << (16 + slot * 4)); }

static void bp_spin_lock (void)   { while (InterlockedCompareExchange (&g_bp.spin, 1, 0)) YieldProcessor (); }
static void bp_spin_unlock (void) { InterlockedExchange (&g_bp.spin, 0); }

// A few frames from the context of the hit. No C++ objects, for SEH
#ifndef _WIN64
// Whether r follows a call (E8 rel32, or FF /2 with a ModRM of 1, 2, 3, 6 or 7 bytes)
static bool bp_after_call (DWORD r)
{
  __try
  {
    const BYTE* p = (const BYTE *)(uintptr_t)r;
    if (r < 0x10000 || p [-5] == 0xE8) return r >= 0x10000;
    for (int k : { 2, 3, 4, 6, 7 })
      if (p [-k] == 0xFF && ((p [1 - k] >> 3) & 7) == 2) return true;
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { }
  return false;
}
#endif

static int bp_stack (const CONTEXT* hit, unsigned long long* frames, int most)
{
  int n = 0;
  __try
  {
#ifdef _WIN64
    CONTEXT c = *hit;
    for (; n < most && c.Rip; ++n)
    {
      frames [n] = c.Rip;
      DWORD64 image = 0;
      PRUNTIME_FUNCTION f = RtlLookupFunctionEntry (c.Rip, &image, nullptr);
      if (! f) { c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8; } // A leaf function, or code without unwind data
      else
      {
        void* data = nullptr; DWORD64 frame = 0;
        RtlVirtualUnwind (UNW_FLAG_NHANDLER, image, c.Rip, f, &c, &data, &frame, nullptr);
      }
    }
#else
    frames [n++] = hit->Eip;
    // At a function's start, or in one without a frame, the caller is not in the EBP chain: on top of the stack, then
    DWORD top = 0;
    __try { top = *(const DWORD *)(uintptr_t)hit->Esp; } __except (EXCEPTION_EXECUTE_HANDLER) { }
    const bool on_top = n < most && bp_after_call (top);
    if (on_top) frames [n++] = top;
    bool first = true;
    for (DWORD ebp = hit->Ebp; n < most && ebp; first = false)
    {
      const DWORD ret = ((DWORD *)(uintptr_t)ebp) [1], next = ((DWORD *)(uintptr_t)ebp) [0];
      if (! ret) break;
      if (! (first && on_top && ret == top)) frames [n++] = ret; // The same caller, found both ways
      if (next <= ebp) break;
      ebp = next;
    }
#endif
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { }
  return n;
}

static unsigned long long bp_value (void)
{
  unsigned long long v = 0;
  __try { memcpy (&v, (const void *)g_bp.address, (size_t)g_bp.size); }
  __except (EXCEPTION_EXECUTE_HANDLER) { }
  return v;
}

static void bp_record (const CONTEXT* c)
{
  unsigned long long frames [BP_FRAMES] = { };
  const int n = bp_stack (c, frames, std::min (g_bp.depth + 1, BP_FRAMES));
  const unsigned long long value = g_bp.kind ? bp_value () : 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);

  InterlockedIncrement (&g_bp.total);
  bp_spin_lock ();
  BpSite* s = nullptr;
  for (LONG i = 0; i < g_bp.sites && ! s; ++i) if (g_bp.site [i].ip == frames [0]) s = &g_bp.site [i];
  if (! s && g_bp.sites < BP_SITES)
  {
    s = &g_bp.site [g_bp.sites++];
    memset (s, 0, sizeof (*s));
    s->ip = frames [0]; s->tid = GetCurrentThreadId (); s->first = now.QuadPart;
  }
  if (s)
  {
    ++s->hits; s->value = value; s->last = now.QuadPart;
    BpStack* k = nullptr;
    for (LONG i = 0; i < s->stacks && ! k; ++i) if (! memcmp (s->stack [i].frames + 1, frames + 1, sizeof (frames) - sizeof (frames [0]))) k = &s->stack [i];
    if (! k && s->stacks < BP_STACKS)
    {
      k = &s->stack [s->stacks++];
      memcpy (k->frames, frames, sizeof (frames));
      k->hits = 0; k->tid = GetCurrentThreadId ();
      (void)n;
    }
    if (k) ++k->hits; else ++s->other;
  }
  else ++g_bp.dropped;
  bp_spin_unlock ();
}

static LONG CALLBACK bp_handler (EXCEPTION_POINTERS* e)
{
  if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || ! g_bp.used) return EXCEPTION_CONTINUE_SEARCH;

  CONTEXT*  c    = e->ContextRecord;
  const int slot = g_bp.slot;
  if (slot < 0 || ! (c->Dr6 & ((DWORD_PTR)1 << slot)) || dr_of (*c) [slot] != g_bp.address) return EXCEPTION_CONTINUE_SEARCH;

  c->Dr6 &= ~(DWORD_PTR)0xF;
  if (g_bp.kind == 0) c->EFlags |= 0x10000; // Resume flag: go on with the instruction, rather than stop at it again

  if (! g_bp.armed) { c->Dr7 &= ~dr7_mask (slot); return EXCEPTION_CONTINUE_EXECUTION; }

  bp_record (c);
  if (g_bp.max_hits && g_bp.total >= g_bp.max_hits)
  {
    InterlockedExchange (&g_bp.armed, 0);
    c->Dr7 &= ~dr7_mask (slot);
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

// Sets or clears the breakpoint in one thread. -1: could not; 0: done; 1: the slot is in use by something else
static int bp_thread_set (DWORD tid, bool on)
{
  HANDLE t = OpenThread (THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, tid);
  if (! t) return -1;

  int r = -1;
  if (SuspendThread (t) != (DWORD)-1)
  {
    alignas (16) CONTEXT c = { };
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext (t, &c))
    {
      const int slot = g_bp.slot;
      DWORD_PTR* dr  = dr_of (c);
      const bool ours = dr [slot] == g_bp.address;
      if (on)
      {
        if ((c.Dr7 & ((DWORD_PTR)3 << (slot * 2))) && ! ours) r = 1;
        else
        {
          dr [slot] = g_bp.address;
          c.Dr7 = (c.Dr7 & ~dr7_mask (slot)) | dr7_bits (slot, g_bp.kind, g_bp.size);
          r = SetThreadContext (t, &c) ? 0 : -1;
        }
      }
      else if (ours && (c.Dr7 & dr7_mask (slot)))
      {
        c.Dr7 &= ~dr7_mask (slot);
        dr [slot] = 0;
        r = SetThreadContext (t, &c) ? 0 : -1;
      }
      else r = 0;
    }
    ResumeThread (t);
  }
  CloseHandle (t);
  return r;
}

// Whether a thread still has it
static bool bp_thread_has (DWORD tid)
{
  HANDLE t = OpenThread (THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, tid);
  if (! t) return false;
  bool has = false;
  if (SuspendThread (t) != (DWORD)-1)
  {
    alignas (16) CONTEXT c = { };
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext (t, &c)) has = (c.Dr7 & ((DWORD_PTR)3 << (g_bp.slot * 2))) && dr_of (c) [g_bp.slot] == g_bp.address;
    ResumeThread (t);
  }
  CloseHandle (t);
  return has;
}

// A free slot in every thread, or -1
static int bp_free_slot (const std::vector <DWORD>& tids)
{
  int used = 0;
  for (DWORD tid : tids)
  {
    HANDLE t = OpenThread (THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (! t) continue;
    if (SuspendThread (t) != (DWORD)-1)
    {
      alignas (16) CONTEXT c = { };
      c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      if (GetThreadContext (t, &c)) for (int s = 0; s < 4; ++s) if (c.Dr7 & ((DWORD_PTR)3 << (s * 2))) used |= 1 << s;
      ResumeThread (t);
    }
    CloseHandle (t);
  }
  for (int s = 3; s >= 0; --s) if (! (used & (1 << s))) return s;
  return -1;
}

static void bp_state (const std::string& s)
{
  AcquireSRWLockExclusive (&g_bp_lock);
  g_bp.state = s;
  ReleaseSRWLockExclusive (&g_bp_lock);
}

static double bp_number (const std::vector <BYTE>& b, const std::string& type)
{
  auto get = [&](auto v) { memcpy (&v, b.data (), std::min (sizeof (v), b.size ())); return v; };
  if (type == "u8")  return get ((unsigned char)0);
  if (type == "i8")  return get ((signed char)0);
  if (type == "u16") return get ((unsigned short)0);
  if (type == "i16") return get ((short)0);
  if (type == "u32") return get (0u);
  if (type == "i32") return get (0);
  if (type == "u64") return (double)get (0ull);
  if (type == "i64") return (double)get (0ll);
  if (type == "f32") return get (0.f);
  if (type == "f64") return get (0.0);
  return 0;
}

static bool bp_read (std::vector <BYTE>& b)
{
  b.assign ((size_t)g_bp.size, 0);
  return peek (g_bp.address, b);
}

static DWORD WINAPI bp_run (void*)
{
  // The condition first
  std::vector <BYTE> b;
  bool met = g_bp.when == 0;
  while (! met && ! g_bp.stop && GetTickCount64 () < g_bp.deadline)
  {
    if (bp_read (b))
    {
      if (g_bp.when == 1) met = b == g_bp.equals;
      else
      {
        const double v = bp_number (b, g_bp.type);
        met = v != v ? false : fabs (v - g_bp.start_value) > g_bp.threshold;
      }
    }
    if (! met) Sleep (1);
  }

  if (met && ! g_bp.stop && GetTickCount64 () < g_bp.deadline)
  {
    LARGE_INTEGER now;
    QueryPerformanceCounter (&now);
    g_bp.armed_at = now.QuadPart;
    InterlockedExchange (&g_bp.used, 1);
    InterlockedExchange (&g_bp.armed, 1);
    bp_state ("armed");

    std::set <DWORD> done;
    int refused = 0;
    while (! g_bp.stop && g_bp.armed && GetTickCount64 () < g_bp.deadline)
    {
      for (DWORD tid : game_threads ())
      {
        if (done.count (tid)) continue;
        const int r = bp_thread_set (tid, true);
        if (r == 0) done.insert (tid);
        if (r == 1) { done.insert (tid); ++refused; }
      }
      AcquireSRWLockExclusive (&g_bp_lock);
      g_bp.threads = (int)done.size () - refused;
      g_bp.refused = refused;
      ReleaseSRWLockExclusive (&g_bp_lock);
      for (int i = 0; i < 4 && ! g_bp.stop && g_bp.armed && GetTickCount64 () < g_bp.deadline; ++i) Sleep (5);
    }
  }

  const bool hits_ended = met && ! g_bp.armed && ! g_bp.stop && GetTickCount64 () < g_bp.deadline;
  InterlockedExchange (&g_bp.armed, 0);

  // Out of every thread, also those that were not armed by this (a thread may have been missed in the list)
  int still = 0;
  if (g_bp.used)
  {
    for (DWORD tid : game_threads ()) bp_thread_set (tid, false);
    for (DWORD tid : game_threads ()) still += bp_thread_has (tid);
  }

  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  g_bp.ended_at = now.QuadPart;
  AcquireSRWLockExclusive (&g_bp_lock);
  g_bp.still_set = still;
  g_bp.state = hits_ended ? "ended: max_hits reached" : g_bp.stop ? "ended: stopped" :
               met ? "ended: time is up" : "ended: time is up before the condition was met";
  ReleaseSRWLockExclusive (&g_bp_lock);
  return 0;
}

static bool bp_active (void) { return g_bp.thread != nullptr; }

static json bp_report (bool all)
{
  LARGE_INTEGER freq, now;
  QueryPerformanceFrequency (&freq);
  QueryPerformanceCounter (&now);
  auto ms = [&](LONGLONG t) { return g_bp.armed_at ? (double)(t - g_bp.armed_at) * 1000 / (double)freq.QuadPart : 0; };

  json r;
  AcquireSRWLockShared (&g_bp_lock);
  r ["state"] = g_bp.state;
  r ["threads"] = g_bp.threads;
  if (g_bp.refused) r ["threads_refused"] = g_bp.refused;
  if (g_bp.state.compare (0, 5, "ended") == 0) r ["still_set"] = g_bp.still_set;
  ReleaseSRWLockShared (&g_bp_lock);

  r ["address"] = address_text (g_bp.address);
  r ["kind"]    = g_bp.kind == 0 ? "execute" : g_bp.kind == 1 ? "write" : "readwrite";
  r ["size"]    = g_bp.size;
  r ["slot"]    = g_bp.slot;
  r ["hits"]    = g_bp.total;
  if (g_bp.dropped) r ["hits_not_kept"] = g_bp.dropped;
  if (g_bp.armed_at) r ["armed_ms"] = ms (g_bp.ended_at ? g_bp.ended_at : now.QuadPart);

  json sites = json::array ();
  if (all)
  {
    std::vector <BpSite> copy;
    bp_spin_lock ();
    copy.assign (g_bp.site, g_bp.site + g_bp.sites);   // Allocates while the lock is held, but no thread is paused now
    bp_spin_unlock ();
    for (auto& s : copy)
    {
      json stacks = json::array ();
      for (LONG i = 0; i < s.stacks; ++i)
      {
        json frames = json::array ();
        for (int k = 1; k < BP_FRAMES && s.stack [i].frames [k]; ++k) frames.push_back (address_text ((uintptr_t)s.stack [i].frames [k]));
        stacks.push_back ({ { "hits", s.stack [i].hits }, { "thread", s.stack [i].tid }, { "frames", frames } });
      }
      json j = { { "ip", address_text ((uintptr_t)s.ip) }, { "hits", s.hits }, { "thread", s.tid }, { "stacks", stacks },
                 { "first_ms", ms (s.first) }, { "last_ms", ms (s.last) } };
      if (g_bp.kind) j ["value"] = address_text ((uintptr_t)s.value);
      if (s.other) j ["other_stacks"] = s.other;
      sites.push_back (j);
    }
  }
  r ["sites"] = sites;
  return r;
}

// Stops it and takes it out of every thread; returns what it saw
static json bp_end (void)
{
  if (! g_bp.thread) throw Error { "No breakpoint was started" };
  InterlockedExchange (&g_bp.stop, 1);
  WaitForSingleObject (g_bp.thread, 10000);
  CloseHandle (g_bp.thread);
  g_bp.thread = nullptr;
  g_bp_tid    = 0;
  return bp_report (true);
}

static json op_breakpoint (const json& q)
{
  const std::string action = q.value ("action", "start");

  if (action == "read") { if (! g_bp.thread && ! g_bp.used) throw Error { "No breakpoint was started" }; return bp_report (q.value ("sites", true)); }
  if (action == "stop") return bp_end ();
  if (action != "start") throw Error { "action must be start, read or stop" };

  if (g_bp.thread) bp_end ();

  const uintptr_t address = (uintptr_t)strtoull (q.at ("address").get <std::string> ().c_str (), nullptr, 16);
  const std::string kind  = q.value ("kind", "write");
  const int size = kind == "execute" ? 1 : q.value ("size", 4);
  const double seconds = q.value ("seconds", 5.0);

  if (size != 1 && size != 2 && size != 4 && (size != 8 || sizeof (void *) != 8)) throw Error { "size must be 1, 2, 4 or 8 (8 only in 64-bit games)" };
  if (address % size) throw Error { "The address must be a multiple of the size" };
  if (kind != "write" && kind != "readwrite" && kind != "execute") throw Error { "kind must be write, readwrite or execute" };
  if (! (seconds > 0 && seconds <= 240)) throw Error { "seconds must be more than 0 and at most 240" };

  std::vector <BYTE> probe ((size_t)size);
  if (! peek (address, probe)) throw Error { "Not readable: " + address_text (address) };

  // What is left of an earlier one must not be taken for this one
  bp_spin_lock ();
  g_bp.sites = 0;
  bp_spin_unlock ();

  g_bp.address  = address;
  g_bp.size     = size;
  g_bp.kind     = kind == "execute" ? 0 : kind == "write" ? 1 : 3;
  g_bp.depth    = std::clamp (q.value ("depth", 6), 0, BP_FRAMES - 1);
  g_bp.max_hits = (LONG)std::clamp (q.value ("max_hits", 100000), 1, 10000000);
  g_bp.total = 0; g_bp.dropped = 0; g_bp.stop = 0; g_bp.armed_at = 0; g_bp.ended_at = 0;
  g_bp.when = 0; g_bp.equals.clear ();
  g_bp.threads = 0; g_bp.refused = 0; g_bp.still_set = 0;

  if (q.contains ("equals"))
  {
    g_bp.when   = 1;
    g_bp.equals = unhex_long (q ["equals"], 8);
    if (g_bp.equals.size () != (size_t)size) throw Error { "equals must have as many bytes as size" };
  }
  else if (q.contains ("changes_by"))
  {
    g_bp.when      = 2;
    g_bp.threshold = q ["changes_by"];
    g_bp.type      = q.value ("type", "u32");
    std::vector <BYTE> b;
    bp_read (b);
    g_bp.start_value = bp_number (b, g_bp.type);
  }

  const int slot = bp_free_slot (game_threads ());
  if (slot < 0) throw Error { "All four debug registers are in use in some thread of the game" };
  g_bp.slot = slot;

  if (! g_bp_handler) g_bp_handler = AddVectoredExceptionHandler (1, bp_handler);
  if (! g_bp_handler) throw Error { "Could not install an exception handler" };

  g_bp.deadline = GetTickCount64 () + (ULONGLONG)(seconds * 1000);
  bp_state (g_bp.when ? "waiting" : "arming");
  DWORD tid = 0;
  g_bp.thread = CreateThread (nullptr, 0, bp_run, nullptr, CREATE_SUSPENDED, &tid);
  if (! g_bp.thread) throw Error { "Could not start the breakpoint's thread" };
  g_bp_tid = tid;
  ResumeThread (g_bp.thread);

  json r = { { "started", true }, { "address", address_text (address) }, { "slot", slot }, { "state", g_bp.when ? "waiting" : "arming" } };
  if (g_bp.when == 2) r ["start_value"] = g_bp.start_value;
  return r;
}
