// What a probe's callbacks can use. See docs/probes.md.
#pragma once

#include <windows.h>
#include <stdint.h>
#include <intrin.h>
#include <string>

#ifdef _WIN64
struct Regs
{
  __m128    xmm [6];
  uintptr_t r11, r10, r9, r8, rdx, rcx, rax;
  uintptr_t ret;                             // Return address, then the stack
};
#else
struct Regs
{
  uintptr_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
  uintptr_t ret;                             // Return address, then the stack
};
#endif

enum ProbeAction
{
  PROBE_CALL = 0, // Go on to Special K's function
  PROBE_SKIP = 1  // Return to the caller without running it
};

struct ProbeCall
{
  Regs*     regs;
  uintptr_t caller;  // Return address
  uint64_t* user;    // Yours; the same storage in on_enter and on_leave of one call

  // Integer or pointer argument (on_enter only; can be written)
#ifdef _WIN64
  // Counts every parameter, "this" is 0
  uintptr_t& arg (int i)
  {
    switch (i)
    {
      case 0:  return regs->rcx;
      case 1:  return regs->rdx;
      case 2:  return regs->r8;
      case 3:  return regs->r9;
      default: return (&regs->ret) [1 + i];
    }
  }

  // Float or double argument 0-3, by the same position
  float&  arg_float  (int i) { return *(float  *)&regs->xmm [i]; }
  double& arg_double (int i) { return *(double *)&regs->xmm [i]; }

  // Return value: on_leave, or on_enter when skipping
  uintptr_t& result        (void) { return regs->rax; }
  float&     result_float  (void) { return *(float  *)&regs->xmm [0]; }
  double&    result_double (void) { return *(double *)&regs->xmm [0]; }
#else
  // Stack arguments only, not counting "this" (thiscall) or the first two
  // (fastcall); LTCG may also move arguments to registers.
  uintptr_t& arg    (int i)  { return (&regs->ret) [1 + i]; }
  uintptr_t& ecx    (void)   { return regs->ecx; }
  uintptr_t& edx    (void)   { return regs->edx; }
  uintptr_t& result (void)   { return regs->eax; } // Not float or double
#endif
};

extern HMODULE      g_probe_sk;     // Special K
extern std::wstring g_probe_dir;    // Special K's config folder

// Writes a line to the probe's log. Cheap and safe in callbacks: it never
// blocks, and drops lines (counting them) if the buffer is full.
void probe_log (const char* format, ...);

// "dxgi.dll+1234" for an address
std::string probe_where (uintptr_t address);

// Something inside Special K, by RVA from target.h
template <typename T> T* sk_at (uint32_t rva) { return (T*)((BYTE*)g_probe_sk + rva); }
