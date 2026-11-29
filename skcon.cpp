// Special K console bridge (debugging aid).
//
// Loaded by SK as a plug-in, or into a running game by attach.cpp. Polls <SK config path>/skcon.in.txt, runs each
// line through SK's command processor and appends the results to
// skcon.out.txt, ending every batch with "--end--". Lines of the form
// "!info <name>" are handled by the bridge and only look the name up.
//
// The structs below mirror include/SpecialK/command.h. They only match RELEASE
// builds of SK (std::string layout differs in Debug) and must be updated if the
// virtual function order or SK_ICommandResult changes there.

#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include <fstream>
#include <string>

struct Result;

struct Var
{
  virtual ~Var () = 0;
  virtual int   getType         (void)                     const = 0;
  virtual void  getValueString  (char* out, unsigned* len) const = 0;
  virtual void* getValuePointer (void)                     const = 0;
};

struct Cmd
{
  virtual Result      execute (const char*) = 0;
  virtual ~Cmd () = 0;
  virtual const char* getHelp (void) = 0;
};

struct Result
{
  const Var*  var;
  const Cmd*  cmd;
  std::string word, args, result;
  int         status;
};

struct Proc
{
  virtual ~Proc () = 0;
  virtual Cmd*       FindCommand        (const char*)       = 0;
  virtual const Cmd* AddCommand         (const char*, Cmd*) = 0;
  virtual bool       RemoveCommand      (const char*)       = 0;
  virtual const Var* FindVariable       (const char*)       = 0;
  virtual const Var* AddVariable        (const char*, Var*) = 0;
  virtual bool       RemoveVariable     (const char*)       = 0;
  virtual Result     ProcessCommandLine (const char*)       = 0;
};

static Proc*         g_proc;
static std::wstring  g_dir;
static SRWLOCK       g_lock = SRWLOCK_INIT;
static volatile LONG g_stop;

// Looks a name up WITHOUT running it (a bare command name would execute).
static void info (const char* name, FILE* out)
{
  static const char* types [] = { "Float", "Double", "Boolean", "Byte", "Short",
                                  "Int", "LongInt", "String" };

  fprintf (out, "> !info %s\n", name);

  if (Cmd* cmd = g_proc->FindCommand (name))
    fprintf (out, "  command help=\"%s\"\n", cmd->getHelp ());

  else if (const Var* var = g_proc->FindVariable (name))
  {
    const int type = var->getType ();
    Result    r    = g_proc->ProcessCommandLine (name); // No args -> read only

    fprintf (out, "  variable type=%s value=\"%s\"\n",
               type >= 0 && type < 8 ? types [type] : "?", r.result.c_str ());
  }

  else
    fprintf (out, "  not registered\n");
}

static void run (const char* line, FILE* out)
{
  if (strncmp (line, "!info ", 6) == 0)
    return info (line + 6, out);

  Result r = g_proc->ProcessCommandLine (line);

  fprintf (out, "> %s\n  status=%d kind=%s result=\"%s\"\n", line, r.status,
             r.var ? "var" : (r.cmd ? "cmd" : "-"), r.result.c_str ());
}

// No C++ objects in here, so that SEH is usable (mem can fault).
static void run_guarded (const char* line, FILE* out)
{
  __try                                { run (line, out); }
  __except (EXCEPTION_EXECUTE_HANDLER) { fprintf (out, "> %s\n  EXCEPTION %08lX\n",
                                                    line, GetExceptionCode ()); }
}

static DWORD WINAPI worker (void*)
{
  const std::wstring in   = g_dir + L"/skcon.in.txt",
                     busy = g_dir + L"/skcon.busy.txt",
                     path = g_dir + L"/skcon.out.txt";

  while (! g_stop)
  {
    Sleep (200);

    // Open the output first, so a batch is never consumed without a reply
    if (GetFileAttributesW (in.c_str ()) == INVALID_FILE_ATTRIBUTES)
      continue;

    FILE* out = _wfopen (path.c_str (), L"a");
    if (! out)
      continue;

    if (MoveFileExW (in.c_str (), busy.c_str (), MOVEFILE_REPLACE_EXISTING))
    {
      {
        std::ifstream batch (busy.c_str ());

        for (std::string line; std::getline (batch, line);)
        {
          if (! line.empty () && line.back () == '\r') line.pop_back ();
          if (  line.empty ()) continue;

          AcquireSRWLockExclusive (&g_lock);
          if (! g_stop) run_guarded (line.c_str (), out);
          ReleaseSRWLockExclusive (&g_lock);
          fflush (out);
        }
      }

      fputs ("--end--\n", out);
      DeleteFileW (busy.c_str ());
    }

    fclose (out);
  }

  return 0;
}

enum { ATTACH_OK = 1, ATTACH_ALREADY, ATTACH_ENUM_FAILED, ATTACH_START_FAILED,
       ATTACH_NO_SK, ATTACH_MULTIPLE_SK };

// One bridge per process, also when two copies of this DLL are loaded. Returns
// a handle to keep open while the bridge runs, or null if one is running.
static HANDLE claim_process (void)
{
  wchar_t name [64];
  swprintf_s (name, L"Local\\skcon-%lu", GetCurrentProcessId ());

  HANDLE mutex = CreateMutexW (nullptr, FALSE, name);

  if (mutex && GetLastError () == ERROR_ALREADY_EXISTS)
  {
    CloseHandle (mutex);
    mutex = nullptr;
  }

  return mutex;
}

static bool start (HMODULE hSpecialK)
{
  auto get_proc = (Proc*          (__stdcall*)(void))GetProcAddress (hSpecialK, "SK_GetCommandProcessor");
  auto get_path = (const wchar_t* (__stdcall*)(void))GetProcAddress (hSpecialK, "SK_GetConfigPath");

  if (! get_proc || ! get_path)
    return false;

  const wchar_t* path = get_path ();

  g_proc = get_proc ();
  g_dir  = path ? path : L"";

  if (! g_proc || g_dir.empty ())
    return false;

  // SK frees plug-ins on shutdown; stay mapped while the worker may be running
  HMODULE pin;
  GetModuleHandleExW (GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                        (LPCWSTR)&worker, &pin);

  HANDLE thread = CreateThread (nullptr, 0, worker, nullptr, 0, nullptr);
  if (! thread)
    return false;

  CloseHandle (thread);
  return true;
}

// Called by SK when loaded through [Import.*]
extern "C" BOOL WINAPI SKPlugIn_Init (HMODULE hSpecialK)
{
#pragma comment(linker, "/EXPORT:" "SKPlugIn_Init" "=" __FUNCDNAME__)
  HANDLE claim = claim_process ();
  if (! claim)
    return FALSE;

  if (start (hSpecialK))
    return TRUE;

  CloseHandle (claim); // So that a later attempt is possible
  return FALSE;
}

// Called by the attacher on a remote thread. The argument is a buffer of 1024
// wchar_t that receives SK's config path.
extern "C" DWORD WINAPI SKCon_Attach (LPVOID out)
{
#pragma comment(linker, "/EXPORT:" "SKCon_Attach" "=" __FUNCDNAME__)
  static HMODULE mods [4096];
  DWORD          bytes = 0;

  if (! K32EnumProcessModules (GetCurrentProcess (), mods, sizeof (mods), &bytes) ||
        bytes > sizeof (mods))
    return ATTACH_ENUM_FAILED;

  HMODULE sk = nullptr;

  for (DWORD i = 0; i < bytes / sizeof (HMODULE); ++i)
  {
    if (GetProcAddress (mods [i], "SK_GetCommandProcessor") &&
        GetProcAddress (mods [i], "SK_GetConfigPath"))
    {
      if (sk)
        return ATTACH_MULTIPLE_SK; // No way to tell which one is active

      sk = mods [i];
    }
  }

  if (! sk)
    return ATTACH_NO_SK;

  HANDLE claim = claim_process ();
  if (! claim)
    return ATTACH_ALREADY;

  // SK does not know about us and will not call SKPlugIn_Shutdown, so it must
  // not be unmapped while the worker can still call into it.
  HMODULE pin;
  if (! GetModuleHandleExW (GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                              (LPCWSTR)sk, &pin) || ! start (sk))
  {
    CloseHandle (claim); // So that a later attempt is possible
    return ATTACH_START_FAILED;
  }

  if (out)
    wcsncpy_s ((wchar_t*)out, 1024, g_dir.c_str (), _TRUNCATE);

  return ATTACH_OK;
}

extern "C" BOOL WINAPI SKPlugIn_Shutdown (LPVOID)
{
#pragma comment(linker, "/EXPORT:" "SKPlugIn_Shutdown" "=" __FUNCDNAME__)
  InterlockedExchange (&g_stop, 1);

  // Let a running command finish. Bounded, because at process exit the worker
  // may already have been killed while holding the lock.
  for (int i = 0; i < 25; ++i)
  {
    if (TryAcquireSRWLockExclusive (&g_lock))
    {
      ReleaseSRWLockExclusive (&g_lock);
      break;
    }
    Sleep (10);
  }

  return TRUE;
}
