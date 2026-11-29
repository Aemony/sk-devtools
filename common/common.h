// Shared by the bridge (console/skcon.cpp) and probes (probe/probe.cpp).
// attach/attach.cpp prints a message for each of these results.
#pragma once

#include <windows.h>
#include <psapi.h>

enum AttachResult : DWORD
{
  ATTACH_OK = 1,
  ATTACH_ALREADY,
  ATTACH_ENUM_FAILED,
  ATTACH_START_FAILED,
  ATTACH_NO_SK,
  ATTACH_MULTIPLE_SK,
  ATTACH_WRONG_BUILD,     // Probes: made for another SK build or function
  ATTACH_TARGET_HOOKED,   // Probes: something already hooks the target
  ATTACH_SHADOW_STACK     // Probes: leave callbacks cannot work in this process
};

// Finds the one Special K DLL in this process
inline DWORD find_special_k (HMODULE* sk)
{
  static HMODULE mods [4096];
  DWORD          bytes = 0;

  *sk = nullptr;

  if (! K32EnumProcessModules (GetCurrentProcess (), mods, sizeof (mods), &bytes) ||
        bytes > sizeof (mods))
    return ATTACH_ENUM_FAILED;

  for (DWORD i = 0; i < bytes / sizeof (HMODULE); ++i)
  {
    if (GetProcAddress (mods [i], "SK_GetCommandProcessor") &&
        GetProcAddress (mods [i], "SK_GetConfigPath"))
    {
      if (*sk)
        return ATTACH_MULTIPLE_SK; // No way to tell which one is active

      *sk = mods [i];
    }
  }

  return *sk ? ATTACH_OK : ATTACH_NO_SK;
}

// Keeps the module containing an address loaded until the process exits
inline bool pin_module (const void* address)
{
  HMODULE pin;
  return GetModuleHandleExW (GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                               (LPCWSTR)address, &pin) != FALSE;
}
