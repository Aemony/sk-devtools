// Writing code while the game runs, and stubs for sk_patch. Part of bridge.cpp.
//
// Code that may be running is written while every other thread of the game is paused, and only when none of them is
// inside the bytes being replaced (after their first byte): it would go on with half of an old and half of a new
// instruction otherwise. Nothing is allocated while threads are paused, as one of them may hold the heap's lock.
//
// A stub is code that a patched site jumps to. Stubs live in blocks of memory that the bridge allocates within 2 GB of
// the site (64-bit), so that a 5-byte jump reaches them. A stub is never freed, also not when the patch is undone: a
// thread may still be in it, or in a call it made. The blocks end with the process.

// Threads of the game, without the bridge's own (this one, the guard, the breakpoint's)
static DWORD g_bp_tid; // breakpoint.inl

static std::vector <DWORD> game_threads (void)
{
  std::vector <DWORD> list;
  HANDLE        snap = CreateToolhelp32Snapshot (TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 e    = { sizeof (e) };
  if (snap == INVALID_HANDLE_VALUE) return list;
  if (Thread32First (snap, &e))
    do
      if (e.th32OwnerProcessID == GetCurrentProcessId () && e.th32ThreadID != GetCurrentThreadId () &&
          e.th32ThreadID != g_guard_tid && e.th32ThreadID != g_bp_tid && e.th32ThreadID != g_worker_tid)
        list.push_back (e.th32ThreadID);
    while (Thread32Next (snap, &e));
  CloseHandle (snap);
  return list;
}

static uintptr_t ip_of (const CONTEXT& c)
{
#ifdef _WIN64
  return (uintptr_t)c.Rip;
#else
  return (uintptr_t)c.Eip;
#endif
}

static bool write_code (uintptr_t address, const std::vector <BYTE>& bytes, std::string* why)
{
  std::vector <HANDLE> threads;
  for (DWORD tid : game_threads ())
    if (HANDLE t = OpenThread (THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid))
      threads.push_back (t);
  std::vector <char> paused (threads.size (), 0);

  bool written = false, inside = true;
  for (int attempt = 0; attempt < 200 && inside; ++attempt)
  {
    inside = false;
    for (size_t i = 0; i < threads.size (); ++i) paused [i] = SuspendThread (threads [i]) != (DWORD)-1;
    for (size_t i = 0; i < threads.size () && ! inside; ++i)
    {
      if (! paused [i]) continue;
      alignas (16) CONTEXT c = { };
      c.ContextFlags = CONTEXT_CONTROL;
      const uintptr_t ip = GetThreadContext (threads [i], &c) ? ip_of (c) : 0;
      inside = ip > address && ip < address + bytes.size ();
    }
    if (! inside) written = poke (address, bytes);
    for (size_t i = 0; i < threads.size (); ++i) if (paused [i]) ResumeThread (threads [i]);
    if (inside) Sleep (1);
  }
  for (HANDLE t : threads) CloseHandle (t);

  if (why && inside)   *why = "a thread of the game stayed inside the bytes to be replaced";
  else if (why && ! written) *why = "the memory could not be written";
  return written;
}

// ---- Stubs ----

struct StubBlock { uintptr_t base; size_t size, used; };
static std::vector <StubBlock> g_stub_blocks;

static const size_t STUB_BLOCK = 0x10000, STUB_MOST = 0x4000;

static bool within_2gb (uintptr_t a, uintptr_t b)
{
#ifdef _WIN64
  const unsigned long long d = a > b ? a - b : b - a;
  return d < 0x7FF00000ull;
#else
  (void)a; (void)b;
  return true; // A 32-bit jump reaches everything
#endif
}

static void* alloc_near (uintptr_t near_to)
{
#ifdef _WIN64
  SYSTEM_INFO si;
  GetSystemInfo (&si);
  const uintptr_t gran = si.dwAllocationGranularity, lo = (uintptr_t)si.lpMinimumApplicationAddress,
                  hi = (uintptr_t)si.lpMaximumApplicationAddress;
  const uintptr_t start = near_to & ~(gran - 1);

  // The nearest free region, below and above
  for (int dir = 0; dir < 2; ++dir)
  {
    uintptr_t a = dir ? start + gran : start - gran;
    for (int i = 0; i < 100000 && a > lo && a < hi && within_2gb (a, near_to) && within_2gb (a + STUB_BLOCK, near_to); ++i)
    {
      MEMORY_BASIC_INFORMATION m = { };
      if (! VirtualQuery ((void *)a, &m, sizeof (m))) break;
      if (m.State == MEM_FREE && (uintptr_t)m.BaseAddress + m.RegionSize >= a + STUB_BLOCK)
        if (void* p = VirtualAlloc ((void *)a, STUB_BLOCK, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) return p;
      if (dir) a = ((uintptr_t)m.BaseAddress + m.RegionSize + gran - 1) & ~(gran - 1);
      else
      {
        const uintptr_t below = (m.State == MEM_FREE ? (uintptr_t)m.BaseAddress : (uintptr_t)m.AllocationBase);
        a = (below & ~(gran - 1)) - gran;
        if (below <= gran) break;
      }
    }
  }
  return nullptr;
#else
  (void)near_to;
  return VirtualAlloc (nullptr, STUB_BLOCK, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
#endif
}

// Where a stub of size bytes for near_to would go; allocates a block if none is in reach
static uintptr_t stub_place (uintptr_t near_to, size_t size, StubBlock** block)
{
  size = (size + 15) & ~(size_t)15;
  for (auto& b : g_stub_blocks)
    if (b.used + size <= b.size && within_2gb (b.base, near_to) && within_2gb (b.base + b.size, near_to))
    {
      if (block) *block = &b;
      return b.base + b.used;
    }

  void* p = alloc_near (near_to);
  if (! p) throw Error { "No free memory within 2 GB of " + address_text (near_to) };
  g_stub_blocks.push_back ({ (uintptr_t)p, STUB_BLOCK, 0 });
  if (block) *block = &g_stub_blocks.back ();
  return (uintptr_t)p;
}

static std::vector <BYTE> unhex_long (const std::string& s, size_t most)
{
  if (s.empty () || s.size () % 2 || s.size () > most * 2 || s.find_first_not_of ("0123456789abcdefABCDEF") != std::string::npos)
    throw Error { "Between 1 and " + std::to_string (most) + " bytes, in hexadecimal" };
  std::vector <BYTE> bytes;
  for (size_t i = 0; i < s.size (); i += 2) bytes.push_back ((BYTE)strtoul (s.substr (i, 2).c_str (), nullptr, 16));
  return bytes;
}

// place: { near, size } -> where the stub would go. apply: { site, before, bytes, stub, stub_bytes } writes the stub,
// then the jump at the site
static json op_stub (const json& q)
{
  const std::string action = q.at ("action");

  if (action == "place")
  {
    const size_t size = q.at ("size");
    if (! size || size > STUB_MOST) throw Error { "A stub has 1 to " + std::to_string (STUB_MOST) + " bytes" };
    const uintptr_t near_to = (uintptr_t)strtoull (q.at ("near").get <std::string> ().c_str (), nullptr, 16);
    return { { "address", address_text (stub_place (near_to, size, nullptr)) } };
  }

  if (action == "apply")
  {
    Patch p;
    p.address = (uintptr_t)strtoull (q.at ("site").get <std::string> ().c_str (), nullptr, 16);
    p.before  = unhex_long (q.at ("before"), 64);
    p.last    = unhex_long (q.at ("bytes"), 64);
    p.code    = true;
    const std::vector <BYTE> stub = unhex_long (q.at ("stub_bytes"), STUB_MOST);
    p.stub      = (uintptr_t)strtoull (q.at ("stub").get <std::string> ().c_str (), nullptr, 16);
    p.stub_size = stub.size ();

    if (p.before.size () != p.last.size ()) throw Error { "before and bytes differ in size" };

    std::vector <BYTE> now (p.before.size ());
    if (! peek (p.address, now)) throw Error { "Not readable: " + address_text (p.address) + ". Nothing was written" };
    if (now != p.before)         throw Error { "The code at " + address_text (p.address) + " has changed since it was read. Nothing was written" };

    for (auto& o : g_patches)
      if (p.address < o.address + o.last.size () && o.address < p.address + p.last.size ())
        throw Error { "The site overlaps an earlier write or patch at " + address_text (o.address) + ". Nothing was written" };
    if (g_patches.size () >= 1000) throw Error { "Too many writes" };

    // As much as was asked for with place, which may be more than the stub became
    const size_t room = std::max <size_t> (q.value ("size", (size_t)0), stub.size ());
    if (room > STUB_MOST) throw Error { "A stub has at most " + std::to_string (STUB_MOST) + " bytes" };
    StubBlock* block = nullptr;
    if (stub_place (p.address, room, &block) != p.stub) throw Error { "The stub's place has changed; place it again. Nothing was written" };

    memcpy ((void *)p.stub, stub.data (), stub.size ());
    FlushInstructionCache (GetCurrentProcess (), (void *)p.stub, stub.size ());

    std::string why;
    if (! write_code (p.address, p.last, &why)) throw Error { "Could not write the jump: " + why + ". Nothing was changed" };
    block->used += (room + 15) & ~(size_t)15;
    g_patches.push_back (p);

    std::vector <BYTE> after (p.last.size ());
    peek (p.address, after);
    return { { "site", address_text (p.address) }, { "before", hex (p.before) }, { "after", hex (after) },
             { "stub", address_text (p.stub) }, { "stub_bytes", stub.size () } };
  }

  throw Error { "action must be place or apply" };
}
