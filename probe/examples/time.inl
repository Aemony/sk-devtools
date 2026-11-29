// Measures how long each call takes. Build with -Leave.

static volatile LONG64 g_ticks;

void probe_on_start (void)
{
}

ProbeAction probe_on_enter (ProbeCall& call)
{
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  *call.user = now.QuadPart;
  return PROBE_CALL;
}

void probe_on_leave (ProbeCall& call)
{
  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  InterlockedAdd64 (&g_ticks, now.QuadPart - (LONG64)*call.user);
}

void probe_every_second (long calls)
{
  LARGE_INTEGER freq;
  QueryPerformanceFrequency (&freq);

  const LONG64 ticks = InterlockedExchange64 (&g_ticks, 0);
  probe_log ("%ld calls/s, %.3f ms on average", calls, calls ? ticks * 1000.0 / freq.QuadPart / calls : 0.0);
}
