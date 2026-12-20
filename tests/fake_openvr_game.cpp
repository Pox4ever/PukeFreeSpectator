// A minimal real OpenVR game for testing against SteamVR. It renders a world-locked pattern and submits both eyes.
// The left eye is tinted red and the right eye blue, so a capture shows which eye it got.
// Usage: fake_openvr_game [seconds]
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>

#include "../src/viewer/steamvr_source.h"
#include "world_scene.h"

using Microsoft::WRL::ComPtr;

int wmain(int argc, wchar_t** argv) {
    const double seconds = argc > 1 ? _wtof(argv[1]) : 30.0;
    setvbuf(stdout, nullptr, _IONBF, 0);

    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw))) return 1;
    CoTaskMemFree(raw);
    HMODULE api = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR\\bin\\win64\\openvr_api.dll");
    if (!api) {
        puts("could not load openvr_api.dll");
        return 1;
    }
    using InitFn = uint32_t(VR_CALLTYPE*)(vr::EVRInitError*, vr::EVRApplicationType, const char*);
    using ShutdownFn = void(VR_CALLTYPE*)();
    using GetFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);
    auto init = reinterpret_cast<InitFn>(GetProcAddress(api, "VR_InitInternal2"));
    auto shutdown = reinterpret_cast<ShutdownFn>(GetProcAddress(api, "VR_ShutdownInternal"));
    auto get = reinterpret_cast<GetFn>(GetProcAddress(api, "VR_GetGenericInterface"));
    vr::EVRInitError error = vr::VRInitError_None;
    init(&error, vr::VRApplication_Scene, "");
    if (error != vr::VRInitError_None) {
        printf("VR init failed: %d\n", static_cast<int>(error));
        return 1;
    }
    auto* system = static_cast<vr::IVRSystem*>(get(vr::IVRSystem_Version, &error));
    auto* compositor = static_cast<vr::IVRCompositor*>(get(vr::IVRCompositor_Version, &error));
    if (!system || !compositor) return 1;

    int32_t adapterIndex = 0;
    system->GetDXGIOutputInfo(&adapterIndex);
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    factory->EnumAdapters1(adapterIndex, &adapter);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx))) return 1;

    uint32_t w = 0, h = 0;
    system->GetRecommendedRenderTargetSize(&w, &h);
    w = std::min<uint32_t>(w, 2048);
    h = std::min<uint32_t>(h, 2048);
    printf("rendering %ux%u per eye for %.0f seconds\n", w, h, seconds);

    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex[2];
    ComPtr<ID3D11RenderTargetView> rtv[2];
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device->CreateTexture2D(&d, nullptr, &tex[i])) || FAILED(device->CreateRenderTargetView(tex[i].Get(), nullptr, &rtv[i]))) return 1;
    }
    WorldScene scene;
    if (!scene.Init(device.Get())) return 1;

    // Optional: record each frame's pose, to compare with what the compositor holds.
    FILE* poseLog = nullptr;
    if (argc > 2) _wfopen_s(&poseLog, argv[2], L"w");

    const double start = GetTickCount64() * 0.001;
    uint64_t frames = 0;
    while (GetTickCount64() * 0.001 - start < seconds) {
        vr::VREvent_t event{};
        while (system->PollNextEvent(&event, sizeof(event))) {
            if (event.eventType == vr::VREvent_Quit) {
                system->AcknowledgeQuit_Exiting();
                shutdown();
                return 0;
            }
        }
        vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
        compositor->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
        if (!poses[0].bPoseIsValid) continue;
        if (poseLog) {
            const auto& m = poses[0].mDeviceToAbsoluteTracking.m;
            fprintf(poseLog, "%llu,%llu", static_cast<unsigned long long>(GetTickCount64()), static_cast<unsigned long long>(frames));
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 4; ++col) fprintf(poseLog, ",%.7f", m[row][col]);
            fputc('\n', poseLog);
        }
        const pox::Quat head = pox::SteamVrSource::QuatFromMatrix(poses[0].mDeviceToAbsoluteTracking);
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        for (int eye = 0; eye < 2; ++eye) {
            const vr::EVREye e = eye == 0 ? vr::Eye_Left : vr::Eye_Right;
            float l, r, t, b;
            system->GetProjectionRaw(e, &l, &r, &t, &b);
            const pox::Quat eyeRot = pox::SteamVrSource::QuatFromMatrix(system->GetEyeToHeadTransform(e));
            // OpenVR's "bottom" is the up tangent and "top" the down one, as real games use them.
            scene.Draw(ctx.Get(), rtv[eye].Get(), vp, pox::Normalize(pox::Mul(head, eyeRot)), {l, r, b, t});
            // A large corner square shows which eye a capture got: red for left, blue for right.
            {
                ComPtr<ID3D11DeviceContext1> ctx1;
                if (SUCCEEDED(ctx.As(&ctx1))) {
                    const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
                    // Centred on the eye's straight-ahead direction, so it stays in view after cropping.
                    const LONG cx = static_cast<LONG>(-l / (r - l) * w), cy = static_cast<LONG>(b / (b - t) * h);
                    const D3D11_RECT area{cx - 90, cy - 90, cx + 90, cy + 90};
                    ctx1->ClearView(rtv[eye].Get(), eye == 0 ? red : blue, &area, 1);
                }
            }
            ID3D11RenderTargetView* none = nullptr;
            ctx->OMSetRenderTargets(1, &none, nullptr);
            vr::Texture_t submit{tex[eye].Get(), vr::TextureType_DirectX, vr::ColorSpace_Gamma};
            const vr::EVRCompositorError err = compositor->Submit(e, &submit);
            if (err != vr::VRCompositorError_None && frames % 300 == 0) printf("submit error %d\n", static_cast<int>(err));
        }
        ctx->Flush();
        ++frames;
    }
    printf("done, %llu frames\n", static_cast<unsigned long long>(frames));
    shutdown();
    return 0;
}
