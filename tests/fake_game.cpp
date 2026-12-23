// Feeds a shaking test scene through the real layer so pox_viewer.exe can be watched without a headset.
// Usage: fake_game <pox_layer.dll> [seconds] [slow yaw degrees] [wall distance in metres, 0 for none] [options]
// Options (comma separated): head, noise, pivot, 120fps. See below.
// Both eyes are rendered side by side in one image, 64 mm apart, with lopsided FOVs like a real headset.
#include "fake_runtime.h"

#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "../src/viewer/frame_limiter.h"
#include "world_scene.h"

using Microsoft::WRL::ComPtr;

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    const double seconds = argc > 2 ? _wtof(argv[2]) : 30.0;
    const float slowYawDeg = argc > 3 ? static_cast<float>(_wtof(argv[3])) : 18.0f;  // 0 leaves only the shake
    const float wall = argc > 4 ? static_cast<float>(_wtof(argv[4])) : 0.0f;
    // Options, comma separated: "head" moves like a real head (a slow look around plus a wobble of a few hertz) instead
    // of the fast test shake; "noise" draws a non-repeating pattern; "pivot" puts the eyes 10 cm in front of the
    // neck's pivot, so turning the head also moves them; "120fps" makes 120 pictures a second (without it, about 50).
    const std::wstring options = argc > 5 ? argv[5] : L"";
    const bool headMotion = options.find(L"head") != std::wstring::npos;
    const bool noise = options.find(L"noise") != std::wstring::npos;
    const float pivot = options.find(L"pivot") != std::wstring::npos ? 0.10f : 0.0f;
    const bool fast = options.find(L"120fps") != std::wstring::npos;
    pox::FrameLimiter limiter;
    fake::Layer l;
    if (!fake::LoadLayer(argv[1], &l) || !fake::CreateLayerInstance(l)) return 1;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx))) return 1;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * 1440;
    d.Height = 1440;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> image;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &image)) || FAILED(device->CreateRenderTargetView(image.Get(), nullptr, &rtv))) return 1;
    WorldScene scene;
    if (!scene.Init(device.Get())) return 1;

    fake::rt.images = {image.Get()};
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    XrSessionCreateInfo si{XR_TYPE_SESSION_CREATE_INFO};
    si.next = &binding;
    XrSession session = XR_NULL_HANDLE;
    l.createSession(fake::kInstance, &si, &session);
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    l.createSwapchain(session, &sc, &swapchain);
    uint32_t count = 0;
    XrSwapchainImageD3D11KHR images[1] = {{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR}};
    l.enumerate(swapchain, 1, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));

    const pox::TanFov fov[2] = {{-1.1f, 0.9f, 1.0f, -1.0f}, {-0.9f, 1.1f, 1.0f, -1.0f}};
    const float eyeOffset[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    const double dt = fast ? 1.0 / 120.0 : 1.0 / 90.0;
    const int frames = static_cast<int>(seconds / dt);
    XrTime time = 1000000;
    for (int k = 0; k < frames; ++k) {
        if (fast) limiter.Wait(120);
        limiter.Drawing();
        float yaw, pitch, roll;
        if (headMotion) {
            const float t = static_cast<float>(k * dt);
            yaw = pox::Radians(slowYawDeg * sinf(t * 0.6f) + 0.8f * sinf(t * 13.2f + 0.3f) + 0.5f * sinf(t * 23.9f + 1.7f) + 0.3f * sinf(t * 37.1f + 2.9f));
            pitch = pox::Radians(0.4f * slowYawDeg * sinf(t * 0.43f + 1.0f) + 0.7f * sinf(t * 11.3f + 0.9f) + 0.4f * sinf(t * 27.7f + 2.2f));
            roll = pox::Radians(0.6f * sinf(t * 9.1f + 0.4f));
        } else {
            const float slowYaw = pox::Radians(slowYawDeg * sinf(k * 0.012f));
            yaw = slowYaw + pox::Radians(1.5f * sinf(k * 2.4f));
            pitch = pox::Radians(1.0f * cosf(k * 3.7f));
            roll = pox::Radians(1.2f * sinf(k * 1.9f));
        }
        const pox::Quat head = pox::Mul(pox::Mul(pox::FromAxisAngle(0, 1, 0, yaw), pox::FromAxisAngle(1, 0, 0, pitch)), pox::FromAxisAngle(0, 0, 1, roll));
        float place[2][3];
        for (int e = 0; e < 2; ++e) {
            const float local[3] = {eyeOffset[e][0], eyeOffset[e][1], eyeOffset[e][2] - pivot};  // in front is -z
            pox::Apply(pox::ToMat3(head), local, place[e]);
            scene.Draw(ctx.Get(), rtv.Get(), D3D11_VIEWPORT{1440.0f * e, 0, 1440, 1440, 0, 1}, head, fov[e], place[e], wall, nullptr, noise);
        }

        uint32_t index = 0;
        l.acquire(swapchain, nullptr, &index);
        l.release(swapchain, nullptr);
        XrCompositionLayerProjectionView views[2]{};
        for (int e = 0; e < 2; ++e) {
            XrCompositionLayerProjectionView& v = views[e];
            v.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            v.pose.orientation = {head.x, head.y, head.z, head.w};
            v.pose.position = {place[e][0], place[e][1], place[e][2]};
            v.fov = {atanf(fov[e].left), atanf(fov[e].right), atanf(fov[e].up), atanf(fov[e].down)};
            v.subImage.swapchain = swapchain;
            v.subImage.imageRect = {{1440 * e, 0}, {1440, 1440}};
        }
        XrCompositionLayerProjection p{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        p.viewCount = 2;
        p.views = views;
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&p)};
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        time += static_cast<XrTime>(dt * 1e9);
        end.displayTime = time;
        end.layerCount = 1;
        end.layers = layers;
        l.endFrame(session, &end);
        if (!fast) Sleep(11);
    }
    l.destroySession(session);
    puts("fake_game done");
    return 0;
}
