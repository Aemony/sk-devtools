// A small D3D11 "game" for test.py. Runs until closed, or for two minutes.
#include <windows.h>
#include <d3d11.h>

#pragma comment(lib, "d3d11")
#pragma comment(lib, "user32")

static LRESULT CALLBACK proc (HWND h, UINT m, WPARAM w, LPARAM l)
{
  if (m == WM_DESTROY) PostQuitMessage (0);
  return DefWindowProcW (h, m, w, l);
}

int WINAPI wWinMain (HINSTANCE instance, HINSTANCE, LPWSTR, int)
{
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

  for (const ULONGLONG end = GetTickCount64 () + 120000; GetTickCount64 () < end;)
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
  }

  return 0;
}
