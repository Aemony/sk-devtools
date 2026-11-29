// Loads the skcon bridge, or a probe, into a game that is already running with Special K.
//
//   skcon-attach64.exe <pid or exe name> [probe DLL]
//
// With a DLL, loads that probe (see docs/probes.md) instead of the bridge.
//
// Debugging aid for single-player games: it uses a remote thread, which
// anti-cheat software treats as an attack.

#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN64
static const wchar_t* DLL_NAME = L"skcon64.dll";
#else
static const wchar_t* DLL_NAME = L"skcon32.dll";
#endif

static const SIZE_T BUF_BYTES = 1024 * sizeof (wchar_t);

static DWORD find_pid (const wchar_t* arg)
{
  wchar_t* end = nullptr;
  DWORD    pid = wcstoul (arg, &end, 10);
  if (*end == L'\0') return pid;

  HANDLE          snap  = CreateToolhelp32Snapshot (TH32CS_SNAPPROCESS, 0);
  PROCESSENTRY32W entry = { sizeof (entry) };
  int             hits  = 0;

  if (Process32FirstW (snap, &entry)) do
  {
    if (_wcsicmp (entry.szExeFile, arg) == 0) { pid = entry.th32ProcessID; ++hits; }
  } while (Process32NextW (snap, &entry));

  CloseHandle (snap);

  if (hits > 1) wprintf (L"%d processes are named %s; pass a process id instead.\n", hits, arg);
  if (hits < 1) wprintf (L"No process is named %s.\n", arg);

  return hits == 1 ? pid : 0;
}

static BYTE* remote_base (DWORD pid, const wchar_t* path)
{
  HANDLE         snap  = CreateToolhelp32Snapshot (TH32CS_SNAPMODULE, pid);
  MODULEENTRY32W entry = { sizeof (entry) };
  BYTE*          base  = nullptr;

  if (snap == INVALID_HANDLE_VALUE) return nullptr;

  if (Module32FirstW (snap, &entry)) do
  {
    if (_wcsicmp (entry.szExePath, path) == 0) { base = entry.modBaseAddr; break; }
  } while (Module32NextW (snap, &entry));

  CloseHandle (snap);
  return base;
}

// False if the thread could not be created or did not finish
static bool remote_call (HANDLE process, void* function, void* arg, DWORD* result)
{
  HANDLE thread = CreateRemoteThread (process, nullptr, 0, (LPTHREAD_START_ROUTINE)function, arg, 0, nullptr);
  if (! thread) return false;

  const bool done = WaitForSingleObject (thread, 10000) == WAIT_OBJECT_0;
  if (done) GetExitCodeThread (thread, result);

  CloseHandle (thread);
  return done;
}

int wmain (int argc, wchar_t** argv)
{
  if (argc < 2 || argc > 3)
  {
    wprintf (L"Usage: %s <pid or exe name> [probe DLL]\n", argv [0]);
    return 1;
  }

  const DWORD pid = find_pid (argv [1]);
  if (! pid) return 1;

  wchar_t dll [MAX_PATH] = { };

  if (argc == 3)
  {
    GetFullPathNameW (argv [2], MAX_PATH, dll, nullptr);
    if (GetFileAttributesW (dll) == INVALID_FILE_ATTRIBUTES)
    {
      wprintf (L"%s does not exist.\n", dll);
      return 1;
    }
  }
  else
  {
    GetModuleFileNameW (nullptr, dll, MAX_PATH);
    wchar_t* slash = wcsrchr (dll, L'\\');
    if (! slash || wcscpy_s (slash + 1, MAX_PATH - (slash + 1 - dll), DLL_NAME) != 0 ||
        GetFileAttributesW (dll) == INVALID_FILE_ATTRIBUTES)
    {
      wprintf (L"%s must be next to this program.\n", DLL_NAME);
      return 1;
    }
  }

  HANDLE process = OpenProcess (PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
  if (! process)
  {
    wprintf (L"Cannot open process %lu (error %lu). If the game runs as administrator, so must this.\n",
               pid, GetLastError ());
    return 2;
  }

  BOOL self_wow = FALSE, game_wow = FALSE;
  IsWow64Process (GetCurrentProcess (), &self_wow);
  IsWow64Process (process,              &game_wow);
  if (self_wow != game_wow)
  {
    wprintf (L"The game is %s; use skcon-attach%s.exe.\n", game_wow ? L"32-bit" : L"64-bit",
                                                            game_wow ? L"32" : L"64");
    return 1;
  }

  // Doubles as the DLL path argument, and the buffer for the config path
  void* buffer = VirtualAllocEx (process, nullptr, BUF_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (! buffer || ! WriteProcessMemory (process, buffer, dll, (wcslen (dll) + 1) * sizeof (wchar_t), nullptr))
  {
    wprintf (L"Cannot write to the game (error %lu).\n", GetLastError ());
    return 2;
  }

  DWORD result = 0;

  if (! remote_call (process, (void*)GetProcAddress (GetModuleHandleW (L"kernel32"), "LoadLibraryW"), buffer, &result))
  {
    wprintf (L"The loader thread failed or timed out.\n");
    return 2;
  }

  BYTE*   base  = remote_base (pid, dll);
  HMODULE local = LoadLibraryExW (dll, nullptr, DONT_RESOLVE_DLL_REFERENCES);
  BYTE*   entry = local ? (BYTE*)GetProcAddress (local, "SKCon_Attach") : nullptr;

  if (! base || ! entry)
  {
    wprintf (L"The game did not load %s.\n", dll);
    return 2;
  }

  if (! remote_call (process, base + (entry - (BYTE*)local), buffer, &result))
  {
    wprintf (L"The attach thread failed or timed out.\n");
    return 2;
  }

  wchar_t config [1024] = { };

  // Must match the enum in common.h
  switch (result)
  {
    case 1:
      ReadProcessMemory (process, buffer, config, sizeof (config) - sizeof (wchar_t), nullptr);
      wprintf (L"Attached. Config folder (-Dir):\n%s\n", config);
      break;
    case 2:  wprintf (L"It is already running in this game.\n");                             break;
    case 3:  wprintf (L"Could not list the game's modules.\n");                                      break;
    case 4:  wprintf (L"Special K was found, but it could not start (still starting up?).\n"); break;
    case 5:  wprintf (L"Special K is not loaded in this game.\n");                                   break;
    case 6:  wprintf (L"More than one Special K DLL is loaded; cannot tell which is active.\n");      break;
    case 7:  wprintf (L"The probe is for another Special K build, or the function has changed.\n");     break;
    case 8:  wprintf (L"The function is already hooked.\n");                                          break;
    case 9:  wprintf (L"This game uses hardware shadow stacks; build the probe without -Leave.\n");     break;
    default: wprintf (L"Unexpected result %lu.\n", result);                                          break;
  }

  VirtualFreeEx (process, buffer, 0, MEM_RELEASE);
  return result == 1 ? 0 : 10 + (int)result;
}
