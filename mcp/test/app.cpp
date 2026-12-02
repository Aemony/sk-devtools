// A small D3D11 "game" for test.py and memory.ps1. Runs until closed, or for ten minutes.
#include <windows.h>
#include <d3d11.h>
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
}

__declspec (noinline) int state_is (int n)    { return g_state == n ? g_counter * 3 + 17 : g_counter - n * 5; }
__declspec (noinline) unsigned long long read_big (void) { return g_big; } // Has an instruction prefix in 64-bit code
__declspec (noinline) int state_twice (int n) { return (g_state << 1) ^ (n + 0x1234); }
__declspec (noinline) int never_called (int n) { for (int i = 0; i < n; ++i) g_counter += i * 7; return g_counter; }

static void write_addresses (const wchar_t* file)
{
  FILE* f = _wfopen (file, L"w");
  if (! f) return;
  auto put = [&](const char* name, const volatile void* p)
  { fprintf (f, "%s=%llx\n", name, (unsigned long long)((const volatile char *)p - (const char *)GetModuleHandleW (nullptr))); };

  put ("state",   &g_state);   put ("counter", &g_counter); put ("real",     &g_real);     put ("dbl",   &g_double);
  put ("bytes",   g_bytes);    put ("array",   g_array);    put ("big",      &g_big);      put ("object", &g_object);
  put ("pointer", &g_pointer); put ("pointer2", &g_pointer2);
  put ("function", (void *)&state_is);
  put ("unused",   (void *)&never_called);
  put ("rex",      (void *)&read_big);
  put ("main",     (void *)&wWinMain);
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

static LRESULT CALLBACK proc (HWND h, UINT m, WPARAM w, LPARAM l)
{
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
  if (m == WM_DESTROY) PostQuitMessage (0);
  return DefWindowProcW (h, m, w, l);
}

int WINAPI wWinMain (HINSTANCE instance, HINSTANCE, LPWSTR line, int)
{
  if (wcsstr (line, L"--addresses")) { write_addresses (L"other.txt"); return 0; }
  write_addresses (L"skmcptest.txt");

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

    // The compiler must not know better than to read it
    g_counter += 1 + (state_is (3) & 1) + (state_twice (2) & 1) + (int)(read_big () & 1);
    if (g_counter == 0x7FFFFFF0) g_counter = never_called (3);
#ifdef OTHER_BUILD
    g_counter += more_code (5) & 1;
#endif
  }

  return 0;
}
