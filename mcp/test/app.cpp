// A small D3D11 "game" for test.py and memory.ps1. Runs until closed, or for ten minutes.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "d3d11")
#pragma comment(lib, "user32")

// For memory.ps1, which reads their addresses from a file
struct Object { int first, second; };

#ifdef OTHER_BUILD // Moves everything that follows
extern "C" volatile int   g_more_data [3000] = { 1 };
__declspec (noinline) int more_code (int a) { for (int i = 0; i < a; ++i) g_more_data [i % 3000] += i * a; return g_more_data [a % 3000]; }
#endif

extern "C"
{
  volatile int                g_state    = 0;
  volatile int                g_counter  = 0;
  volatile float              g_real     = 1.5f;
  volatile double             g_double   = 2.25;
  volatile signed char        g_bytes [4] = { -1, 2, 3, 4 };
  volatile unsigned short     g_array [4] = { 10, 20, 30, 40 };
  volatile unsigned long long g_big      = 0x1122334455667788ull;
  Object                      g_object   = { 1, 4242 };
  Object* volatile            g_pointer  = &g_object;
  Object* volatile*           g_pointer2 = &g_pointer;
  volatile unsigned long long g_patched  = 0;   // Written by a stub of sk_patch
}

__declspec (noinline) int state_is (int n)    { return g_state == n ? g_counter * 3 + 17 : g_counter - n * 5; }
__declspec (noinline) unsigned long long read_big (void) { return g_big; } // Has an instruction prefix in 64-bit code
__declspec (noinline) int state_twice (int n) { return (g_state << 1) ^ (n + 0x1234); }
__declspec (noinline) int never_called (int n) { for (int i = 0; i < n; ++i) g_counter += i * 7; return g_counter; }

// For slow frames: reads a file, then waits, on the window's thread. sk_stacks with slow_ms and sk_files should find it
static volatile int g_slow_left = 0;
__declspec (noinline) void slow_part (void)
{
  static char buffer [65536];
  HANDLE f = CreateFileW (L"skmcptest.dat", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f != INVALID_HANDLE_VALUE)
  {
    DWORD n;
    while (ReadFile (f, buffer, sizeof (buffer), &n, nullptr) && n) g_counter += buffer [n - 1];
    CloseHandle (f);
  }
  Sleep (40);
  g_counter += 1;   // Not a tail call: its frame must stay on the stack during the wait
}

static void write_addresses (const wchar_t* file)
{
  FILE* f = _wfopen (file, L"w");
  if (! f) return;
  auto put = [&](const char* name, const volatile void* p)
  { fprintf (f, "%s=%llx\n", name, (unsigned long long)((const volatile char *)p - (const char *)GetModuleHandleW (nullptr))); };

  put ("state",   &g_state);   put ("counter", &g_counter); put ("real",     &g_real);     put ("dbl",   &g_double);
  put ("bytes",   g_bytes);    put ("array",   g_array);    put ("big",      &g_big);      put ("object", &g_object);
  put ("pointer", &g_pointer); put ("pointer2", &g_pointer2); put ("patched", &g_patched);
  put ("function", (void *)&state_is);
  put ("unused",   (void *)&never_called);
  put ("rex",      (void *)&read_big);
  put ("main",     (void *)&wWinMain);
  put ("slow",     (void *)&slow_part);
  fclose (f);
}

// For the stacks: a thread that works, and two that wait for each other forever
static CRITICAL_SECTION g_locks [2];

static DWORD WINAPI busy (void*)
{
  SetThreadDescription (GetCurrentThread (), L"test busy");
  for (const ULONGLONG end = GetTickCount64 () + 6000; GetTickCount64 () < end;) g_counter += never_called (3) & 1;
  return 0;
}

static DWORD WINAPI deadlock (void* p)
{
  const int n = (int)(INT_PTR)p;
  SetThreadDescription (GetCurrentThread (), n ? L"test lock 1" : L"test lock 0");
  EnterCriticalSection (&g_locks [n]);
  Sleep (300);
  EnterCriticalSection (&g_locks [! n]);
  return 0;
}

// For sk_hooks: a hook of the game's own on a function of Windows, through a relay outside any module, and one in its import table
static BOOL WINAPI my_beep          (UINT) { return TRUE; }
static int  WINAPI my_keyboard_type (int)  { return 4; }

// A short jump, as hooks put at the start of a function: 5 bytes, to a relay within 2 GB
static void put_jump (BYTE* at, const void* to)
{
  const int rel = (int)((const BYTE *)to - (at + 5));
  at [0] = 0xE9;
  memcpy (at + 1, &rel, 4);
}

// The relay, which can reach anywhere
static void put_far_jump (BYTE* at, const void* to)
{
#ifdef _WIN64
  at [0] = 0xFF; at [1] = 0x25; memset (at + 2, 0, 4); memcpy (at + 6, &to, 8); // jmp [rip+0]
#else
  put_jump (at, to);
#endif
}

static BYTE* alloc_near (const BYTE* near_to)
{
#ifdef _WIN64
  for (uintptr_t a = ((uintptr_t)near_to & ~(uintptr_t)0xFFFF) - 0x10000; a > (uintptr_t)near_to - 0x70000000; a -= 0x10000)
    if (void* p = VirtualAlloc ((void *)a, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return (BYTE *)p;
  return nullptr;
#else
  (void)near_to;
  return (BYTE *)VirtualAlloc (nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
#endif
}

static void** import_slot (const char* name)
{
  BYTE* base = (BYTE *)GetModuleHandleW (nullptr);
  auto  nt   = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
  auto& dir  = nt->OptionalHeader.DataDirectory [IMAGE_DIRECTORY_ENTRY_IMPORT];
  for (auto d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; ++d)
  {
    auto names = (IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk);
    auto slots = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
    for (; d->OriginalFirstThunk && names->u1.AddressOfData; ++names, ++slots)
      if (! IMAGE_SNAP_BY_ORDINAL (names->u1.Ordinal) && strcmp ((const char *)((IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData))->Name, name) == 0)
        return (void **)&slots->u1.Function;
  }
  return nullptr;
}

static void plant_hooks (void)
{
  BYTE* target = (BYTE *)GetProcAddress (GetModuleHandleW (L"user32"), "MessageBeep");
  BYTE* relay  = target ? alloc_near (target) : nullptr;
  DWORD old;
  if (relay && VirtualProtect (target, 5, PAGE_EXECUTE_READWRITE, &old))
  {
    put_far_jump (relay, (const void *)&my_beep);
    put_jump (target, relay);
    VirtualProtect (target, 5, old, &old);
    FlushInstructionCache (GetCurrentProcess (), target, 5);
  }
  if (void** slot = import_slot ("GetKeyboardType"))
    if (VirtualProtect (slot, sizeof (void *), PAGE_READWRITE, &old))
    {
      *slot = (void *)&my_keyboard_type;
      VirtualProtect (slot, sizeof (void *), old, &old);
    }
}

// For sk_modules and sk_timeline: a thread that holds Windows' loader lock for a while
static DWORD WINAPI hold_loader_lock (void*)
{
  SetThreadDescription (GetCurrentThread (), L"test loader lock");
  using Lock   = LONG (NTAPI *)(ULONG, ULONG *, ULONG_PTR *);
  using Unlock = LONG (NTAPI *)(ULONG, ULONG_PTR);
  HMODULE   nt     = GetModuleHandleW (L"ntdll");
  auto      lock   = (Lock)  GetProcAddress (nt, "LdrLockLoaderLock");
  auto      unlock = (Unlock)GetProcAddress (nt, "LdrUnlockLoaderLock");
  ULONG_PTR cookie = 0;
  if (lock && unlock && lock (0, nullptr, &cookie) >= 0) { Sleep (3000); unlock (0, cookie); }
  return 0;
}

// For sk_stacks: code made while running, as a JIT compiler (Mono) makes it, with unwind data for Windows (64-bit). It
// calls jit_wait, so a stack walk has to go through it to reach the thread's start
__declspec (noinline) static void jit_wait (void) { for (int i = 0; i < 200; ++i) Sleep (100); }

static DWORD WINAPI jit_thread (void*)
{
  SetThreadDescription (GetCurrentThread (), L"test jit");
  BYTE* code = (BYTE *)VirtualAlloc (nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  if (! code) return 1;
  void* target = (void *)&jit_wait;
#ifdef _WIN64
  // sub rsp, 28h; mov rax, jit_wait; call rax; add rsp, 28h; ret
  const BYTE body [] = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
  memcpy (code, body, sizeof (body));
  memcpy (code + 6, &target, 8);
  // Version 1, prolog of 4 bytes, one code: at 4, a small allocation of 28h; padded to two codes
  const BYTE unwind [] = { 0x01, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00 };
  memcpy (code + 64, unwind, sizeof (unwind));
  static RUNTIME_FUNCTION f = { 0, sizeof (body), 64 };
  RtlAddFunctionTable (&f, 1, (DWORD64)code);
#else
  // push ebp; mov ebp, esp; mov eax, jit_wait; call eax; pop ebp; ret
  const BYTE body [] = { 0x55, 0x8B, 0xEC, 0xB8, 0,0,0,0, 0xFF, 0xD0, 0x5D, 0xC3 };
  memcpy (code, body, sizeof (body));
  memcpy (code + 4, &target, 4);
#endif
  FlushInstructionCache (GetCurrentProcess (), code, 4096);
  ((void (*)(void))code) ();
  return 0;
}

static IDXGISwapChain* g_chain; // For calls that sk_trace should see

static LRESULT CALLBACK proc (HWND h, UINT m, WPARAM w, LPARAM l)
{
  if (m == WM_APP + 10 && g_chain) { g_chain->ResizeBuffers (0, (UINT)w, (UINT)l, DXGI_FORMAT_UNKNOWN, 0); return 0; }
  if (m == WM_APP + 11 && g_chain) // One that works, and one that fails: the swap chain is not waitable
  {
    IDXGISwapChain3* c3 = nullptr;
    if (SUCCEEDED (g_chain->QueryInterface (IID_PPV_ARGS (&c3))) && c3)
    {
      c3->SetColorSpace1 (DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      c3->SetMaximumFrameLatency (2);
      c3->Release ();
    }
    return 0;
  }
  if (m == WM_APP + 1) { g_state = (int)w; return 0; }
  if (m == WM_APP + 2) { Sleep ((DWORD)w); return 0; } // Hung
  if (m == WM_APP + 5) { SetTimer (h, 1, 600, nullptr); return 0; }           // One slow frame, a little later
  if (m == WM_TIMER)   { KillTimer (h, 1); Sleep (300); return 0; }
  if (m == WM_APP + 6) // A menu, until it is cancelled
  {
    HMENU menu = CreatePopupMenu ();
    AppendMenuW (menu, MF_STRING, 1, L"test");
    TrackPopupMenu (menu, 0, 200, 200, 0, h, nullptr);
    DestroyMenu (menu);
    return 0;
  }
  if (m == WM_APP + 3) { CreateThread (nullptr, 0, busy, nullptr, 0, nullptr); return 0; }
  if (m == WM_APP + 4)
  {
    for (auto& x : g_locks) InitializeCriticalSection (&x);
    for (int n = 0; n < 2; ++n) CreateThread (nullptr, 0, deadlock, (void *)(INT_PTR)n, 0, nullptr);
    return 0;
  }
  if (m == WM_APP + 7) { plant_hooks (); return 0; }
  if (m == WM_APP + 8) { LoadLibraryA ("msimg32.dll"); return 0; }
  if (m == WM_APP + 9) { CreateThread (nullptr, 0, hold_loader_lock, nullptr, 0, nullptr); return 0; }
  if (m == WM_APP + 12) { CreateThread (nullptr, 0, jit_thread, nullptr, 0, nullptr); return 0; }
  if (m == WM_APP + 13) { g_slow_left = (int)w; return 0; }   // That many slow frames, every eighth frame
  if (m == WM_DESTROY) PostQuitMessage (0);
  return DefWindowProcW (h, m, w, l);
}

int WINAPI wWinMain (HINSTANCE instance, HINSTANCE, LPWSTR line, int)
{
  if (wcsstr (line, L"--addresses")) { write_addresses (L"other.txt"); return 0; }
  write_addresses (L"skmcptest.txt");

  // 1 MB that slow frames read
  if (FILE* f = _wfopen (L"skmcptest.dat", L"wb")) { static char mb [1 << 20]; mb [0] = 1; fwrite (mb, 1, sizeof (mb), f); fclose (f); }

  WNDCLASSW wc = { };
  wc.lpfnWndProc   = proc;
  wc.hInstance     = instance;
  wc.lpszClassName = L"skmcptest";
  RegisterClassW (&wc);

  HWND hwnd = CreateWindowW (wc.lpszClassName, L"sk-mcp test é", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 800, 600,
                             nullptr, nullptr, instance, nullptr);

  DXGI_SWAP_CHAIN_DESC d = { };
  d.BufferCount       = 2;
  d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.BufferDesc.Width  = 800;
  d.BufferDesc.Height = 600;
  d.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.OutputWindow      = hwnd;
  d.SampleDesc.Count  = 1;
  d.Windowed          = TRUE;
  d.SwapEffect        = DXGI_SWAP_EFFECT_FLIP_DISCARD;

  IDXGISwapChain*      chain   = nullptr;
  ID3D11Device*        device  = nullptr;
  ID3D11DeviceContext* context = nullptr;

  if (FAILED (D3D11CreateDeviceAndSwapChain (nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                             &d, &chain, &device, nullptr, &context)) || ! chain)
    return 2;
  g_chain = chain;

  for (const ULONGLONG end = GetTickCount64 () + 600000; GetTickCount64 () < end;)
  {
    MSG m;
    while (PeekMessageW (&m, nullptr, 0, 0, PM_REMOVE))
    {
      if (m.message == WM_QUIT) return 0;
      DispatchMessageW (&m);
    }

    ID3D11Texture2D*        buffer = nullptr;
    ID3D11RenderTargetView* view   = nullptr;
    const float             color [4] = { .1f, .2f, .4f, 1.f };

    if (SUCCEEDED (chain->GetBuffer (0, IID_PPV_ARGS (&buffer))) &&
        SUCCEEDED (device->CreateRenderTargetView (buffer, nullptr, &view)) && view)
    {
      context->ClearRenderTargetView (view, color);
      view->Release ();
    }
    if (buffer) buffer->Release ();

    chain->Present (0, 0);

    static unsigned frame = 0;
    if (g_slow_left > 0 && ++frame % 8 == 0) { --g_slow_left; slow_part (); }

    // The compiler must not know better than to read it
    g_counter += 1 + (state_is (3) & 1) + (state_twice (2) & 1) + (int)(read_big () & 1);
    if (g_counter == 0x7FFFFFF0) g_counter = never_called (3) + GetKeyboardType (0) + MessageBeep (0);
#ifdef OTHER_BUILD
    g_counter += more_code (5) & 1;
#endif
  }

  return 0;
}
