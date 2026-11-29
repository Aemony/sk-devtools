// Tests the stubs and dispatchers without Special K, by calling probe_enter
// directly. Built for both architectures, with and without leave callbacks, by
// run.cmd.

#include "../probe.cpp"

#include <math.h>
#include <stdexcept>

static int  g_enters, g_leaves, g_failed;
static bool g_skip;

void probe_on_start (void) { }

ProbeAction probe_on_enter (ProbeCall& call)
{
  ++g_enters;
  *call.user = 0x1234567890abcdefULL;
  SetLastError (99); // Must not leak out

  if (g_skip)
  {
    call.result () = 777;
    return PROBE_SKIP;
  }
  return PROBE_CALL;
}

void probe_on_leave (ProbeCall& call)
{
  ++g_leaves;
  if (*call.user != 0x1234567890abcdefULL) { printf ("FAIL user storage\n"); ++g_failed; }
}

void probe_every_second (long) { }

static void check (const char* name, bool ok, int enters)
{
  const int leaves = PROBE_LEAVE && ! g_skip ? enters : 0;

  if (! ok || g_enters != enters || g_leaves != leaves || GetLastError () != 42)
  {
    printf ("FAIL %s ok=%d enters=%d/%d leaves=%d/%d lasterror=%lu\n", name, ok, g_enters, enters,
              g_leaves, leaves, GetLastError ());
    ++g_failed;
  }
  g_enters = g_leaves = 0;
}

template <typename F> static F hooked (F original)
{
  g_probe_original = (void*)original;
  SetLastError (42);

  // Opaque: /EHsc assumes that an extern "C" function never throws
  void* volatile enter = (void*)&probe_enter;
  return (F)enter;
}

__declspec(noinline) static int many (int a, int b, int c, int d, int e, int f, int g, int h)
{ return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8; }

__declspec(noinline) static double floats (float a, double b, float c, double d, double e, float f)
{ return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6; }

__declspec(noinline) static float single (float a, int b) { return a * b; }

__declspec(noinline) static long long wide (long long a, int b) { return a * b; }

struct Big { int v [10]; };
__declspec(noinline) static Big big (int a, Big b) { b.v [9] += a; return b; }

__declspec(noinline) static int __stdcall std_call (int a, int b, int c, int d, int e)
{ return a + b * 10 + c * 100 + d * 1000 + e * 10000; }

static int (*g_recurse)(int);
__declspec(noinline) static int recurse (int n) { return n <= 0 ? 0 : n + g_recurse (n - 1); }

__declspec(noinline) static int thrower (int n)
{
  if (n == 0) throw std::runtime_error ("x");
  return n;
}

struct Obj
{
  int base;
  __declspec(noinline) int method (int a, int b, int c, int d) { return base + a + b * 2 + c * 3 + d * 4; }
};

int main (void)
{
  setvbuf (stdout, nullptr, _IONBF, 0);

  for (int i = 0; i < 10000; ++i)
  {
    check ("8 args", hooked (many)(1, 2, 3, 4, 5, 6, 7, 8) == many (1, 2, 3, 4, 5, 6, 7, 8), 1);
    check ("floats", fabs (hooked (floats)(1, 2, 3, 4, 5, 6) - 91.0) < 1e-9, 1);
    check ("single", hooked (single)(1.5f, 4) == 6.0f, 1);
    check ("64-bit result", hooked (wide)(0x100000000LL, 3) == 0x300000000LL, 1);

    Big in = { { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 } };
    Big out = hooked (big)(5, in);
    check ("struct", out.v [9] == 15 && out.v [0] == 1, 1);

    check ("stdcall", hooked (std_call)(1, 2, 3, 4, 5) == 54321, 1);

    g_recurse = hooked (recurse);
    check ("recursion", g_recurse (20) == 210, 21);

    Obj  obj = { 100 };
    auto mem = &Obj::method;
    void* fn;
    memcpy (&fn, &mem, sizeof (fn));
    g_probe_original = fn;
    void* enter = (void*)&probe_enter;
    memcpy (&mem, &enter, sizeof (enter));
    SetLastError (42);
    check ("thiscall", (obj.*mem)(1, 2, 3, 4) == 130, 1);
  }

  // Deeper than the number of tracked frames: the rest run without leave callbacks
  g_recurse = hooked (recurse);
  const bool deep_ok = g_recurse (200) == 20100;
  printf ("deep recursion ok=%d enters=%d leaves=%d\n", deep_ok, g_enters, g_leaves);
  if (! deep_ok || g_enters != 201 || (PROBE_LEAVE && g_leaves != MAX_FRAMES)) ++g_failed;
  g_enters = g_leaves = 0;

#if ! PROBE_LEAVE || ! defined(_WIN64) // See the docs: x64 cannot unwind through a leave stub
  for (int i = 0; i < 1000; ++i)
  {
    bool caught = false;
    auto f = hooked (thrower);
    try { f (0); } catch (const std::runtime_error&) { caught = true; }
    const bool later = f (7) == 7;
    if (! caught || ! later || g_enters != 2 || (PROBE_LEAVE && g_leaves != 1))
    {
      printf ("FAIL exception caught=%d later=%d enters=%d leaves=%d\n", caught, later, g_enters, g_leaves);
      ++g_failed;
    }
    g_enters = g_leaves = 0;
  }
#endif

  g_skip = true;
  check ("skip", hooked (std_call)(1, 2, 3, 4, 5) == 777, 1);

  printf ("%s, %d-bit, leave=%d: %d failures\n", g_failed ? "FAILED" : "passed", (int)sizeof (void*) * 8,
            PROBE_LEAVE, g_failed);
  return g_failed ? 1 : 0;
}
