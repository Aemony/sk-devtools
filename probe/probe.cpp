// Hooks one Special K function in a running game and calls the callbacks in the
// probe's .inl file. new-probe.ps1 generates target.h and builds this.

#include "probe.h"
#include "../common/common.h"
#include "target.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

HMODULE      g_probe_sk;
std::wstring g_probe_dir;

static volatile LONG g_broken;     // A callback crashed; stay out of the way
static volatile LONG g_inside;     // Threads inside a dispatcher
static volatile LONG g_dropped;
static volatile LONG g_calls;

// ---------------------------------------------------------------- Logging

static const LONG LOG_LINES = 4096, LOG_CHARS = 320; // LOG_LINES: a power of two

struct LogLine { volatile LONG state; char text [LOG_CHARS]; }; // 0 free, 1 writing, 2 ready

static LogLine       g_log [LOG_LINES];
static volatile LONG g_log_next;

void probe_log (const char* format, ...)
{
  LogLine& line = g_log [(ULONG)InterlockedIncrement (&g_log_next) % LOG_LINES];

  if (InterlockedCompareExchange (&line.state, 1, 0) != 0)
  {
    InterlockedIncrement (&g_dropped);
    return;
  }

  SYSTEMTIME now;
  GetLocalTime (&now);

  const int n = _snprintf_s (line.text, _TRUNCATE, "%02u:%02u:%02u.%03u [%5lu] ", now.wHour, now.wMinute,
                               now.wSecond, now.wMilliseconds, GetCurrentThreadId ());
  va_list ap;
  va_start (ap, format);
  _vsnprintf_s (line.text + n, LOG_CHARS - n, _TRUNCATE, format, ap);
  va_end (ap);

  InterlockedExchange (&line.state, 2);
}

static void flush_log (FILE* file)
{
  static ULONG next = 1;
  const  ULONG end  = (ULONG)g_log_next + 1;

  // Every slot, oldest first; one being written now is left for next time
  for (ULONG i = 0; i < (ULONG)LOG_LINES; ++i)
  {
    LogLine& line = g_log [(next + i) % LOG_LINES];

    if (line.state == 2)
    {
      fprintf (file, "%s\n", line.text);
      InterlockedExchange (&line.state, 0);
    }
  }

  next = end;

  if (LONG dropped = InterlockedExchange (&g_dropped, 0))
  {
    fprintf (file, "(%ld lines dropped)\n", dropped);
  }

  fflush (file);
}

std::string probe_where (uintptr_t address)
{
  HMODULE mod = nullptr;
  char    text [MAX_PATH + 32], path [MAX_PATH] = { };

  if (GetModuleHandleExA (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)address, &mod) && GetModuleFileNameA (mod, path, MAX_PATH))
  {
    const char* slash = strrchr (path, '\\');
    sprintf_s (text, "%s+%llx", slash ? slash + 1 : path, (unsigned long long)(address - (uintptr_t)mod));
  }
  else
    sprintf_s (text, "%llx", (unsigned long long)address);

  return text;
}

// -------------------------------------------------------------- Callbacks

#include PROBE_CALLBACKS
// Must define: void probe_on_start (void);
//              ProbeAction probe_on_enter (ProbeCall& call);
//              void probe_on_leave (ProbeCall& call);      (used with -Leave)
//              void probe_every_second (long calls);

static ProbeAction guarded_enter (ProbeCall* call)
{
  __try { return probe_on_enter (*call); }
  __except (EXCEPTION_EXECUTE_HANDLER)
  {
    InterlockedExchange (&g_broken, 1);
    probe_log ("on_enter crashed (%08lx), callbacks are off", GetExceptionCode ());
    return PROBE_CALL;
  }
}

#if PROBE_LEAVE
static void guarded_leave (ProbeCall* call)
{
  __try { probe_on_leave (*call); }
  __except (EXCEPTION_EXECUTE_HANDLER)
  {
    InterlockedExchange (&g_broken, 1);
    probe_log ("on_leave crashed (%08lx), callbacks are off", GetExceptionCode ());
  }
}
#endif

static void guarded_second (long calls)
{
  __try { probe_every_second (calls); }
  __except (EXCEPTION_EXECUTE_HANDLER)
  {
    InterlockedExchange (&g_broken, 1);
    probe_log ("every_second crashed (%08lx), callbacks are off", GetExceptionCode ());
  }
}

static void guarded_start (void)
{
  __try { probe_on_start (); }
  __except (EXCEPTION_EXECUTE_HANDLER)
  {
    InterlockedExchange (&g_broken, 1);
    probe_log ("on_start crashed (%08lx), callbacks are off", GetExceptionCode ());
  }
}

// ------------------------------------------------------------ Dispatching

extern "C" void* g_probe_original = nullptr;
extern "C" void  probe_enter (void);
extern "C" void  probe_leave (void);

// Calls in progress on this thread, for leave callbacks: innermost last
struct Frame { uintptr_t* slot; uintptr_t ret; uint64_t user; };

static const int               MAX_FRAMES = 64;
static __declspec(thread) Frame t_frames [MAX_FRAMES];
static __declspec(thread) int   t_depth;
static __declspec(thread) bool  t_busy; // In a callback; ignore calls it makes itself

extern "C" int __cdecl probe_dispatch_enter (Regs* regs)
{
  const DWORD error = GetLastError ();
  ProbeAction action = PROBE_CALL;

  InterlockedIncrement (&g_inside);

  if (! t_busy && ! g_broken)
  {
    t_busy = true;
    InterlockedIncrement (&g_calls);

    uint64_t   dummy = 0;
    uintptr_t* slot  = &regs->ret;
    Frame*     frame = nullptr;
    uintptr_t  ret   = regs->ret;

#if PROBE_LEAVE
    if (ret == (uintptr_t)&probe_leave)
    {
      // Tail call from the same function: its return is already covered
      for (int i = t_depth - 1; i >= 0; --i)
        if (t_frames [i].slot == slot) { ret = t_frames [i].ret; break; }
    }
    else
    {
      // Drop calls that never returned (an exception, or the like)
      while (t_depth > 0 && t_frames [t_depth - 1].slot <= slot) --t_depth;

      if (t_depth < MAX_FRAMES)
      {
        frame  = &t_frames [t_depth];
        *frame = { slot, ret, 0 };
      }
    }
#endif

    ProbeCall call = { regs, ret, frame ? &frame->user : &dummy };
    action = guarded_enter (&call);

#if PROBE_LEAVE
    if (frame && action == PROBE_CALL)
    {
      ++t_depth;
      *slot = (uintptr_t)&probe_leave;
    }
#endif

    t_busy = false;
  }

  InterlockedDecrement (&g_inside);
  SetLastError (error);
  return action;
}

extern "C" void __cdecl probe_dispatch_leave (Regs* regs)
{
#if PROBE_LEAVE
  const DWORD error = GetLastError ();

  InterlockedIncrement (&g_inside);

  // The returning call is the outermost one at or below this stack position
  // (32-bit functions may have popped their arguments too).
  int index = t_depth - 1;
  while (index > 0 && t_frames [index - 1].slot <= &regs->ret) --index;

  Frame frame = t_frames [index];
  t_depth     = index;
  regs->ret   = frame.ret;

  if (! t_busy && ! g_broken)
  {
    t_busy = true;
    ProbeCall call = { regs, frame.ret, &frame.user };
    guarded_leave (&call);
    t_busy = false;
  }

  InterlockedDecrement (&g_inside);
  SetLastError (error);
#else
  UNREFERENCED_PARAMETER (regs);
#endif
}

#ifndef _WIN64

// pushad builds the integer part of Regs; fxsave keeps x87 and SSE state
extern "C" __declspec(naked) void probe_enter (void)
{
  __asm {
    pushad
    mov  ebp, esp
    sub  esp, 528
    and  esp, -16
    fxsave [esp]
    push ebp
    call probe_dispatch_enter
    add  esp, 4
    test eax, eax
    fxrstor [esp]
    mov  esp, ebp
    popad
    jnz  skip
    jmp  dword ptr [g_probe_original]
  skip:
    ret  PROBE_STACK_BYTES
  }
}

extern "C" __declspec(naked) void probe_leave (void)
{
  __asm {
    lea  esp, [esp-4]
    pushad
    mov  ebp, esp
    sub  esp, 528
    and  esp, -16
    fxsave [esp]
    push ebp
    call probe_dispatch_leave
    add  esp, 4
    fxrstor [esp]
    mov  esp, ebp
    popad
    ret
  }
}

#endif

// ------------------------------------------------------------------- Setup

using CreateHook_pfn = int (__stdcall *)(const wchar_t*, void*, void*, void**);
using Hook_pfn       = int (__stdcall *)(void*);

static CreateHook_pfn g_create;
static Hook_pfn       g_enable, g_disable, g_remove;

static BYTE* target (void) { return (BYTE*)g_probe_sk + PROBE_RVA; }

static DWORD check_target (void)
{
  auto nt = (const IMAGE_NT_HEADERS*)((const BYTE*)g_probe_sk + ((const IMAGE_DOS_HEADER*)g_probe_sk)->e_lfanew);

  if (nt->FileHeader.TimeDateStamp   != PROBE_TIMESTAMP ||
      nt->OptionalHeader.SizeOfImage != PROBE_IMAGE_SIZE)
    return ATTACH_WRONG_BUILD;

  const BYTE* code = target ();

  // jmp rel32, jmp rel8 or jmp [mem]: SK_CreateFuncHook would remove that hook
  if (code [0] == 0xE9 || code [0] == 0xEB || (code [0] == 0xFF && code [1] == 0x25))
    return ATTACH_TARGET_HOOKED;

  // Fewer bytes on 32-bit, where later ones may hold a relocated address
  static const BYTE expected [] = { PROBE_BYTES };
#ifdef _WIN64
  return memcmp (code, expected, 5) == 0 ? ATTACH_OK : ATTACH_WRONG_BUILD;
#else
  return memcmp (code, expected, 2) == 0 ? ATTACH_OK : ATTACH_WRONG_BUILD;
#endif
}

static DWORD WINAPI worker (void*)
{
  const std::wstring stop = g_probe_dir + L"/skprobe." + PROBE_ID_W + L".stop";
  FILE* file = _wfopen ((g_probe_dir + L"/skprobe.log").c_str (), L"a");

  DeleteFileW (stop.c_str ());

  probe_log ("probe %s on %s (sk+%x)", PROBE_ID, PROBE_NAME, PROBE_RVA);
  guarded_start ();

  int status = g_broken ? -1 : g_create (L"sk-devtools probe", target (), (void*)&probe_enter, &g_probe_original);
  if (status == 0)
  {
    status = g_enable (target ());
    if (status != 0) g_remove (target ());
  }

  probe_log (status == 0 ? "hooked" : "hooking FAILED (%d)", status);

  if (status == 0)
  {
    for (int tick = 1; ; ++tick)
    {
      Sleep (100);

      if (tick % 10 == 0)
      {
        if (! g_broken) guarded_second (InterlockedExchange (&g_calls, 0));
        if (file) flush_log (file);

        if (GetFileAttributesW (stop.c_str ()) != INVALID_FILE_ATTRIBUTES || g_broken)
          break;
      }
    }

    // No new calls, then wait for threads on their way to the trampoline
    // before freeing it.
    g_disable (target ());
    do Sleep (500); while (g_inside);
    g_remove  (target ());

    DeleteFileW (stop.c_str ());
    probe_log ("unhooked");
  }

  if (file) { flush_log (file); fclose (file); }
  return 0;
}

// Called by sk-attach on a remote thread. The argument is a buffer of 1024
// wchar_t that receives SK's config path.
extern "C" DWORD WINAPI SKCon_Attach (LPVOID out)
{
#pragma comment(linker, "/EXPORT:" "SKCon_Attach" "=" __FUNCDNAME__)
  static volatile LONG once;

  DWORD result = find_special_k (&g_probe_sk);
  if (result != ATTACH_OK)
    return result;

  result = check_target ();
  if (result != ATTACH_OK)
    return result;

#if PROBE_LEAVE && defined(_WIN64)
  // Changing return addresses crashes a process with hardware shadow stacks
  PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY policy = { };
  if (GetProcessMitigationPolicy (GetCurrentProcess (), ProcessUserShadowStackPolicy, &policy, sizeof (policy)) &&
      policy.EnableUserShadowStack)
    return ATTACH_SHADOW_STACK;
#endif

  auto get_path = (const wchar_t* (__stdcall*)(void))GetProcAddress (g_probe_sk, "SK_GetConfigPath");

  g_create  = (CreateHook_pfn)GetProcAddress (g_probe_sk, "SK_CreateFuncHook");
  g_enable  = (Hook_pfn)      GetProcAddress (g_probe_sk, "SK_EnableHook");
  g_disable = (Hook_pfn)      GetProcAddress (g_probe_sk, "SK_DisableHook");
  g_remove  = (Hook_pfn)      GetProcAddress (g_probe_sk, "SK_RemoveHook");

  const wchar_t* path = get_path ();

  if (! path || ! *path || ! g_create || ! g_enable || ! g_disable || ! g_remove)
    return ATTACH_START_FAILED;

  if (InterlockedExchange (&once, 1))
    return ATTACH_ALREADY;

  g_probe_dir = path;

  if (! pin_module (g_probe_sk) || ! pin_module ((const void*)&worker))
    return ATTACH_START_FAILED;

  HANDLE thread = CreateThread (nullptr, 0, worker, nullptr, 0, nullptr);
  if (! thread)
    return ATTACH_START_FAILED;

  CloseHandle (thread);

  if (out)
    wcsncpy_s ((wchar_t*)out, 1024, path, _TRUNCATE);

  return ATTACH_OK;
}
