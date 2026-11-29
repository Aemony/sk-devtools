// Logs the first calls in full, then how many there are per second.
// Copy this and edit it for your own probe.

static volatile LONG g_logged;

void probe_on_start (void)
{
}

ProbeAction probe_on_enter (ProbeCall& call)
{
  if (g_logged < 20 && InterlockedIncrement (&g_logged) <= 20)
  {
#ifdef _WIN64
    probe_log ("enter (%llx, %llx, %llx, %llx) from %s",
                 (uint64_t)call.arg (0), (uint64_t)call.arg (1), (uint64_t)call.arg (2), (uint64_t)call.arg (3),
                 probe_where (call.caller).c_str ());
#else
    probe_log ("enter ecx=%x edx=%x stack (%x, %x, %x) from %s", call.ecx (), call.edx (),
                 call.arg (0), call.arg (1), call.arg (2), probe_where (call.caller).c_str ());
#endif
  }

  return PROBE_CALL;
}

void probe_on_leave (ProbeCall& call)
{
  if (g_logged < 20)
    probe_log ("leave result=%llx", (uint64_t)call.result ());
}

void probe_every_second (long calls)
{
  probe_log ("%ld calls/s", calls);
}
