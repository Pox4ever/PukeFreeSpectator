// Stands in for Virtual Desktop's LibOVR (built as VirtualDesktop.LibOVRRT64_1.dll) with real swap chains: two chains
// (one per eye) of three 512x512 images. Image i of chain c is a solid colour: left eye red 50+60*i, right eye blue
// 50+60*i. Committing moves the current index on, as LibOVR does. For test_capture_driver.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
using Microsoft::WRL::ComPtr;

struct Chain {
    ComPtr<ID3D11Texture2D> images[3];
    int current = 0;
};
static ComPtr<ID3D11Device> g_device;
static Chain g_chains[2];

extern "C" {
__declspec(dllexport) volatile long g_frames = 0;  // frames that reached "LibOVR"
__declspec(dllexport) void* FakeCreateChains() {
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_device, nullptr, nullptr);
    ComPtr<ID3D11DeviceContext> ctx;
    g_device->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 512;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 3; ++i) {
            g_device->CreateTexture2D(&d, nullptr, &g_chains[c].images[i]);
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11RenderTargetView> rtv;
            g_device->CreateRenderTargetView(g_chains[c].images[i].Get(), &rd, &rtv);
            const float v = (50 + 60 * i) / 255.0f;
            const float colour[4] = {c == 0 ? v : 0.0f, 0.0f, c == 1 ? v : 0.0f, 1.0f};
            ctx->ClearRenderTargetView(rtv.Get(), colour);
        }
    ctx->Flush();
    return g_chains;
}
__declspec(dllexport) void FakeCommit() {
    for (auto& c : g_chains) c.current = (c.current + 1) % 3;
}
__declspec(dllexport) int __cdecl ovr_GetTextureSwapChainLength(void*, void*, int* out) {
    *out = 3;
    return 0;
}
__declspec(dllexport) int __cdecl ovr_GetTextureSwapChainCurrentIndex(void*, void* chain, int* out) {
    *out = static_cast<Chain*>(chain)->current;
    return 0;
}
__declspec(dllexport) int __cdecl ovr_GetTextureSwapChainBufferDX(void*, void* chain, int index, IID iid, void** out) {
    if (index < 0 || index > 2) return -1;
    return SUCCEEDED(static_cast<Chain*>(chain)->images[index]->QueryInterface(iid, out)) ? 0 : -1;
}
__declspec(dllexport) int __cdecl ovr_EndFrame(void*, long long, const void*, const void* const*, unsigned) {
    InterlockedIncrement(&g_frames);
    return 7;  // a value the pass-through must hand back unchanged
}
__declspec(dllexport) int __cdecl ovr_SubmitFrame2(void*, long long, const void*, const void* const*, unsigned) {
    InterlockedIncrement(&g_frames);
    return 7;
}
}
