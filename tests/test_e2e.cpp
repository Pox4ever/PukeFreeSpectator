// End-to-end test: real layer DLL + fake runtime + real viewer capture and warp code, on the real GPU.
// Usage: test_e2e <path to pox_layer.dll>
#include "fake_runtime.h"

#include <wrl/client.h>

#include <cstdio>
#include <thread>
#include <functional>
#include <vector>

#include "../src/common/data_dir.h"
#include "../src/viewer/capture_reader.h"
#include "../src/viewer/clipboard.h"
#include "../src/viewer/game_profiles.h"
#include "../src/viewer/warp_renderer.h"
#include "world_scene.h"

using Microsoft::WRL::ComPtr;

static int failures = 0;
#define CHECK(cond)                                                \
    do {                                                           \
        if (!(cond)) {                                             \
            printf("FAIL line %d: %s\n", __LINE__, #cond);         \
            ++failures;                                            \
        }                                                          \
    } while (0)

struct Rgba { uint8_t r, g, b, a; };
static bool NearColor(Rgba p, uint8_t r, uint8_t g, uint8_t b) {
    return abs(p.r - r) <= 2 && abs(p.g - g) <= 2 && abs(p.b - b) <= 2;
}

// Reads a whole 8-bit-per-channel texture back to the CPU.
static std::vector<Rgba> ReadBack(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* texture, UINT* outW = nullptr, UINT* outH = nullptr) {
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    std::vector<Rgba> out;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &staging))) return out;
    ctx->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
    out.resize(d.Width * d.Height);
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(&out[y * d.Width], static_cast<uint8_t*>(m.pData) + y * m.RowPitch, d.Width * 4);
    ctx->Unmap(staging.Get(), 0);
    if (outW) *outW = d.Width;
    if (outH) *outH = d.Height;
    return out;
}

static XrPosef MakePose(const pox::Quat& q) {
    XrPosef p{};
    p.orientation = {q.x, q.y, q.z, q.w};
    p.position = {0.1f, 1.6f, -0.2f};
    return p;
}

// Runs one frame through the layer, as a game would: acquire, release, end frame.
struct Submit {
    fake::Layer& l;
    XrSwapchain swapchain;
    XrResult Frame(const XrPosef poses[2], const XrRect2Di rects[2], const uint32_t arrayIndex[2], XrTime time) {
        uint32_t index = 0;
        l.acquire(swapchain, nullptr, &index);
        l.release(swapchain, nullptr);
        XrCompositionLayerProjectionView views[2]{};
        for (int i = 0; i < 2; ++i) {
            views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            views[i].pose = poses[i];
            views[i].fov = {-0.7854f, 0.7854f, 0.7854f, -0.7854f};  // 45 degrees each way, so all tangents are 1
            views[i].subImage.swapchain = swapchain;
            views[i].subImage.imageRect = rects[i];
            views[i].subImage.imageArrayIndex = arrayIndex[i];
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.viewCount = 2;
        projection.views = views;
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&projection)};
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = time;
        end.layerCount = 1;
        end.layers = layers;
        return l.endFrame(fake::kSession, &end);
    }
};

static void Heartbeat(pox::SharedHeader* h, LONG eye, bool both = false) {
    InterlockedExchange64(&h->viewerTickMs, static_cast<LONG64>(GetTickCount64()));
    InterlockedExchange(&h->requestedEye, eye);
    InterlockedExchange(&h->requestBothEyes, both ? 1 : 0);
}

static ComPtr<ID3D11Texture2D> TextureOf(ID3D11ShaderResourceView* srv) {
    ComPtr<ID3D11Resource> r;
    ComPtr<ID3D11Texture2D> t;
    if (srv) srv->GetResource(&r);
    if (r) r.As(&t);
    return t;
}

static bool WaitFrame(pox::CaptureReader& reader, pox::SharedHeader* h, pox::CaptureReader::Frame* frame) {
    return reader.Next(h, frame);
}

// By default the layer copies each image as the game releases it, and publishes it with the pose at that frame's
// xrEndFrame. A game may already be drawing its next frame before it ends this one (Unreal's threads do): an image
// copied any later can hold the next frame's picture under this frame's pose, and the viewer then follows the head.
// Each published frame must be its own frame whole: image, pose and display time together.
static void TestReleaseCopy(fake::Layer& l, pox::SharedMapping& map, IDXGIAdapter* adapter) {
    puts("-- images copied as released, published with their own frame's pose");
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", nullptr);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 64;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    // Two swapchain images in turn: red, then green; the game may redraw one blue.
    ComPtr<ID3D11Texture2D> images[2];
    const float colours[2][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}};
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &images[i])));
        D3D11_RENDER_TARGET_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> rtv;
        CHECK(SUCCEEDED(device->CreateRenderTargetView(images[i].Get(), &v, &rtv)));
        ctx->ClearRenderTargetView(rtv.Get(), colours[i]);
    }
    ctx->Flush();
    fake::rt.d3d12 = false;
    fake::rt.images = {images[0].Get(), images[1].Get()};
    fake::rt.nextImage = 0;

    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    XrSession session = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSession(fake::kInstance, &sessionInfo, &session)));
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc.width = sc.height = 64;
    sc.sampleCount = sc.arraySize = sc.mipCount = sc.faceCount = 1;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSwapchain(session, &sc, &swapchain)));
    uint32_t count = 0;
    l.enumerate(swapchain, 0, &count, nullptr);
    XrSwapchainImageD3D11KHR enumerated[2] = {{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR}, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR}};
    l.enumerate(swapchain, 2, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(enumerated));

    pox::CaptureReader reader;
    CHECK(reader.Init(device.Get(), adapter));
    pox::SharedHeader* h = map.header();
    const XrRect2Di full{{0, 0}, {64, 64}};
    const XrRect2Di rects[2] = {full, full};
    const uint32_t arrays[2] = {0, 0};
    Submit submit{l, swapchain};
    const auto posesFor = [](float degrees, XrPosef out[2]) {
        out[0] = MakePose(pox::FromAxisAngle(0, 1, 0, pox::Radians(degrees)));
        out[1] = out[0];
    };
    // Reads the newest published frame: its colour, yaw and display time.
    const auto read = [&](uint8_t* green, float* yaw, int64_t* time) {
        pox::CaptureReader::Frame frame{};
        if (!reader.Next(h, &frame)) return false;
        const auto px = ReadBack(device.Get(), ctx.Get(), frame.texture);
        *green = px.empty() ? 0 : px[0].g;
        *yaw = 2.0f * std::asin(frame.info.orientation[1]) * 180.0f / pox::kPi;
        *time = frame.info.displayTimeNs;
        return true;
    };

    // One frame by hand: acquire, (draw,) release, and with `before`, something done between release and xrEndFrame.
    const auto frame = [&](float degrees, XrTime time, const std::function<void()>& before) {
        uint32_t index = 0;
        l.acquire(swapchain, nullptr, &index);
        l.release(swapchain, nullptr);
        if (before) before();
        XrCompositionLayerProjectionView views[2]{};
        for (int i = 0; i < 2; ++i) {
            views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            views[i].pose = MakePose(pox::FromAxisAngle(0, 1, 0, pox::Radians(degrees)));
            views[i].fov = {-0.7854f, 0.7854f, 0.7854f, -0.7854f};
            views[i].subImage.swapchain = swapchain;
            views[i].subImage.imageRect = full;
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.viewCount = 2;
        projection.views = views;
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&projection)};
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = time;
        end.layerCount = 1;
        end.layers = layers;
        return l.endFrame(fake::kSession, &end);
    };
    const auto colourOf = [](const std::vector<Rgba>& px) { return px.empty() ? '?' : px[0].b > 128 ? 'b' : px[0].g > 128 ? 'g' : 'r'; };
    const auto check = [&](const char* name, char wantColour, float wantYaw, int64_t wantTime) {
        pox::CaptureReader::Frame f{};
        const bool got = reader.Next(h, &f);
        const char c = got ? colourOf(ReadBack(device.Get(), ctx.Get(), f.texture)) : '-';
        const float yaw = got ? 2.0f * std::asin(f.info.orientation[1]) * 180.0f / pox::kPi : 0;
        printf("   after %s: published %c, %.1f deg, time %lld (want %c, %.0f, %lld)\n", name, c, yaw, got ? static_cast<long long>(f.info.displayTimeNs) : -1LL,
               wantColour, wantYaw, static_cast<long long>(wantTime));
        CHECK(got && c == wantColour && std::fabs(yaw - wantYaw) < 0.01f && f.info.displayTimeNs == wantTime);
    };
    ComPtr<ID3D11RenderTargetView> rtv0;
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    CHECK(SUCCEEDED(device->CreateRenderTargetView(images[0].Get(), &rv, &rtv0)));

    Heartbeat(h, 0);
    CHECK(XR_SUCCEEDED(frame(10, 1000, nullptr)));  // A: red image, 10 degrees; copied at its xrEndFrame (the first frame)
    check("A", 'r', 10, 1000);
    Heartbeat(h, 0);
    CHECK(XR_SUCCEEDED(frame(20, 2000, nullptr)));  // B: green, 20 degrees; copied as released
    check("B", 'g', 20, 2000);
    Heartbeat(h, 0);
    // C: red image released, then before ending C the game acquires the other image for D... and here, to stand for
    // drawing the next frame early, the image C showed is redrawn blue after its release. A copy made at release has red.
    CHECK(XR_SUCCEEDED(frame(30, 3000, [&] {
        const float blue[4] = {0, 0, 1, 1};
        ctx->ClearRenderTargetView(rtv0.Get(), blue);
        ctx->Flush();
    })));
    check("C", 'r', 30, 3000);
    Heartbeat(h, 0);
    CHECK(XR_SUCCEEDED(frame(40, 4000, nullptr)));  // D: green again
    check("D", 'g', 40, 4000);
    Heartbeat(h, 0);
    CHECK(XR_SUCCEEDED(frame(50, 5000, nullptr)));  // E: the blue image
    check("E", 'b', 50, 5000);

    // Without a viewer nothing is copied or published.
    InterlockedExchange64(&h->viewerTickMs, 0);
    const LONG64 seq1 = h->latestSeq;
    CHECK(XR_SUCCEEDED(frame(60, 6000, nullptr)));
    CHECK(h->latestSeq == seq1);
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", L"1");
}
static void TestD3D11(fake::Layer& l, pox::SharedMapping& map, IDXGIAdapter* adapter) {
    puts("-- D3D11 capture");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx))) {
        CHECK(!"device");
        return;
    }
    // A stereo array swapchain, in a typeless format as runtimes usually allocate them.
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 256;
    d.Height = 128;
    d.MipLevels = 1;
    d.ArraySize = 2;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> image;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &image)));
    ComPtr<ID3D11RenderTargetView> rtv[2];
    for (UINT i = 0; i < 2; ++i) {
        D3D11_RENDER_TARGET_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray.FirstArraySlice = i;
        v.Texture2DArray.ArraySize = 1;
        CHECK(SUCCEEDED(device->CreateRenderTargetView(image.Get(), &v, &rtv[i])));
    }
    const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
    ctx->ClearRenderTargetView(rtv[0].Get(), red);
    ctx->ClearRenderTargetView(rtv[1].Get(), blue);
    ctx->Flush();

    fake::rt.d3d12 = false;
    fake::rt.images = {image.Get()};
    fake::rt.nextImage = 0;

    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    XrSession session = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSession(fake::kInstance, &sessionInfo, &session)));

    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc.width = 256;
    sc.height = 128;
    sc.sampleCount = 1;
    sc.arraySize = 2;
    sc.mipCount = 1;
    sc.faceCount = 1;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSwapchain(session, &sc, &swapchain)));
    CHECK((fake::rt.lastUsage & XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT) != 0);
    uint32_t count = 0;
    l.enumerate(swapchain, 0, &count, nullptr);
    XrSwapchainImageD3D11KHR images[1] = {{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR}};
    l.enumerate(swapchain, 1, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));

    pox::CaptureReader reader;
    CHECK(reader.Init(device.Get(), adapter));
    pox::SharedHeader* h = map.header();

    const pox::Quat q0 = pox::FromAxisAngle(0, 1, 0, pox::Radians(10)), q1 = pox::FromAxisAngle(0, 1, 0, pox::Radians(11));
    const XrPosef poses[2] = {MakePose(q0), MakePose(q1)};
    const XrRect2Di full{{0, 0}, {256, 128}};
    const XrRect2Di rects[2] = {full, full};
    const uint32_t arrays[2] = {0, 1};
    Submit submit{l, swapchain};

    // With no viewer running, nothing is copied and the frame still goes through.
    InterlockedExchange64(&h->viewerTickMs, 0);
    const LONG64 seqBefore = h->latestSeq;
    const int endsBefore = fake::rt.endFrames;
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 1000)));
    CHECK(h->latestSeq == seqBefore);
    CHECK(fake::rt.endFrames == endsBefore + 1);

    // Left eye: array slice 0, red, with the left pose.
    Heartbeat(h, 0);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 2000)));
    CHECK(h->latestSeq == seqBefore + 1);
    pox::CaptureReader::Frame frame{};
    CHECK(WaitFrame(reader, h, &frame));
    ctx->Flush();
    if (frame.texture) {
        const auto px = ReadBack(device.Get(), ctx.Get(), frame.texture);
        CHECK(!px.empty() && NearColor(px[0], 255, 0, 0));
        CHECK(fabs(frame.info.orientation[1] - q0.y) < 1e-5f);
        CHECK(fabs(frame.info.tanRight - 1.0f) < 1e-3f);
        CHECK(fabs(frame.info.tanLeft + 1.0f) < 1e-3f);
        CHECK(frame.info.displayTimeNs == 2000);
    }
    CHECK(!WaitFrame(reader, h, &frame));  // nothing newer yet

    // Right eye: array slice 1, blue, with the right pose.
    Heartbeat(h, 1);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 3000)));
    CHECK(WaitFrame(reader, h, &frame));
    if (frame.texture) {
        const auto px = ReadBack(device.Get(), ctx.Get(), frame.texture);
        CHECK(!px.empty() && NearColor(px[0], 0, 0, 255));
        CHECK(fabs(frame.info.orientation[1] - q1.y) < 1e-5f);
    }

    // A smaller rectangle reuses the texture, and its UV range and offset are honoured.
    const float green[4] = {0, 1, 0, 1};
    ComPtr<ID3D11DeviceContext1> ctx1;
    ctx.As(&ctx1);
    const D3D11_RECT area{16, 8, 116, 58};
    ctx1->ClearView(rtv[0].Get(), green, &area, 1);
    ctx->Flush();
    const XrRect2Di part{{16, 8}, {100, 50}};
    const XrRect2Di partRects[2] = {part, part};
    Heartbeat(h, 0);
    const LONG genBefore = h->generation;
    CHECK(XR_SUCCEEDED(submit.Frame(poses, partRects, arrays, 4000)));
    CHECK(h->generation == genBefore);
    CHECK(WaitFrame(reader, h, &frame));
    if (frame.texture) {
        UINT w = 0, ht = 0;
        const auto px = ReadBack(device.Get(), ctx.Get(), frame.texture, &w, &ht);
        CHECK(w == 256 && ht == 128);
        CHECK(!px.empty() && NearColor(px[0], 0, 255, 0));
        CHECK(!px.empty() && NearColor(px[49 * 256 + 99], 0, 255, 0));
        CHECK(fabs(frame.info.uMax - 100.0f / 256.0f) < 1e-4f);
        CHECK(fabs(frame.info.vMax - 50.0f / 128.0f) < 1e-4f);
    }

    // The projection layer pointer reaches the runtime unchanged.
    CHECK(fake::rt.lastEndInfo != nullptr);

    // Both eyes: the requested eye as before, plus the other eye in its own texture with its own pose.
    puts("-- D3D11 both eyes");
    for (LONG mainEye : {0, 1}) {
        Heartbeat(h, mainEye, true);
        CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 5000 + mainEye)));
        CHECK(WaitFrame(reader, h, &frame));
        CHECK(frame.info.hasOther == 1 && frame.otherSrv != nullptr);
        if (frame.texture && frame.otherSrv) {
            const auto mainPx = ReadBack(device.Get(), ctx.Get(), frame.texture);
            const auto otherPx = ReadBack(device.Get(), ctx.Get(), TextureOf(frame.otherSrv).Get());
            CHECK(!mainPx.empty() && NearColor(mainPx[0], mainEye == 0 ? 255 : 0, 0, mainEye == 0 ? 0 : 255));
            CHECK(!otherPx.empty() && NearColor(otherPx[0], mainEye == 0 ? 0 : 255, 0, mainEye == 0 ? 255 : 0));
            CHECK(fabs(frame.info.orientation[1] - (mainEye == 0 ? q0.y : q1.y)) < 1e-5f);
            CHECK(fabs(frame.info.other.orientation[1] - (mainEye == 0 ? q1.y : q0.y)) < 1e-5f);
            CHECK(fabs(frame.info.other.tanRight - 1.0f) < 1e-3f);
            CHECK(fabs(frame.info.other.uMax - 1.0f) < 1e-4f);
        }
    }
    // Asking for one eye again stops the second copy.
    Heartbeat(h, 0, false);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 5100)));
    CHECK(WaitFrame(reader, h, &frame));
    CHECK(frame.info.hasOther == 0 && frame.otherSrv == nullptr);

    l.destroySwapchain(swapchain);
    l.destroySession(session);
}

static void TestD3D12(fake::Layer& l, pox::SharedMapping& map, IDXGIAdapter* adapter) {
    puts("-- D3D12 capture read through D3D11");
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        CHECK(!"d3d12 device");
        return;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = 128;
    rd.Height = 64;
    rd.DepthOrArraySize = 2;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> image;
    CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&image))));

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 2;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))));
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[2] = {rtvHeap->GetCPUDescriptorHandleForHeapStart(), rtvHeap->GetCPUDescriptorHandleForHeapStart()};
    rtv[1].ptr += step;
    for (UINT i = 0; i < 2; ++i) {
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray.FirstArraySlice = i;
        v.Texture2DArray.ArraySize = 1;
        device->CreateRenderTargetView(image.Get(), &v, rtv[i]);
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));
    const float yellow[4] = {1, 1, 0, 1}, cyan[4] = {0, 1, 1, 1};
    list->ClearRenderTargetView(rtv[0], yellow, 0, nullptr);
    list->ClearRenderTargetView(rtv[1], cyan, 0, nullptr);
    list->Close();
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);

    fake::rt.d3d12 = true;
    fake::rt.images = {image.Get()};
    fake::rt.nextImage = 0;

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = device.Get();
    binding.queue = queue.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    XrSession session = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSession(fake::kInstance, &sessionInfo, &session)));

    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSwapchain(session, &sc, &swapchain)));
    uint32_t count = 0;
    XrSwapchainImageD3D12KHR images[1] = {{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR}};
    l.enumerate(swapchain, 1, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));

    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> ctx11;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device11, nullptr, &ctx11)));
    pox::CaptureReader reader;
    CHECK(reader.Init(device11.Get(), adapter));
    pox::SharedHeader* h = map.header();

    const XrPosef poses[2] = {MakePose({}), MakePose({})};
    const XrRect2Di full{{0, 0}, {128, 64}};
    const XrRect2Di rects[2] = {full, full};
    const uint32_t arrays[2] = {0, 1};
    Submit submit{l, swapchain};

    Heartbeat(h, 0);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 5000)));
    pox::CaptureReader::Frame frame{};
    CHECK(WaitFrame(reader, h, &frame));
    if (frame.texture) {
        ctx11->Flush();
        const auto px = ReadBack(device11.Get(), ctx11.Get(), frame.texture);
        CHECK(!px.empty() && NearColor(px[0], 255, 255, 0));
    }

    Heartbeat(h, 1);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 6000)));
    CHECK(WaitFrame(reader, h, &frame));
    if (frame.texture) {
        ctx11->Flush();
        const auto px = ReadBack(device11.Get(), ctx11.Get(), frame.texture);
        CHECK(!px.empty() && NearColor(px[0], 0, 255, 255));
    }

    // The game's next frame still works, so the layer left the image in the expected state.
    alloc->Reset();
    list->Reset(alloc.Get(), nullptr);
    const float magenta[4] = {1, 0, 1, 1};
    list->ClearRenderTargetView(rtv[1], magenta, 0, nullptr);
    list->Close();
    queue->ExecuteCommandLists(1, lists);
    Heartbeat(h, 1);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 7000)));
    CHECK(WaitFrame(reader, h, &frame));
    if (frame.texture) {
        ctx11->Flush();
        const auto px = ReadBack(device11.Get(), ctx11.Get(), frame.texture);
        CHECK(!px.empty() && NearColor(px[0], 255, 0, 255));
    }
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));

    // Both eyes, from two array slices and then side by side in one slice, which needs a single state change.
    puts("-- D3D12 both eyes");
    Heartbeat(h, 0, true);
    CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, 7100)));
    CHECK(WaitFrame(reader, h, &frame));
    CHECK(frame.info.hasOther == 1 && frame.otherSrv != nullptr);
    if (frame.texture && frame.otherSrv) {
        ctx11->Flush();
        const auto mainPx = ReadBack(device11.Get(), ctx11.Get(), frame.texture);
        const auto otherPx = ReadBack(device11.Get(), ctx11.Get(), TextureOf(frame.otherSrv).Get());
        CHECK(!mainPx.empty() && NearColor(mainPx[0], 255, 255, 0));
        CHECK(!otherPx.empty() && NearColor(otherPx[0], 255, 0, 255));
    }
    alloc->Reset();
    list->Reset(alloc.Get(), nullptr);
    const D3D12_RECT rightHalf{64, 0, 128, 64};
    list->ClearRenderTargetView(rtv[0], cyan, 1, &rightHalf);
    list->Close();
    queue->ExecuteCommandLists(1, lists);
    const XrRect2Di halves[2] = {{{0, 0}, {64, 64}}, {{64, 0}, {64, 64}}};
    const uint32_t sameSlice[2] = {0, 0};
    CHECK(XR_SUCCEEDED(submit.Frame(poses, halves, sameSlice, 7200)));
    CHECK(WaitFrame(reader, h, &frame));
    if (frame.texture && frame.otherSrv) {
        ctx11->Flush();
        const auto mainPx = ReadBack(device11.Get(), ctx11.Get(), frame.texture);
        const auto otherPx = ReadBack(device11.Get(), ctx11.Get(), TextureOf(frame.otherSrv).Get());
        CHECK(!mainPx.empty() && NearColor(mainPx[0], 255, 255, 0));
        CHECK(!otherPx.empty() && NearColor(otherPx[0], 0, 255, 255));
        CHECK(fabs(frame.info.uMax - 0.5f) < 1e-4f && fabs(frame.info.other.uMax - 0.5f) < 1e-4f);
    }
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));

    l.destroySwapchain(swapchain);
    l.destroySession(session);
}

static double MeanDiff(const std::vector<Rgba>& a, const std::vector<Rgba>& b) {
    if (a.size() != b.size() || a.empty()) return 1e9;
    double total = 0;
    for (size_t i = 0; i < a.size(); ++i) total += abs(a[i].r - b[i].r) + abs(a[i].g - b[i].g) + abs(a[i].b - b[i].b);
    return total / (a.size() * 3.0);
}

// A shaking head looks at a world-locked scene. The stabilized output must hold much steadier than the
// raw view, and must match what a camera really placed at the smoothed pose would see.
static void TestStabilizedWarp(fake::Layer& l, pox::SharedMapping& map, IDXGIAdapter* adapter) {
    puts("-- stabilized warp through the whole pipeline");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));

    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 768;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> image;
    ComPtr<ID3D11RenderTargetView> imageRtv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &image)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(image.Get(), nullptr, &imageRtv)));

    D3D11_TEXTURE2D_DESC od = d;
    od.Width = od.Height = 256;
    ComPtr<ID3D11Texture2D> outTex[2];
    ComPtr<ID3D11RenderTargetView> outRtv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&od, nullptr, &outTex[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(outTex[i].Get(), nullptr, &outRtv[i])));
    }

    fake::rt.d3d12 = false;
    fake::rt.images = {image.Get()};
    fake::rt.nextImage = 0;

    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    XrSession session = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSession(fake::kInstance, &sessionInfo, &session)));
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSwapchain(session, &sc, &swapchain)));
    uint32_t count = 0;
    XrSwapchainImageD3D11KHR images[1] = {{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR}};
    l.enumerate(swapchain, 1, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images));

    pox::CaptureReader reader;
    CHECK(reader.Init(device.Get(), adapter));
    pox::WarpRenderer warp;
    CHECK(warp.Init(device.Get()));
    WorldScene scene;
    CHECK(scene.Init(device.Get()));
    pox::SharedHeader* h = map.header();

    const pox::Params params = pox::PresetParams(pox::Preset::Wide);
    pox::Stabilizer stabilizer;
    Submit submit{l, swapchain};
    const XrRect2Di full{{0, 0}, {768, 768}};
    const XrRect2Di rects[2] = {full, full};
    const uint32_t arrays[2] = {0, 0};
    const pox::TanFov srcFov{-1, 1, 1, -1};
    const D3D11_VIEWPORT srcVp{0, 0, 768, 768, 0, 1};
    const D3D11_VIEWPORT outVp{0, 0, 256, 256, 0, 1};

    std::vector<Rgba> prevStable, prevRaw;
    double stableTotal = 0, rawTotal = 0, truthTotal = 0, identityTotal = 0;
    int stableCount = 0, truthCount = 0;
    const int frames = 240;
    const double dt = 1.0 / 90.0;
    int64_t time = 1000000;

    for (int k = 0; k < frames; ++k) {
        // Fast shake inside the dead zone, the kind of motion stabilization exists to remove.
        const float yaw = pox::Radians(1.5f * sinf(k * 2.4f));
        const float pitch = pox::Radians(1.0f * cosf(k * 3.7f));
        const float roll = pox::Radians(0.8f * sinf(k * 1.9f));
        const pox::Quat head = pox::Mul(pox::Mul(pox::FromAxisAngle(0, 1, 0, yaw), pox::FromAxisAngle(1, 0, 0, pitch)), pox::FromAxisAngle(0, 0, 1, roll));

        scene.Draw(ctx.Get(), imageRtv.Get(), srcVp, head, srcFov);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        ctx->Flush();

        Heartbeat(h, 0);
        const XrPosef poses[2] = {MakePose(head), MakePose(head)};
        time += static_cast<int64_t>(dt * 1e9);
        CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, time)));
        pox::CaptureReader::Frame frame{};
        if (!WaitFrame(reader, h, &frame)) {
            CHECK(!"no frame");
            break;
        }
        const pox::FrameInfo& f = frame.info;
        const pox::Quat source = pox::Normalize({f.orientation[0], f.orientation[1], f.orientation[2], f.orientation[3]});
        const pox::Quat smooth = stabilizer.Update(source, k == 0 ? -1.0 : dt, params, false);
        const pox::TanFov sourceFov{f.tanLeft, f.tanRight, f.tanUp, f.tanDown};
        const pox::TanFov outFov = pox::ComputeOutputFov(sourceFov, params.cropDeg, true, 1.0f);

        // Stabilized view, then the raw view with no warp for comparison.
        warp.Render(ctx.Get(), outRtv[0].Get(), 256, 256, frame.srv, pox::ToMat3(pox::Mul(pox::Conj(source), smooth)), outFov, sourceFov, f.uMax, f.vMax);
        ID3D11RenderTargetView* noneRt = nullptr;
        ctx->OMSetRenderTargets(1, &noneRt, nullptr);
        const auto stable = ReadBack(device.Get(), ctx.Get(), outTex[0].Get());
        warp.Render(ctx.Get(), outRtv[1].Get(), 256, 256, frame.srv, pox::ToMat3(pox::Quat{}), outFov, sourceFov, f.uMax, f.vMax);
        ctx->OMSetRenderTargets(1, &noneRt, nullptr);
        const auto raw = ReadBack(device.Get(), ctx.Get(), outTex[1].Get());

        if (k > 60) {
            stableTotal += MeanDiff(stable, prevStable);
            rawTotal += MeanDiff(raw, prevRaw);
            ++stableCount;
        }
        prevStable = stable;
        prevRaw = raw;

        if (k % 40 == 0) {
            // Ground truth: a real camera at the smoothed pose, compared with the warped result.
            scene.Draw(ctx.Get(), outRtv[1].Get(), outVp, smooth, outFov);
            ctx->OMSetRenderTargets(1, &noneRt, nullptr);
            const auto truth = ReadBack(device.Get(), ctx.Get(), outTex[1].Get());
            truthTotal += MeanDiff(stable, truth);
            scene.Draw(ctx.Get(), outRtv[1].Get(), outVp, source, outFov);
            ctx->OMSetRenderTargets(1, &noneRt, nullptr);
            const auto wrongTruth = ReadBack(device.Get(), ctx.Get(), outTex[1].Get());
            identityTotal += MeanDiff(raw, wrongTruth);
            ++truthCount;
        }
    }
    const double stableAvg = stableTotal / stableCount, rawAvg = rawTotal / stableCount;
    const double truthAvg = truthTotal / truthCount, identityAvg = identityTotal / truthCount;
    printf("   frame-to-frame change: raw %.2f, stabilized %.2f (%.0f%% less)\n", rawAvg, stableAvg, 100.0 * (1.0 - stableAvg / rawAvg));
    printf("   error against a real camera at that pose: stabilized %.2f, raw %.2f (out of 255)\n", truthAvg, identityAvg);
    CHECK(stableAvg < rawAvg * 0.35);
    CHECK(truthAvg < 3.0);
    CHECK(identityAvg < 3.0);

    l.destroySwapchain(swapchain);
    l.destroySession(session);
}

// Keep Upright with a big head tilt: is the warp a pure rotation, or does it stretch the picture?
// Compares the warp with a real camera at the upright pose, using a real headset's lopsided FOV.
static void TestWarpGeometryAtLargeTilt(IDXGIAdapter* adapter) {
    puts("-- warp geometry at large head tilts");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1536;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11RenderTargetView> srcRtv;
    ComPtr<ID3D11ShaderResourceView> srcSrv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &src)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(src.Get(), nullptr, &srcRtv)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(src.Get(), nullptr, &srcSrv)));
    d.Width = 640;
    d.Height = 360;
    ComPtr<ID3D11Texture2D> out[2];
    ComPtr<ID3D11RenderTargetView> outRtv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), nullptr, &outRtv[i])));
    }
    pox::WarpRenderer warp;
    WorldScene scene;
    CHECK(warp.Init(device.Get()));
    CHECK(scene.Init(device.Get()));

    const pox::TanFov srcFov{-1.376f, 0.839f, 1.428f, -0.966f};  // measured from this headset's left eye
    const pox::TanFov outFov = pox::ComputeOutputFov(srcFov, 10.0f, true, 640.0f / 360.0f);
    const D3D11_VIEWPORT srcVp{0, 0, 1536, 1536, 0, 1};
    const D3D11_VIEWPORT outVp{0, 0, 640, 360, 0, 1};
    const float tilts[] = {0.0f, 30.0f, 60.0f, 90.0f};
    for (float tilt : tilts) {
        const pox::Quat head = pox::Mul(pox::FromAxisAngle(0, 1, 0, pox::Radians(25)), pox::FromAxisAngle(0, 0, 1, pox::Radians(tilt)));
        const pox::Quat upright = pox::RemoveRoll(head);
        scene.Draw(ctx.Get(), srcRtv.Get(), srcVp, head, srcFov);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, srcSrv.Get(), pox::ToMat3(pox::Mul(pox::Conj(head), upright)), outFov, srcFov, 1.0f, 1.0f);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        scene.Draw(ctx.Get(), outRtv[1].Get(), outVp, upright, outFov);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto warped = ReadBack(device.Get(), ctx.Get(), out[0].Get());
        const auto truth = ReadBack(device.Get(), ctx.Get(), out[1].Get());
        double total = 0;
        size_t counted = 0, black = 0;
        for (size_t i = 0; i < warped.size() && i < truth.size(); ++i) {
            if (warped[i].r == 0 && warped[i].g == 0 && warped[i].b == 0) {  // outside what the source image covers
                ++black;
                continue;
            }
            total += abs(warped[i].r - truth[i].r) + abs(warped[i].g - truth[i].g) + abs(warped[i].b - truth[i].b);
            ++counted;
        }
        const double err = counted ? total / (counted * 3.0) : 1e9;
        printf("   tilt %2.0f degrees: error against a real camera %.2f of 255, uncovered %.1f%%\n", tilt, err, 100.0 * black / std::max<size_t>(1, warped.size()));
        CHECK(err < 3.0);
    }
}

// Edge fill: the captured picture must come out exactly as without it, the uncovered area must no longer be black,
// and the fill must join the picture's edge without a visible step. Also with a picture that uses only part of its
// texture, where the unused part must not leak into the fill.
static void TestEdgeFill(IDXGIAdapter* adapter) {
    puts("-- edge fill");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1536;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11RenderTargetView> srcRtv;
    ComPtr<ID3D11ShaderResourceView> srcSrv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &src)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(src.Get(), nullptr, &srcRtv)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(src.Get(), nullptr, &srcSrv)));
    d.Width = 640;
    d.Height = 360;
    ComPtr<ID3D11Texture2D> out[2];
    ComPtr<ID3D11RenderTargetView> outRtv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), nullptr, &outRtv[i])));
    }
    pox::WarpRenderer warp;
    WorldScene scene;
    CHECK(warp.Init(device.Get()));
    CHECK(scene.Init(device.Get()));

    const pox::TanFov srcFov{-1.376f, 0.839f, 1.428f, -0.966f};
    const pox::TanFov outFov = pox::ComputeOutputFov(srcFov, 0.0f, true, 640.0f / 360.0f);
    const pox::Quat head = pox::FromAxisAngle(0, 1, 0, pox::Radians(10));
    // The stabilized camera lags 30 degrees behind and 8 below, so a wide strip is uncovered.
    const pox::Quat view = pox::Mul(head, pox::Mul(pox::FromAxisAngle(0, 1, 0, pox::Radians(30)), pox::FromAxisAngle(1, 0, 0, pox::Radians(-8))));
    const pox::Mat3 sourceFromOutput = pox::ToMat3(pox::Mul(pox::Conj(head), view));
    std::vector<Rgba> fullFill;  // the fill when the whole texture is used, to compare the partly used one against
    for (const float used : {1.0f, 0.75f}) {
        const float red[4] = {1, 0, 0, 1};
        ctx->ClearRenderTargetView(srcRtv.Get(), red);  // only shows if the unused part leaks in
        const float side = 1536.0f * used;
        scene.Draw(ctx.Get(), srcRtv.Get(), D3D11_VIEWPORT{0, 0, side, side, 0, 1}, head, srcFov);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, srcSrv.Get(), sourceFromOutput, outFov, srcFov, used, used, false);
        warp.Render(ctx.Get(), outRtv[1].Get(), 640, 360, srcSrv.Get(), sourceFromOutput, outFov, srcFov, used, used, true);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto plain = ReadBack(device.Get(), ctx.Get(), out[0].Get());
        const auto filled = ReadBack(device.Get(), ctx.Get(), out[1].Get());
        size_t inside = 0, outside = 0, outsideBlack = 0, insideDiffer = 0, seams = 0;
        double seamStep = 0, nearStep = 0, leak = 0;
        const auto isBlack = [](const auto& p) { return p.r == 0 && p.g == 0 && p.b == 0; };
        const auto step = [](const auto& a, const auto& b) { return (abs(a.r - b.r) + abs(a.g - b.g) + abs(a.b - b.b)) / 3.0; };
        for (size_t i = 0; i < plain.size() && i < filled.size(); ++i) {
            if (isBlack(plain[i])) {
                ++outside;
                if (isBlack(filled[i])) ++outsideBlack;
                // Red from the unused part would raise red against the fill made from the whole texture.
                // Fills made at two resolutions differ a little in every channel, so compare red with the others.
                if (!fullFill.empty())
                    leak += std::max(0, filled[i].r - fullFill[i].r) - 0.5 * (std::max(0, filled[i].g - fullFill[i].g) + std::max(0, filled[i].b - fullFill[i].b));
            } else {
                ++inside;
                if (step(plain[i], filled[i]) > 1.0) ++insideDiffer;
            }
        }
        // Along each row, compare the step across the picture's edge with the step between two inside neighbours.
        for (int y = 0; y < 360; ++y) {
            for (int x = 2; x < 638; ++x) {
                const size_t i = static_cast<size_t>(y) * 640 + x;
                if (!isBlack(plain[i - 1]) && !isBlack(plain[i - 2]) && isBlack(plain[i])) {  // edge on the right
                    seamStep += step(filled[i - 1], filled[i]);
                    nearStep += step(filled[i - 2], filled[i - 1]);
                    ++seams;
                }
                if (!isBlack(plain[i + 1]) && !isBlack(plain[i + 2]) && isBlack(plain[i])) {  // edge on the left
                    seamStep += step(filled[i + 1], filled[i]);
                    nearStep += step(filled[i + 2], filled[i + 1]);
                    ++seams;
                }
            }
        }
        const double seam = seams ? seamStep / seams : 1e9, insideStep = seams ? nearStep / seams : 0;
        const double redGain = outside ? leak / outside : 0;
        printf("   used %.0f%%: uncovered %.1f%%, still black %zu, picture changed %zu of %zu, extra red %.2f of 255, step at edge %.1f (inside %.1f)\n",
               used * 100.0f, 100.0 * outside / std::max<size_t>(1, plain.size()), outsideBlack, insideDiffer, inside, redGain, seam, insideStep);
        CHECK(outside > plain.size() / 10);  // the test really has an uncovered area
        CHECK(outsideBlack == 0);
        CHECK(insideDiffer <= inside / 10000);  // a few rounding differences in sampling at most
        CHECK(redGain < 2.0);
        CHECK(seams > 100 && seam < insideStep + 6.0);
        if (fullFill.empty()) fullFill = filled;
    }
}

// Both eyes, against a camera really placed at the main eye with the wider view.
// - Scenery far away: the other eye's strip matches the true view, and much less is uncovered than with one eye.
// - A wall 1 m away: the join search finds that depth, and the strip lines up with the true view much better than
//   without the search, which shows the eyes' separation as a visible shift.
static void TestBothEyesWarp(IDXGIAdapter* adapter) {
    puts("-- both eyes");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1024;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> eyeTex[2];
    ComPtr<ID3D11RenderTargetView> eyeRtv[2];
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &eyeTex[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(eyeTex[i].Get(), nullptr, &eyeRtv[i])));
        CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[i].Get(), nullptr, &eyeSrv[i])));
    }
    d.Width = 640;
    d.Height = 360;
    ComPtr<ID3D11Texture2D> out[3];
    ComPtr<ID3D11RenderTargetView> outRtv[3];
    for (int i = 0; i < 3; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), nullptr, &outRtv[i])));
    }
    WorldScene scene;
    CHECK(scene.Init(device.Get()));

    // This headset's measured left eye, and a mirror image of it for the right.
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 1.428f, -0.966f}, {-0.839f, 1.376f, 1.428f, -0.966f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    const D3D11_VIEWPORT eyeVp{0, 0, 1024, 1024, 0, 1};
    const D3D11_VIEWPORT outVp{0, 0, 640, 360, 0, 1};
    const auto isBlack = [](const Rgba& p) { return p.r == 0 && p.g == 0 && p.b == 0; };
    ID3D11RenderTargetView* none = nullptr;

    // Facing the wall with the view at the head, the wall's distance along the view is the same everywhere, so the
    // search can line it up exactly. Turned, with a slightly canted eye and the view lagging, the rotations are tested
    // and the wall's distance varies, so the join can only be lined up approximately.
    struct Case {
        float headYaw, cant, lagYaw, lagPitch;
        bool turned;
    };
    const Case cases[] = {{0, 0, 0, 0, false}, {20, 3, -12, 4, true}};
    for (const Case& cs : cases) {
    for (int mainEye : {0, 1}) {
        for (const float wall : {0.0f, 1.0f}) {
            const int otherEye = mainEye ^ 1;
            const pox::Quat head = pox::FromAxisAngle(0, 1, 0, pox::Radians(cs.headYaw));
            pox::Quat pose[2];
            float place[2][3];
            for (int e = 0; e < 2; ++e) {
                pose[e] = pox::Mul(head, pox::FromAxisAngle(0, 1, 0, pox::Radians(e == 0 ? cs.cant : -cs.cant)));  // canted outward
                pox::Apply(pox::ToMat3(head), pos[e], place[e]);
                scene.Draw(ctx.Get(), eyeRtv[e].Get(), eyeVp, pose[e], fov[e], place[e], wall);
            }
            ctx->OMSetRenderTargets(1, &none, nullptr);
            const pox::Quat view = pox::Mul(head, pox::Mul(pox::FromAxisAngle(0, 1, 0, pox::Radians(cs.lagYaw)), pox::FromAxisAngle(1, 0, 0, pox::Radians(cs.lagPitch))));

            pox::WarpRenderer::Eye main;
            main.srv = eyeSrv[mainEye].Get();
            main.fov = fov[mainEye];
            pox::WarpRenderer::SecondEye second;
            second.srv = eyeSrv[otherEye].Get();
            second.fov = fov[otherEye];
            const pox::TanFov covered = pox::PlaceEyes(pose[mainEye], place[mainEye], pose[otherEye], place[otherEye], view, &main, &second);
            const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);

            // 0: one eye, 1: both without the join search, 2: both with it. Repeated so the search settles.
            pox::WarpRenderer warp;
            CHECK(warp.Init(device.Get()));
            warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, false, nullptr);
            second.alignSeam = false;
            warp.Render(ctx.Get(), outRtv[1].Get(), 640, 360, main, outFov, false, &second);
            second.alignSeam = true;
            for (int k = 0; k < 40; ++k) warp.Render(ctx.Get(), outRtv[2].Get(), 640, 360, main, outFov, false, &second);
            const float found = warp.ReadSeamDepth(ctx.Get());
            float vigApplied = 0, vigMeasured = 0, joinShift = 0;
            CHECK(warp.ReadVignette(ctx.Get(), &vigApplied, &vigMeasured, &joinShift));
            CHECK(vigApplied == 0.0f);    // no vignette in this scene
            CHECK(joinShift <= 0.02f);    // and no darkened edge to move the join past
            ctx->OMSetRenderTargets(1, &none, nullptr);
            scene.Draw(ctx.Get(), outRtv[0].Get(), outVp, view, outFov, place[mainEye], wall);  // 0 holds the truth for now
            ctx->OMSetRenderTargets(1, &none, nullptr);

            // Redo the one-eye picture into a separate readback, since 0 now holds the truth.
            const auto truth = ReadBack(device.Get(), ctx.Get(), out[0].Get());
            warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, false, nullptr);
            ctx->OMSetRenderTargets(1, &none, nullptr);
            const auto single = ReadBack(device.Get(), ctx.Get(), out[0].Get());
            const auto plain = ReadBack(device.Get(), ctx.Get(), out[1].Get());
            const auto aligned = ReadBack(device.Get(), ctx.Get(), out[2].Get());

            size_t singleBlack = 0, bothBlack = 0, strip = 0, mainArea = 0;
            double plainErr = 0, alignedErr = 0, mainErr = 0;
            const auto err = [](const Rgba& a, const Rgba& b) { return (abs(a.r - b.r) + abs(a.g - b.g) + abs(a.b - b.b)) / 3.0; };
            for (size_t i = 0; i < truth.size(); ++i) {
                if (isBlack(single[i])) ++singleBlack;
                if (isBlack(aligned[i])) ++bothBlack;
                if (isBlack(single[i]) && !isBlack(aligned[i])) {  // only the other eye covers this
                    ++strip;
                    plainErr += err(plain[i], truth[i]);
                    alignedErr += err(aligned[i], truth[i]);
                } else if (!isBlack(single[i])) {
                    ++mainArea;
                    mainErr += err(aligned[i], truth[i]);
                }
            }
            const double n = static_cast<double>(std::max<size_t>(1, strip));
            printf("   %s, main eye %s, %s: uncovered %.1f%% with one eye, %.1f%% with both; strip error %.2f without the join search, %.2f with it; "
                   "main area %.2f; depth found %.2f /m; vignette %.3f, join moved in %.3f\n",
                   cs.turned ? "turned" : "facing", mainEye == 0 ? "left" : "right", wall > 0 ? "wall at 1 m" : "far scenery", 100.0 * singleBlack / truth.size(),
                   100.0 * bothBlack / truth.size(), plainErr / n, alignedErr / n, mainErr / std::max<size_t>(1, mainArea), found, vigMeasured, joinShift);
            CHECK(strip > truth.size() / 20);  // the other eye adds a real strip
            // With the view lagging to one side, part of the gap is where neither eye looks, so it can only shrink.
            CHECK(cs.turned ? bothBlack < singleBlack : bothBlack < singleBlack / 4);
            CHECK(mainErr / std::max<size_t>(1, mainArea) < 3.0);  // the main eye's area is still right, join included
            if (wall > 0) {
                CHECK(plainErr / n > 3 * alignedErr / n);  // without the search, the separation shows
                if (!cs.turned) {
                    CHECK(std::fabs(found - 1.0f) < 0.1f);
                    CHECK(alignedErr / n < 3.0);
                }
            } else {
                CHECK(found < 0.1f);
                CHECK(alignedErr / n < 3.0);
            }
        }
    }
    }
}

// A main eye whose picture darkens toward its inner edge, as a lens or the runtime's mask makes it, must not leave a
// dark bar where the other eye takes over.
static void TestDarkEdgeAtJoin(IDXGIAdapter* adapter) {
    puts("-- both eyes, main eye darker toward its edge");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1024;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> eyeTex[2];
    ComPtr<ID3D11RenderTargetView> eyeRtv[2];
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &eyeTex[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(eyeTex[i].Get(), nullptr, &eyeRtv[i])));
        CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[i].Get(), nullptr, &eyeSrv[i])));
    }
    d.Width = 640;
    d.Height = 360;
    ComPtr<ID3D11Texture2D> out[3];
    ComPtr<ID3D11RenderTargetView> outRtv[3];
    for (int i = 0; i < 3; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), nullptr, &outRtv[i])));
    }
    WorldScene scene;
    CHECK(scene.Init(device.Get()));
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 1.428f, -0.966f}, {-0.839f, 1.376f, 1.428f, -0.966f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    const D3D11_VIEWPORT eyeVp{0, 0, 1024, 1024, 0, 1};
    ID3D11RenderTargetView* none = nullptr;
    const auto isBlack = [](const Rgba& p) { return p.r == 0 && p.g == 0 && p.b == 0; };
    const auto light = [](const Rgba& p) { return 0.2126 * p.r + 0.7152 * p.g + 0.0722 * p.b; };

    // Edge conditions: width and brightness of a gradual darkening, then the width of a hard black mask. Only masks:
    // a gradual darkening toward the edge isn't in real eye pictures (measured on Blade & Sorcery, the main eye is as
    // bright as the other right up to its edge), and brightening to correct for it turned the noise between the two
    // eyes' views into a light band. A narrow mask stays inside the cross-fade; a wide one reaches past it, where only
    // the hand-over to the other eye covers it.
    // A game's own vignette around each picture's centre (Into the Radius 2 measured about 0.48) is a different matter:
    // it's the same everywhere, so the viewer measures it as a whole and undoes it in both eyes. Last, the same with
    // that turned off, to show the test sees the bar it leaves.
    struct EdgeCase {
        const char* name;
        float width, brightness, mask, vignette;
        bool undo;
    };
    const EdgeCase edgeCases[] = {{"black mask", 0.0f, 1.0f, 0.03f, 0.0f, true},
                                  {"wide black mask", 0.0f, 1.0f, 0.09f, 0.0f, true},
                                  {"vignette like Into the Radius 2", 0.0f, 1.0f, 0.0f, 0.48f, true},
                                  {"vignette and black mask", 0.0f, 1.0f, 0.03f, 0.48f, true},
                                  {"vignette, undoing it turned off", 0.0f, 1.0f, 0.0f, 0.48f, false}};
    for (const EdgeCase& ec : edgeCases)
    for (int mainEye : {0, 1}) {
        const int otherEye = mainEye ^ 1;
        // The main eye's inner edge faces the other eye: the right edge of the left eye, the left edge of the right.
        const float dim[4] = {mainEye == 0 ? 1.0f : -1.0f, std::max(ec.width, 1e-4f), ec.brightness, ec.mask};
        scene.Draw(ctx.Get(), eyeRtv[mainEye].Get(), eyeVp, pox::Quat{}, fov[mainEye], pos[mainEye], 0.0f, dim, false, ec.vignette);
        scene.Draw(ctx.Get(), eyeRtv[otherEye].Get(), eyeVp, pox::Quat{}, fov[otherEye], pos[otherEye], 0.0f, nullptr, false, ec.vignette);
        ctx->OMSetRenderTargets(1, &none, nullptr);

        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[mainEye].Get();
        main.fov = fov[mainEye];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[otherEye].Get();
        second.fov = fov[otherEye];
        second.undoVignette = ec.undo;
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], pox::Quat{}, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, false, nullptr);
        // The vignette is followed slowly (about a second at a monitor's rate), so give it time to settle.
        for (int k = 0; k < (ec.vignette > 0 ? 500 : 10); ++k) warp.Render(ctx.Get(), outRtv[1].Get(), 640, 360, main, outFov, false, &second);
        float applied = -1, measured = -1;
        CHECK(warp.ReadVignette(ctx.Get(), &applied, &measured));
        ctx->OMSetRenderTargets(1, &none, nullptr);
        scene.Draw(ctx.Get(), outRtv[2].Get(), D3D11_VIEWPORT{0, 0, 640, 360, 0, 1}, pox::Quat{}, outFov, pos[mainEye]);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto single = ReadBack(device.Get(), ctx.Get(), out[0].Get());
        const auto both = ReadBack(device.Get(), ctx.Get(), out[1].Get());
        const auto truth = ReadBack(device.Get(), ctx.Get(), out[2].Get());

        // Next to the join: main-eye pixels within 50 output pixels of where the main eye ends.
        double darker = 0, worstColumn = 0, brightestColumn = 0;
        size_t n = 0;
        std::vector<double> columnDark(640, 0.0);
        std::vector<int> columnCount(640, 0);
        for (int y = 0; y < 360; ++y) {
            int edgeX = -1;
            for (int x = 1; x < 640; ++x) {
                const size_t i = static_cast<size_t>(y) * 640 + x;
                if (isBlack(single[i]) != isBlack(single[i - 1])) edgeX = isBlack(single[i]) ? x - 1 : x;
            }
            if (edgeX < 0) continue;
            for (int x = std::max(0, edgeX - 50); x <= std::min(639, edgeX + 50); ++x) {
                const size_t i = static_cast<size_t>(y) * 640 + x;
                if (isBlack(single[i])) continue;
                const double dk = light(truth[i]) - light(both[i]);
                darker += dk;
                columnDark[x] += dk;
                ++columnCount[x];
                ++n;
            }
        }
        for (int x = 0; x < 640; ++x) {
            if (columnCount[x] <= 50) continue;
            worstColumn = std::max(worstColumn, columnDark[x] / columnCount[x]);
            brightestColumn = std::max(brightestColumn, -columnDark[x] / columnCount[x]);
        }
        printf("   %s, main eye %s: next to the join, %.2f darker than the true view on average; worst column %.2f darker, %.2f brighter (of 255); "
               "vignette measured %.3f, undone %.3f\n",
               ec.name, mainEye == 0 ? "left" : "right", n ? darker / n : 0.0, worstColumn, brightestColumn, measured, applied);
        CHECK(n > 1000);
        if (!ec.undo) {  // the bar the vignette leaves when it isn't undone
            CHECK(worstColumn > 8.0 || brightestColumn > 8.0);
            continue;
        }
        CHECK(std::fabs(darker / std::max<size_t>(1, n)) < 3.0);
        CHECK(worstColumn < 8.0);
        CHECK(brightestColumn < 8.0);  // no light bar either
        if (ec.vignette > 0) CHECK(std::fabs(applied - ec.vignette) < 0.06);
        else CHECK(applied == 0.0f);
    }
}

// The other eye's own black mask, on its far side, comes into view when the view lags behind a fast turn. With blur
// fill on it must be filled from the picture around it like the rest of the uncovered area, not shown as black.
static void TestMaskFill(IDXGIAdapter* adapter) {
    puts("-- both eyes, the other eye's black mask in view: filled, not black");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1024;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> eyeTex[2], out[2];
    ComPtr<ID3D11RenderTargetView> eyeRtv[2], outRtv[2];
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &eyeTex[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(eyeTex[i].Get(), nullptr, &eyeRtv[i])));
        CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[i].Get(), nullptr, &eyeSrv[i])));
    }
    d.Width = 640;
    d.Height = 360;
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), nullptr, &outRtv[i])));
    }
    WorldScene scene;
    CHECK(scene.Init(device.Get()));
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 0.966f, -1.428f}, {-0.839f, 1.376f, 0.966f, -1.428f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    const D3D11_VIEWPORT eyeVp{0, 0, 1024, 1024, 0, 1};
    ID3D11RenderTargetView* none = nullptr;
    const auto light = [](const Rgba& p) { return 0.2126 * p.r + 0.7152 * p.g + 0.0722 * p.b; };
    for (int mainEye : {0, 1}) {
        const int otherEye = mainEye ^ 1;
        // The other eye's far side: the left edge of the left eye, the right edge of the right eye. A 12% black mask.
        const float dim[4] = {otherEye == 0 ? -1.0f : 1.0f, 1e-4f, 1.0f, 0.12f};
        scene.Draw(ctx.Get(), eyeRtv[mainEye].Get(), eyeVp, pox::Quat{}, fov[mainEye], pos[mainEye]);
        scene.Draw(ctx.Get(), eyeRtv[otherEye].Get(), eyeVp, pox::Quat{}, fov[otherEye], pos[otherEye], 0.0f, dim);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        // The view lags 30° toward the other eye's side, so its far edge and mask are well inside the picture.
        const pox::Quat view = pox::FromAxisAngle(0, 1, 0, pox::Radians(otherEye == 0 ? 30.0f : -30.0f));
        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[mainEye].Get();
        main.fov = fov[mainEye];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[otherEye].Get();
        second.fov = fov[otherEye];
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], view, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        for (int k = 0; k < 10; ++k) warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, true, &second);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        scene.Draw(ctx.Get(), outRtv[1].Get(), D3D11_VIEWPORT{0, 0, 640, 360, 0, 1}, view, outFov, pos[mainEye]);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto filled = ReadBack(device.Get(), ctx.Get(), out[0].Get());
        const auto truth = ReadBack(device.Get(), ctx.Get(), out[1].Get());
        // The same view with no mask in the other eye: the edge fill alone (which fades farther out, by design).
        scene.Draw(ctx.Get(), eyeRtv[otherEye].Get(), eyeVp, pox::Quat{}, fov[otherEye], pos[otherEye]);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        pox::WarpRenderer plainWarp;
        CHECK(plainWarp.Init(device.Get()));
        for (int k = 0; k < 10; ++k) plainWarp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, true, &second);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto unmasked = ReadBack(device.Get(), ctx.Get(), out[0].Get());
        size_t black = 0;
        double outLight = 0, plainLight = 0, truthLight = 0;
        for (size_t i = 0; i < filled.size(); ++i) {
            if (light(filled[i]) < 4 && light(truth[i]) > 20) ++black;
            outLight += light(filled[i]);
            plainLight += light(unmasked[i]);
            truthLight += light(truth[i]);
        }
        printf("   main eye %s: %zu black pixels where the scene isn't black; brightness %.0f%% of the true view, %.0f%% without the mask\n",
               mainEye == 0 ? "left" : "right", black, 100.0 * outLight / std::max(truthLight, 1.0), 100.0 * plainLight / std::max(truthLight, 1.0));
        CHECK(black < filled.size() / 1000);
        CHECK(outLight > 0.97 * plainLight);  // the mask filled about as brightly as picture would have been
    }
}

// Pictures more than twice as fine as the output are copied at half size. That has to give what a drawing four times
// finer gives when it's averaged down: the scene, the join, the fill and the masks alike. Changing the output's size
// switches between half and full size, which must not disturb anything.
static void TestHalfSizeCopy(IDXGIAdapter* adapter) {
    puts("-- both eyes, drawn at less than half their size");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    constexpr UINT kEye = 2048, kW = 640, kH = 360, kFiner = 4;
    // Typeless pictures read as sRGB, as games' are: averaging them has to happen in linear light.
    D3D11_TEXTURE2D_DESC d{};
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11Texture2D> eyeTex[2], out[2];
    ComPtr<ID3D11RenderTargetView> eyeRtv[2], outRtv[2];
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
    for (int i = 0; i < 2; ++i) {
        d.Width = d.Height = kEye;
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &eyeTex[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(eyeTex[i].Get(), &rd, &eyeRtv[i])));
        CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[i].Get(), &sd, &eyeSrv[i])));
        d.Width = i == 0 ? kW : kW * kFiner;
        d.Height = i == 0 ? kH : kH * kFiner;
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), &rd, &outRtv[i])));
    }
    WorldScene scene;
    CHECK(scene.Init(device.Get()));
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 0.966f, -1.428f}, {-0.839f, 1.376f, 0.966f, -1.428f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    const D3D11_VIEWPORT eyeVp{0, 0, static_cast<float>(kEye), static_cast<float>(kEye), 0, 1};
    ID3D11RenderTargetView* none = nullptr;
    for (int e = 0; e < 2; ++e) {
        const float dim[4] = {e == 0 ? -1.0f : 1.0f, 1e-4f, 1.0f, 0.12f};  // a black mask on each eye's outer side
        scene.Draw(ctx.Get(), eyeRtv[e].Get(), eyeVp, pox::Quat{}, fov[e], pos[e], 3.0f, dim, true);
    }
    ctx->OMSetRenderTargets(1, &none, nullptr);
    const auto linear = [](uint8_t v) { return v <= 10 ? v / 255.0 / 12.92 : std::pow((v / 255.0 + 0.055) / 1.055, 2.4); };
    const auto stored = [](double l) { return static_cast<uint8_t>(std::lround(255 * (l <= 0.0031308 ? 12.92 * l : 1.055 * std::pow(l, 1 / 2.4) - 0.055))); };
    for (const float turned : {0.0f, 35.0f}) {  // straight ahead, and with the masks and the fill in view
        const pox::Quat view = pox::FromAxisAngle(0, 1, 0, pox::Radians(turned));
        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[0].Get();
        main.fov = fov[0];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[1].Get();
        second.fov = fov[1];
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[0], pox::Quat{}, pos[1], view, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, static_cast<float>(kW) / kH);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        const auto draw = [&](int target, int times) {
            const UINT k = target == 0 ? 1 : kFiner;
            for (int i = 0; i < times; ++i) warp.Render(ctx.Get(), outRtv[target].Get(), kW * k, kH * k, main, outFov, true, &second);
            ctx->OMSetRenderTargets(1, &none, nullptr);
            CHECK(warp.CopiedAtHalf() == (target == 0));
            return ReadBack(device.Get(), ctx.Get(), out[target].Get());
        };
        const auto first = draw(0, 90);
        const auto fine = draw(1, 90);
        const auto again = draw(0, 1);
        std::vector<Rgba> truth(first.size());
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                double sum[3] = {};
                for (UINT j = 0; j < kFiner * kFiner; ++j) {
                    const Rgba& p = fine[static_cast<size_t>(y * kFiner + j / kFiner) * kW * kFiner + x * kFiner + j % kFiner];
                    sum[0] += linear(p.r);
                    sum[1] += linear(p.g);
                    sum[2] += linear(p.b);
                }
                const double n = kFiner * kFiner;
                truth[static_cast<size_t>(y) * kW + x] = Rgba{stored(sum[0] / n), stored(sum[1] / n), stored(sum[2] / n), 255};
            }
        }
        // Also with both averaged over blocks of 8 x 8, where the finest grain no longer counts: a wrong mip level or
        // averaging in the wrong light shows there.
        const auto blocks = [&](const std::vector<Rgba>& from) {
            std::vector<Rgba> to;
            for (UINT y = 0; y + 8 <= kH; y += 8) {
                for (UINT x = 0; x + 8 <= kW; x += 8) {
                    double sum[3] = {};
                    for (UINT j = 0; j < 64; ++j) {
                        const Rgba& p = from[static_cast<size_t>(y + j / 8) * kW + x + j % 8];
                        sum[0] += linear(p.r);
                        sum[1] += linear(p.g);
                        sum[2] += linear(p.b);
                    }
                    to.push_back(Rgba{stored(sum[0] / 64), stored(sum[1] / 64), stored(sum[2] / 64), 255});
                }
            }
            return to;
        };
        const double error = MeanDiff(first, truth), coarse = MeanDiff(blocks(first), blocks(truth)), back = MeanDiff(first, again);
        printf("   turned %.0f degrees: error against a drawing 4 times finer %.2f of 255, %.2f in blocks; after switching to it and back %.3f\n", turned, error,
               coarse, back);
        CHECK(error < 0.6);
        CHECK(coarse < 0.15);
        CHECK(back < 0.015);
    }
}

// What The Midnight Walk's pictures have: a slanted black mask at the outer corner, a rim about 1% wide drawn half as
// bright, and slightly different colours in the two eyes. The scene is one flat colour, so in the output, turned to
// where the pictures end, nothing may change abruptly: not at the mask, the rim, the fill or the join.
static void TestNoLinesInFill(IDXGIAdapter* adapter) {
    puts("-- both eyes, slanted mask, dark rim and a colour difference: no lines");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    const int size = 2048, rim = 16;
    ComPtr<ID3D11Texture2D> eyeTex[2], out;
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
    ComPtr<ID3D11RenderTargetView> outRtv;
    for (int eye = 0; eye < 2; ++eye) {
        std::vector<uint32_t> px(static_cast<size_t>(size) * size);
        for (int y = 0; y < size; ++y) {
            const int mask = std::max(0, 300 - y / 3);  // from the outer top corner down to 0 at 900
            for (int x = 0; x < size; ++x) {
                const int outer = (eye == 0 ? x : size - 1 - x) - mask, inner = eye == 0 ? size - 1 - x : x;
                const int in = std::min({outer, inner, y, size - 1 - y});
                if (outer < 0) continue;  // black
                const float k = in < rim ? 0.4f + 0.6f * in / rim : 1.0f;
                const uint32_t r = static_cast<uint32_t>((eye == 0 ? 138 : 120) * k), g = static_cast<uint32_t>(120 * k);
                px[static_cast<size_t>(y) * size + x] = 0xff000000u | g << 16 | g << 8 | r;
            }
        }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = d.Height = size;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA data{px.data(), size * 4, 0};
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, &data, &eyeTex[eye])));
        CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[eye].Get(), nullptr, &eyeSrv[eye])));
        d.Width = 640;
        d.Height = 360;
        d.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (eye == 0) {
            CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out)));
            CHECK(SUCCEEDED(device->CreateRenderTargetView(out.Get(), nullptr, &outRtv)));
        }
    }
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 0.966f, -1.428f}, {-0.839f, 1.376f, 0.966f, -1.428f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    for (int mainEye : {0, 1})
    for (float turn : {0.0f, 25.0f}) {
        const int otherEye = mainEye ^ 1;
        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[mainEye].Get();
        main.fov = fov[mainEye];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[otherEye].Get();
        second.fov = fov[otherEye];
        const pox::Quat view = pox::FromAxisAngle(0, 1, 0, pox::Radians(otherEye == 0 ? turn : -turn));
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], view, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        for (int k = 0; k < 300; ++k) warp.Render(ctx.Get(), outRtv.Get(), 640, 360, main, outFov, true, &second);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto image = ReadBack(device.Get(), ctx.Get(), out.Get());
        int step = 0, atX = 0, atY = 0;
        const auto apart = [](const Rgba& a, const Rgba& b) { return std::max({abs(a.r - b.r), abs(a.g - b.g), abs(a.b - b.b)}); };
        for (int y = 1; y < 360; ++y) {
            for (int x = 1; x < 640; ++x) {
                const size_t i = static_cast<size_t>(y) * 640 + x;
                const int s = std::max(apart(image[i], image[i - 1]), apart(image[i], image[i - 640]));
                if (s > step) { step = s; atX = x; atY = y; }
            }
        }
        printf("   main eye %s, turned %.0f: largest step between neighbouring pixels %d of 255, at %d, %d\n", mainEye == 0 ? "left" : "right", turn, step, atX, atY);
        CHECK(step <= 5);
    }
}

// A Valve Index's lens mask is round and covers a fifth of the picture, and glows leak a little light into it. SteamVR says
// what shape it has. Neither the mask nor the join along its curved edge may show, and a game that doesn't draw the mask
// must look as it would without knowing the shape.
static void TestRoundLensMask(IDXGIAdapter* adapter) {
    puts("-- both eyes, a round lens mask with light leaked into it: not seen");
    // The shape comes as triangles, with y up: here one in the lower left corner.
    const float corner[6] = {0, 0, 0.4f, 0, 0, 0.4f};
    const pox::LensMask cut = pox::LensMaskFrom(corner, 1);
    CHECK(cut.reach.size() == 2 * pox::LensMask::kRows);
    CHECK(cut.reach[0] == 0 && cut.reach[1] == 1);
    CHECK(std::fabs(cut.reach[2 * (pox::LensMask::kRows - 1)] - 0.4f) < 0.01f && cut.reach[2 * pox::LensMask::kRows - 1] == 1);
    CHECK(pox::LensMaskFrom(nullptr, 0).reach.empty());

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    const int size = 1024;
    pox::LensMask lens;
    for (int r = 0; r < pox::LensMask::kRows; ++r) {
        const float y = ((r + 0.5f) / pox::LensMask::kRows - 0.5f) / 0.5f, half = 0.45f * std::sqrt(std::max(0.0f, 1 - y * y));
        lens.reach.push_back(0.5f - half);
        lens.reach.push_back(0.5f + half);
    }
    // How bright the mask is: black, a faint leak, a torch right behind its edge, or a game that doesn't draw it.
    enum Kind { Black, Leaky, Torch, Whole, kKinds };
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2][kKinds];
    for (int eye = 0; eye < 2; ++eye)
        for (int kind = 0; kind < kKinds; ++kind) {
            std::vector<uint32_t> px(static_cast<size_t>(size) * size);
            for (int y = 0; y < size; ++y)
                for (int x = 0; x < size; ++x) {
                    const float u = (x + 0.5f) / size - 0.5f, v = (y + 0.5f) / size - 0.5f;
                    const bool seen = kind == Whole || (u / 0.45f) * (u / 0.45f) + (v / 0.5f) * (v / 0.5f) < 1;
                    // The torch is on the right, where the right eye's mask is. It reaches a fifth of the mask.
                    const float torch = std::max(0.0f, 1 - std::hypot(u - 0.47f, v) / 0.3f);
                    const uint32_t leak = kind == Leaky ? 3 : kind == Torch ? static_cast<uint32_t>(200 * torch) : 0;
                    const uint32_t r = seen ? (eye == 0 ? 130 : 120) : leak, g = seen ? 120 : leak;
                    px[static_cast<size_t>(y) * size + x] = 0xff000000u | g << 16 | g << 8 | r;
                }
            D3D11_TEXTURE2D_DESC d{};
            d.Width = d.Height = size;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA data{px.data(), size * 4, 0};
            ComPtr<ID3D11Texture2D> tex;
            CHECK(SUCCEEDED(device->CreateTexture2D(&d, &data, &tex)));
            CHECK(SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &eyeSrv[eye][kind])));
        }
    D3D11_TEXTURE2D_DESC od{};
    od.Width = 640;
    od.Height = 360;
    od.MipLevels = od.ArraySize = 1;
    od.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    od.SampleDesc.Count = 1;
    od.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> out;
    ComPtr<ID3D11RenderTargetView> outRtv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&od, nullptr, &out)) && SUCCEEDED(device->CreateRenderTargetView(out.Get(), nullptr, &outRtv)));

    const pox::TanFov fov[2] = {{-1.536f, 1.051f, 1.407f, -1.407f}, {-1.051f, 1.536f, 1.407f, -1.407f}};  // an Index
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    for (int mainEye : {0, 1}) {
        const int otherEye = mainEye ^ 1;
        const auto draw = [&](Kind first, Kind then, bool known, bool both = true, float turn = 0) {
            pox::WarpRenderer::Eye main;
            pox::WarpRenderer::SecondEye second;
            main.fov = fov[mainEye];
            second.fov = fov[otherEye];
            main.lens = second.lens = known ? &lens : nullptr;
            const pox::Quat view = pox::FromAxisAngle(0, 1, 0, pox::Radians(turn));
            const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], view, &main, &second);
            const pox::TanFov outFov = pox::ComputeOutputFov(both ? covered : main.fov, 0.0f, true, 640.0f / 360.0f);
            pox::WarpRenderer warp;
            CHECK(warp.Init(device.Get()));
            for (int k = 0; k < 300; ++k) {
                const Kind kind = k < 3 ? first : then;
                main.srv = eyeSrv[mainEye][kind].Get();
                second.srv = eyeSrv[otherEye][kind].Get();
                warp.Render(ctx.Get(), outRtv.Get(), 640, 360, main, outFov, true, both ? &second : nullptr);
            }
            ID3D11RenderTargetView* none = nullptr;
            ctx->OMSetRenderTargets(1, &none, nullptr);
            return ReadBack(device.Get(), ctx.Get(), out.Get());
        };
        for (const bool known : {false, true})
            for (const Kind then : {Black, Leaky}) {
                const auto image = draw(Leaky, then, known);
                int step = 0, darkest = 255;
                for (int y = 1; y < 360; ++y)
                    for (int x = 1; x < 640; ++x) {
                        const size_t i = static_cast<size_t>(y) * 640 + x;
                        darkest = std::min<int>(darkest, image[i].g);
                        for (const size_t n : {i - 1, i - 640}) step = std::max({step, abs(image[i].r - image[n].r), abs(image[i].g - image[n].g)});
                    }
                printf("   main eye %s, shape %s, light in the mask %s: largest step %d of 255, darkest %d of 120\n", mainEye == 0 ? "left" : "right",
                       known ? "known" : "not known", then == Leaky ? "all the time" : "at first", step, darkest);
                if (known) CHECK(step <= 5 && darkest >= 70);  // the fill gets a third darker far out, by design
            }
        // Also with one eye, turned either way, and with a torch behind the mask.
        for (const bool both : {false, true})
            for (const Kind kind : {Leaky, Torch})
                for (const float turn : {-15.0f, 0.0f, 15.0f}) {
                    const auto image = draw(kind, kind, true, both, turn);
                    int step = 0, darkest = 255;
                    for (int y = 1; y < 360; ++y)
                        for (int x = 1; x < 640; ++x) {
                            const size_t i = static_cast<size_t>(y) * 640 + x;
                            darkest = std::min<int>(darkest, image[i].g);
                            for (const size_t n : {i - 1, i - 640}) step = std::max({step, abs(image[i].r - image[n].r), abs(image[i].g - image[n].g)});
                        }
                    printf("   main eye %s, %s, %s, turned %.0f: largest step %d of 255, darkest %d of 120\n", mainEye == 0 ? "left" : "right",
                           both ? "both eyes" : "one eye", kind == Torch ? "a torch behind the mask" : "a faint leak", turn, step, darkest);
                    CHECK(step <= 5 && darkest >= 60);
                }
        const auto with = draw(Whole, Whole, true), without = draw(Whole, Whole, false);
        int differ = 0;
        for (size_t i = 0; i < with.size(); ++i) differ = std::max({differ, abs(with[i].r - without[i].r), abs(with[i].g - without[i].g), abs(with[i].b - without[i].b)});
        printf("   main eye %s, a game without the mask: at most %d of 255 different from not knowing the shape\n", mainEye == 0 ? "left" : "right", differ);
        CHECK(differ == 0);
    }
}

// A game draws the glow around a light from what each eye sees, so near the join it can be a lot brighter in one eye. One
// correction per height can't follow that. The join mustn't show as an edge in the glow.
static void TestGlowAtJoin(IDXGIAdapter* adapter) {
    puts("-- both eyes, a glow at the join that's brighter in one eye: no edge");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    const int size = 2048;
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 0.966f, -1.428f}, {-0.839f, 1.376f, 0.966f, -1.428f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 640;
    d.Height = 360;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> out;
    ComPtr<ID3D11RenderTargetView> outRtv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(out.Get(), nullptr, &outRtv)));
    double alike = 0;  // how sharp the glow is by itself: the strongest edge with the same glow in both eyes
    for (int mainEye : {0, 1})
    for (float mainGlow : {80.0f, 50.0f, 65.0f, 95.0f, 130.0f}) {
        const int otherEye = mainEye ^ 1;
        ComPtr<ID3D11Texture2D> eyeTex[2];
        ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
        const float centre = mainEye == 0 ? 0.839f : -0.839f;  // where the main eye's picture ends
        for (int eye = 0; eye < 2; ++eye) {
            std::vector<uint32_t> px(static_cast<size_t>(size) * size);
            const float glow = eye == mainEye ? mainGlow : 80.0f;
            for (int y = 0; y < size; ++y) {
                for (int x = 0; x < size; ++x) {
                    const float tx = fov[eye].left + (x + 0.5f) / size * (fov[eye].right - fov[eye].left) - centre;
                    const float ty = fov[eye].up + (y + 0.5f) / size * (fov[eye].down - fov[eye].up);
                    // Dithered, so 8-bit steps don't count as edges.
                    const float v = 60 + glow * std::exp(-(tx * tx + ty * ty) / (2 * 0.12f * 0.12f)) + ((x * 7 + y * 13) % 16) / 16.0f;
                    const uint32_t r = static_cast<uint32_t>(v), b = static_cast<uint32_t>(v * 0.6f);
                    px[static_cast<size_t>(y) * size + x] = 0xff000000u | b << 16 | r << 8 | r;
                }
            }
            D3D11_TEXTURE2D_DESC e = d;
            e.Width = e.Height = size;
            e.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA data{px.data(), size * 4, 0};
            CHECK(SUCCEEDED(device->CreateTexture2D(&e, &data, &eyeTex[eye])));
            CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[eye].Get(), nullptr, &eyeSrv[eye])));
        }
        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[mainEye].Get();
        main.fov = fov[mainEye];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[otherEye].Get();
        second.fov = fov[otherEye];
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], pox::Quat{}, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        for (int k = 0; k < 300; ++k) warp.Render(ctx.Get(), outRtv.Get(), 640, 360, main, outFov, true, &second);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto image = ReadBack(device.Get(), ctx.Get(), out.Get());
        // An edge: the brightness changes more over 16 pixels than it does over the 16 on either side.
        double worst = 0;
        int atX = 0, atY = 0;
        const auto mean = [&](int x, int y) {
            double total = 0;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) total += image[static_cast<size_t>(y + dy) * 640 + x + dx].g;
            return total / 25;
        };
        for (int y = 4; y < 356; y += 4) {
            for (int x = 40; x < 600; x += 2) {
                const double a = mean(x - 24, y), b = mean(x - 8, y), c = mean(x + 8, y), e = mean(x + 24, y);
                const double edge = std::fabs((c - b) - 0.5 * ((b - a) + (e - c)));
                if (edge > worst) { worst = edge; atX = x; atY = y; }
            }
        }
        printf("   main eye %s, its glow %.0f against 80: strongest edge %.1f of 255, at %d, %d\n", mainEye == 0 ? "left" : "right", mainGlow, worst, atX, atY);
        if (mainGlow == 80.0f) alike = worst;
        else CHECK(worst < 1.25 * alike * std::max(1.0f, mainGlow / 80.0f));
    }
}

// A near post stands in a different place in each eye. Beside the join, that mustn't be taken for a difference in light:
// it once drew light and dark stripes next to tree trunks (Into the Radius 2). The even sky around it must stay even.
static void TestNearPostByJoin(IDXGIAdapter* adapter) {
    puts("-- both eyes, a near post beside the join: no stripes next to it");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    const int size = 2048;
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 0.966f, -1.428f}, {-0.839f, 1.376f, 0.966f, -1.428f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 640;
    d.Height = 360;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> out;
    ComPtr<ID3D11RenderTargetView> outRtv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(out.Get(), nullptr, &outRtv)));
    for (int mainEye : {0, 1}) {
        const int otherEye = mainEye ^ 1;
        const float inward = mainEye == 0 ? -1.0f : 1.0f;
        const float postAt = 0.839f * -inward + inward * 0.3f, metres = 0.6f;  // as the main eye sees it
        ComPtr<ID3D11Texture2D> eyeTex[2];
        ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
        for (int eye = 0; eye < 2; ++eye) {
            const float centre = postAt + (pos[mainEye][0] - pos[eye][0]) / metres;
            std::vector<uint32_t> px(static_cast<size_t>(size) * size);
            for (int y = 0; y < size; ++y) {
                for (int x = 0; x < size; ++x) {
                    const float tx = fov[eye].left + (x + 0.5f) / size * (fov[eye].right - fov[eye].left);
                    const uint32_t v = std::fabs(tx - centre) < 0.04f && y > size / 3 && y < 2 * size / 3 ? 10 : 150;
                    px[static_cast<size_t>(y) * size + x] = 0xff000000u | v << 16 | v << 8 | v;
                }
            }
            D3D11_TEXTURE2D_DESC e = d;
            e.Width = e.Height = size;
            e.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA data{px.data(), size * 4, 0};
            CHECK(SUCCEEDED(device->CreateTexture2D(&e, &data, &eyeTex[eye])));
            CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[eye].Get(), nullptr, &eyeSrv[eye])));
        }
        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[mainEye].Get();
        main.fov = fov[mainEye];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[otherEye].Get();
        second.fov = fov[otherEye];
        second.alignSeam = false;  // as when the join lines up on something farther away: the post itself isn't lined up
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], pox::Quat{}, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        for (int k = 0; k < 300; ++k) warp.Render(ctx.Get(), outRtv.Get(), 640, 360, main, outFov, true, &second);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto image = ReadBack(device.Get(), ctx.Get(), out.Get());
        int worst = 0, atX = 0, atY = 0;
        for (int y = 2; y < 358; ++y) {
            for (int x = 2; x < 638; ++x) {
                const float tx = outFov.left + (x + 0.5f) / 640 * (outFov.right - outFov.left);
                if (std::fabs(tx - postAt) < 0.055f) continue;  // the post and its soft edge
                const int off = std::abs(image[static_cast<size_t>(y) * 640 + x].g - 150);
                if (off > worst) { worst = off; atX = x; atY = y; }
            }
        }
        printf("   main eye %s: the sky is at most %d of 255 off, at %d, %d\n", mainEye == 0 ? "left" : "right", worst, atX, atY);
        CHECK(worst <= 3);
    }
}

// Deep shadow can be exactly black, like the runtime's lens mask. It must stay black: taking it for the mask let the
// other eye's shifted picture show through the middle of the main eye's (doubled stairs in Into the Radius 2). The
// mask itself, at the picture's edge, must still be filled.
static void TestBlackShadows(IDXGIAdapter* adapter) {
    puts("-- both eyes, exactly black shadows: kept, while the lens mask is still filled");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1024;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> eyeTex[2], out[2];
    ComPtr<ID3D11RenderTargetView> eyeRtv[2], outRtv[2];
    ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &eyeTex[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(eyeTex[i].Get(), nullptr, &eyeRtv[i])));
        CHECK(SUCCEEDED(device->CreateShaderResourceView(eyeTex[i].Get(), nullptr, &eyeSrv[i])));
    }
    d.Width = 640;
    d.Height = 360;
    for (int i = 0; i < 2; ++i) {
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &out[i])));
        CHECK(SUCCEEDED(device->CreateRenderTargetView(out[i].Get(), nullptr, &outRtv[i])));
    }
    WorldScene scene;
    CHECK(scene.Init(device.Get()));
    const pox::TanFov fov[2] = {{-1.376f, 0.839f, 0.966f, -1.428f}, {-0.839f, 1.376f, 0.966f, -1.428f}};
    const float pos[2][3] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};
    const D3D11_VIEWPORT eyeVp{0, 0, 1024, 1024, 0, 1};
    ID3D11RenderTargetView* none = nullptr;
    const auto light = [](const Rgba& p) { return 0.2126 * p.r + 0.7152 * p.g + 0.0722 * p.b; };
    for (int mainEye : {0, 1})
    for (const bool align : {false, true}) {
        const int otherEye = mainEye ^ 1;
        // A wall 1 m away: unaligned, the other eye's picture is far off, so any of it showing through stands out.
        // The main eye has a black mask at its inner edge.
        const float dim[4] = {mainEye == 0 ? 1.0f : -1.0f, 1e-4f, 1.0f, 0.05f};
        const auto drawEyes = [&](const pox::Quat& head) {
            scene.Draw(ctx.Get(), eyeRtv[mainEye].Get(), eyeVp, head, fov[mainEye], pos[mainEye], 1.0f, dim, false, 0.0f, true);
            scene.Draw(ctx.Get(), eyeRtv[otherEye].Get(), eyeVp, head, fov[otherEye], pos[otherEye], 1.0f, nullptr, false, 0.0f, true);
            ctx->OMSetRenderTargets(1, &none, nullptr);
        };
        drawEyes(pox::Quat{});
        pox::WarpRenderer::Eye main;
        main.srv = eyeSrv[mainEye].Get();
        main.fov = fov[mainEye];
        pox::WarpRenderer::SecondEye second;
        second.srv = eyeSrv[otherEye].Get();
        second.fov = fov[otherEye];
        second.alignSeam = align;
        const pox::TanFov covered = pox::PlaceEyes(pox::Quat{}, pos[mainEye], pox::Quat{}, pos[otherEye], pox::Quat{}, &main, &second);
        const pox::TanFov outFov = pox::ComputeOutputFov(covered, 0.0f, true, 640.0f / 360.0f);
        pox::WarpRenderer warp;
        CHECK(warp.Init(device.Get()));
        // A shadow touching the picture's side looks like mask until that spot has been lit once, so look around a
        // little first, as a player does all the time.
        for (int k = 0; k < 24; ++k) {
            drawEyes(pox::FromAxisAngle(0, 1, 0, pox::Radians(12.0f * std::sin(k * 0.5f))));
            warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, true, &second);
            ctx->OMSetRenderTargets(1, &none, nullptr);
        }
        drawEyes(pox::Quat{});
        for (int k = 0; k < 40; ++k) warp.Render(ctx.Get(), outRtv[0].Get(), 640, 360, main, outFov, true, &second);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        scene.Draw(ctx.Get(), outRtv[1].Get(), D3D11_VIEWPORT{0, 0, 640, 360, 0, 1}, pox::Quat{}, outFov, pos[mainEye], 1.0f, nullptr, false, 0.0f, true);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto both = ReadBack(device.Get(), ctx.Get(), out[0].Get());
        const auto truth = ReadBack(device.Get(), ctx.Get(), out[1].Get());
        // The main eye alone: what its own picture shows at each point, half-shadow pixels at a shadow's edge included.
        pox::WarpRenderer plainWarp;
        CHECK(plainWarp.Init(device.Get()));
        plainWarp.Render(ctx.Get(), outRtv[1].Get(), 640, 360, main, outFov, false, nullptr);
        ctx->OMSetRenderTargets(1, &none, nullptr);
        const auto alone = ReadBack(device.Get(), ctx.Get(), out[1].Get());
        // Well inside the main eye: shadows stay black. In its mask: something is drawn where the scene is lit.
        size_t shadow = 0, lit = 0, maskLit = 0, maskBlack = 0;
        for (int y = 0; y < 360; ++y)
            for (int x = 0; x < 640; ++x) {
                const size_t i = static_cast<size_t>(y) * 640 + x;
                const float tx = outFov.left + (x + 0.5f) / 640 * (outFov.right - outFov.left), ty = outFov.up + (y + 0.5f) / 360 * (outFov.down - outFov.up);
                const float u = (tx - main.fov.left) / (main.fov.right - main.fov.left), v = (main.fov.up - ty) / (main.fov.up - main.fov.down);
                const float inner = mainEye == 0 ? 1 - u : u;
                if (inner > 0.2f && inner < 0.95f && v > 0.05f && v < 0.95f && light(alone[i]) == 0) {
                    ++shadow;
                    if (light(both[i]) > 8) ++lit;
                }
                if (inner > 0.005f && inner < 0.045f && v > 0.05f && v < 0.95f && light(truth[i]) > 60) {
                    ++maskLit;
                    if (light(both[i]) < 4) ++maskBlack;
                }
            }
        printf("   main eye %s, lined up %s: %.1f%% of %zu shadow pixels lit by the other eye; %.1f%% of %zu lit pixels in the mask left black\n",
               mainEye == 0 ? "left" : "right", align ? "yes" : "no", 100.0 * lit / std::max<size_t>(1, shadow), shadow,
               100.0 * maskBlack / std::max<size_t>(1, maskLit), maskLit);
        CHECK(shadow > 10000);
        CHECK(lit < shadow / 1000);
        CHECK(maskLit > 500);
        if (align) CHECK(maskBlack < maskLit / 20);
    }
}

// The settings folder under the project's new name picks up the old one's settings once, and leaves the old one alone.
static void TestSettingsCarryOver() {
    puts("-- settings carried over from the old folder name");
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring local = std::wstring(temp) + L"pox_data_dir_test_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring oldDir = local + L"\\pox-vr-tools", newDir = local + L"\\PukeFreeSpectator";
    CreateDirectoryW(local.c_str(), nullptr);
    CreateDirectoryW(oldDir.c_str(), nullptr);
    const auto put = [](const std::wstring& path, const char* text) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
            fputs(text, f);
            fclose(f);
        }
    };
    const auto get = [](const std::wstring& path) {
        std::string s;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"rb") == 0 && f) {
            char b[64] = {};
            fread(b, 1, 63, f);
            s = b;
            fclose(f);
        }
        return s;
    };
    put(oldDir + L"\\viewer.ini", "mine");
    put(oldDir + L"\\presets.ini", "saved");
    put(oldDir + L"\\layer.log", "old log");
    CHECK(pox::DataDirIn(local) == newDir);
    CHECK(get(newDir + L"\\viewer.ini") == "mine" && get(newDir + L"\\presets.ini") == "saved");
    CHECK(get(newDir + L"\\layer.log").empty());           // logs stay behind
    CHECK(get(oldDir + L"\\viewer.ini") == "mine");        // and the old folder is untouched
    put(newDir + L"\\viewer.ini", "changed");
    CHECK(pox::DataDirIn(local) == newDir);
    CHECK(get(newDir + L"\\viewer.ini") == "changed");     // only the first time
    for (const wchar_t* f : {L"\\viewer.ini", L"\\presets.ini", L"\\layer.log"}) {
        DeleteFileW((oldDir + f).c_str());
        DeleteFileW((newDir + f).c_str());
    }
    RemoveDirectoryW(oldDir.c_str());
    RemoveDirectoryW(newDir.c_str());
    RemoveDirectoryW(local.c_str());
}

// A game's own settings: the ready-made profile applies, the player's changes win over it, and only they are written.
static void TestGameProfiles() {
    puts("-- game profiles");
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring root = std::wstring(temp) + L"pox_profiles_test_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring ready = root + L"\\ready", own = root + L"\\own";
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(ready.c_str(), nullptr);
    FILE* f = nullptr;
    if (_wfopen_s(&f, (ready + L"\\Some Game.ini").c_str(), L"wb") == 0 && f) {
        fputs("; a comment\n[game]\nname=Some Game\nexe=Launcher.exe, SomeGame-Win64-Shipping.exe\n[settings]\nsymmetric=0\ncustomCrop=oops\nnewerSetting=7\n", f);
        fclose(f);
    }
    const auto load = [&](const wchar_t* exe) { return pox::GameProfile(ready, own, exe); };
    CHECK(!load(L"Other.exe").Exists() && !load(L"Other.exe").InUse());
    CHECK(load(L"My_Game-Win64-Shipping.exe").Name() == L"My_Game");

    pox::GameLook general;
    general.presetName = L"Wide";
    general.gammaFix = true;
    pox::GameProfile p = load(L"somegame-win64-shipping.EXE");
    CHECK(p.InUse() && p.Name() == L"Some Game");
    pox::GameLook look = general;
    p.Apply(&look);
    CHECK(!look.symmetric && look.gammaFix && look.presetName == L"Wide");  // only what it lists
    CHECK(look.custom.cropDeg == general.custom.cropDeg);                  // a bad number is skipped

    pox::GameLook changed = look;
    changed.fillEdges = false;
    const pox::IniLines lines = pox::ChangedLines(look, changed);
    CHECK(lines.size() == 1 && lines[0].first == L"fillEdges" && lines[0].second == L"0");
    p.Save(lines);
    general.presetName = L"Mild";  // a later general change still reaches this game
    look = general;
    load(L"SomeGame-Win64-Shipping.exe").Apply(&look);
    CHECK(!look.symmetric && !look.fillEdges && look.presetName == L"Mild");

    changed = look;
    changed.presetName = L"Custom";
    CHECK(pox::ChangedLines(look, changed).size() == 5);  // Custom comes with its four numbers

    p.SetInUse(false);
    CHECK(load(L"SomeGame-Win64-Shipping.exe").Exists() && !load(L"SomeGame-Win64-Shipping.exe").InUse());

    // A game without a ready-made one, and a name with an accent.
    pox::GameProfile fresh = load(L"J\u00F6rd.exe");
    look = pox::GameLook{};
    look.presetName = L"Su\u00E3ve";
    look.bothEyes = false;
    fresh.Save(pox::LookLines(look));
    pox::GameLook back;
    load(L"J\u00F6rd.exe").Apply(&back);
    CHECK(load(L"J\u00F6rd.exe").InUse() && back.presetName == look.presetName && !back.bothEyes);

    // Copied as text and pasted by someone else, chat clutter and all.
    general = pox::GameLook{};
    general.gammaFix = true;
    const std::wstring text = load(L"J\u00F6rd.exe").Text(look);
    CHECK(pox::ParseProfile(text).size() == 11);  // name, exe, the preset and all eight switches
    look.presetName = L"Custom";
    look.custom.deadZoneDeg = 12.5f;
    const pox::PastedProfile pasted = pox::ReadPasted(L"try this:\n```ini\n" + load(L"J\u00F6rd.exe").Text(look) + L"```\nhave fun");
    CHECK(pasted.Ok() && pasted.name == L"J\u00F6rd" && pasted.settings.size() == 13);
    load(L"J\u00F6rd.exe").Replace(pasted);
    back = general;
    load(L"j\u00F6rd.exe").Apply(&back);
    CHECK(back.presetName == L"Custom" && back.custom.deadZoneDeg == 12.5f && !back.bothEyes && !back.gammaFix);
    // Nothing useful, or an exe name that would write somewhere else.
    for (const wchar_t* bad : {L"", L"hello", L"[game]\nname=A\n[settings]\nsymmetric=0", L"[game]\nexe=a.exe\n[settings]\nsymmetric=maybe\npresetName=Mine",
                               L"[game]\nexe=..\\..\\a.exe, C:\\b.exe, c.dll, ..exe\n[settings]\nsymmetric=0"})
        CHECK(!pox::ReadPasted(bad).Ok());

    for (const std::wstring& file : {ready + L"\\Some Game.ini", own + L"\\somegame-win64-shipping.ini", own + L"\\J\u00F6rd.ini"}) CHECK(DeleteFileW(file.c_str()));
    RemoveDirectoryW(ready.c_str());
    RemoveDirectoryW(own.c_str());
    CHECK(RemoveDirectoryW(root.c_str()));
}

// In a window station of its own, which has its own clipboard, so what the user has copied stays. A thread keeps the
// station it started with, so that takes a new thread put on a desktop there. It writes nothing unless the clipboard
// really is another one: their change counters differ. Windows keeps that station between runs, with what's on it.
static void TestClipboard() {
    puts("-- clipboard");
    const DWORD users = GetClipboardSequenceNumber();
    HWINSTA before = GetProcessWindowStation();
    HWINSTA own = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
    CHECK(own && SetProcessWindowStation(own));
    if (own && GetProcessWindowStation() == own) {
        HDESK desk = CreateDesktopW(L"pox_test", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        std::thread([&] {
            const bool apart = desk && SetThreadDesktop(desk) && GetClipboardSequenceNumber() != users;
            CHECK(apart);
            if (!apart) return;
            CHECK(pox::CopyText(nullptr, L"other") && pox::PasteText(nullptr) == L"other");
            CHECK(pox::CopyText(nullptr, L"J\u00F6rd\r\nsymmetric=0"));
            CHECK(pox::PasteText(nullptr) == L"J\u00F6rd\r\nsymmetric=0");
        }).join();
        if (desk) CloseDesktop(desk);
        SetProcessWindowStation(before);
    }
    if (own) CloseWindowStation(own);
    CHECK(GetClipboardSequenceNumber() == users);
}

static void TestDisabledGame(fake::Layer& l) {
    puts("-- disabled game: every call is forwarded untouched");
    SetEnvironmentVariableW(L"POX_STABILIZER_FORCE_OFF", L"1");
    CHECK(fake::CreateLayerInstance(l));
    CHECK(reinterpret_cast<void*>(l.endFrame) == reinterpret_cast<void*>(fake::EndFrame));
    CHECK(reinterpret_cast<void*>(l.createSession) == reinterpret_cast<void*>(fake::CreateSession));
}

// Killing a program that has the shared fence open leaves the fence stuck at its highest value for good, so every wait
// on it returns at once (measured on both APIs; closing it normally doesn't). The installer used to kill the viewer, and
// a viewer opened again during the same game then read each slot before its picture was there: 4 frames old, under the
// new pose. The layer must notice and make new textures, and until it does the reader must still pair pictures with poses.
static int HoldFenceAndDie(DWORD pid, int generation) {
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    factory->EnumAdapters1(0, &adapter);
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    HANDLE handle = nullptr;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 3;
    if (FAILED(device->OpenSharedHandleByName(pox::SharedObjectName(pid, generation, L"f").c_str(), GENERIC_ALL, &handle))) return 4;
    if (FAILED(device->OpenSharedHandle(handle, IID_PPV_ARGS(&fence)))) return 5;
    TerminateProcess(GetCurrentProcess(), 77);
    return 6;
}
static bool KillAReader(int generation) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --hold-fence " + std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(generation);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 77;
}
static void TestKilledReader(fake::Layer& l, pox::SharedMapping& map, IDXGIAdapter* adapter, bool d3d12) {
    printf("-- a reader killed during the game (%s)\n", d3d12 ? "D3D12" : "D3D11");
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", nullptr);
    constexpr int kImages = 4;
    const auto shade = [](int image) { return static_cast<uint8_t>(40 + 50 * image); };
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)));

    // The swapchain's images, each its own shade, so a published picture says which frame it is from.
    ComPtr<ID3D11Texture2D> images11[kImages];
    ComPtr<ID3D12Resource> images12[kImages];
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12DescriptorHeap> heapRtv;
    fake::rt.images.clear();
    if (d3d12) {
        CHECK(SUCCEEDED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12))));
        D3D12_COMMAND_QUEUE_DESC qd{};
        CHECK(SUCCEEDED(device12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
        CHECK(SUCCEEDED(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        CHECK(SUCCEEDED(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = kImages;
        CHECK(SUCCEEDED(device12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heapRtv))));
    }
    for (int i = 0; i < kImages; ++i) {
        const float colour[4] = {shade(i) / 255.0f, 0, 0, 1};
        if (d3d12) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = rd.Height = 64;
            rd.DepthOrArraySize = rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            CHECK(SUCCEEDED(device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&images12[i]))));
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = heapRtv->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += static_cast<SIZE_T>(i) * device12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            device12->CreateRenderTargetView(images12[i].Get(), nullptr, rtv);
            list->ClearRenderTargetView(rtv, colour, 0, nullptr);
            fake::rt.images.push_back(images12[i].Get());
        } else {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = d.Height = 64;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11RenderTargetView> rtv;
            CHECK(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &images11[i])));
            CHECK(SUCCEEDED(device->CreateRenderTargetView(images11[i].Get(), nullptr, &rtv)));
            ctx->ClearRenderTargetView(rtv.Get(), colour);
            fake::rt.images.push_back(images11[i].Get());
        }
    }
    if (d3d12) {
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
    }
    ctx->Flush();
    fake::rt.d3d12 = d3d12;
    fake::rt.nextImage = 0;

    XrGraphicsBindingD3D11KHR binding11{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding11.device = device.Get();
    XrGraphicsBindingD3D12KHR binding12{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding12.device = device12.Get();
    binding12.queue = queue.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = d3d12 ? static_cast<const void*>(&binding12) : &binding11;
    XrSession session = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSession(fake::kInstance, &sessionInfo, &session)));
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc.width = sc.height = 64;
    sc.sampleCount = sc.arraySize = sc.mipCount = sc.faceCount = 1;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    CHECK(XR_SUCCEEDED(l.createSwapchain(session, &sc, &swapchain)));
    uint32_t count = 0;
    XrSwapchainImageD3D11KHR list11[kImages];
    XrSwapchainImageD3D12KHR list12[kImages];
    for (auto& i : list11) i = {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
    for (auto& i : list12) i = {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
    l.enumerate(swapchain, kImages, &count, d3d12 ? reinterpret_cast<XrSwapchainImageBaseHeader*>(list12) : reinterpret_cast<XrSwapchainImageBaseHeader*>(list11));

    pox::SharedHeader* h = map.header();
    pox::CaptureReader reader;
    CHECK(reader.Init(device.Get(), adapter));
    const XrRect2Di full{{0, 0}, {64, 64}};
    const XrRect2Di rects[2] = {full, full};
    const uint32_t arrays[2] = {0, 0};
    Submit submit{l, swapchain};
    int sent = 0;
    // Sends frames, turned one degree more each, and counts the read ones whose picture isn't their pose's.
    const auto run = [&](int frames, int* read, int* wrong, int* mostBehind) {
        *read = *wrong = *mostBehind = 0;
        for (int n = 0; n < frames; ++n, ++sent) {
            Heartbeat(h, 0);
            const XrPosef pose = MakePose(pox::FromAxisAngle(0, 1, 0, pox::Radians(static_cast<float>(sent))));
            const XrPosef poses[2] = {pose, pose};
            CHECK(XR_SUCCEEDED(submit.Frame(poses, rects, arrays, sent + 1)));
            pox::CaptureReader::Frame f{};
            if (!reader.Next(h, &f)) continue;
            ++*read;
            const int frame = static_cast<int>(std::lround(2.0f * std::asin(f.info.orientation[1]) * 180.0f / pox::kPi));
            const auto px = ReadBack(device.Get(), ctx.Get(), f.texture);
            if (px.empty() || std::abs(px[0].r - shade(frame % kImages)) > 2) ++*wrong;
            *mostBehind = std::max(*mostBehind, sent - frame);
        }
    };
    int read = 0, wrong = 0, behind = 0;
    run(8, &read, &wrong, &behind);
    printf("   before: %d of 8 read, %d wrong, at most %d behind\n", read, wrong, behind);
    CHECK(read == 8 && wrong == 0 && behind == 0);

    const LONG first = h->generation;
    CHECK(KillAReader(first));
    run(8, &read, &wrong, &behind);
    printf("   after a kill: generation %ld -> %ld, %d of 8 read, %d wrong, at most %d behind\n", first, h->generation, read, wrong, behind);
    CHECK(h->generation == first + 1);  // made anew once
    CHECK(read == 8 && wrong == 0 && behind == 0);

    // Killed again right away, the layer waits a second before it makes new textures, as an older layer would wait
    // forever. Meanwhile the reader takes frames old enough to be finished.
    const LONG second = h->generation;
    CHECK(KillAReader(second));
    // The kill itself takes a while; the layer's second may be over, and then this can't be checked.
    run(8, &read, &wrong, &behind);
    printf("   after another: generation %ld -> %ld, %d of 8 read, %d wrong, at most %d behind\n", second, h->generation, read, wrong, behind);
    CHECK(read >= 6 && wrong == 0 && behind <= 3);
    Sleep(static_cast<DWORD>(pox::kRemakeIntervalMs));
    run(8, &read, &wrong, &behind);
    printf("   a second later: generation %ld, %d of 8 read, %d wrong, at most %d behind\n", h->generation, read, wrong, behind);
    CHECK(h->generation == second + 1 && read == 8 && wrong == 0 && behind == 0);

    InterlockedExchange64(&h->viewerTickMs, 0);
    l.destroySwapchain(swapchain);
    l.destroySession(session);
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", L"1");
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);  // so a crash still shows how far the tests got
    if (argc == 4 && std::wcscmp(argv[1], L"--hold-fence") == 0) return HoldFenceAndDie(static_cast<DWORD>(_wtoi(argv[2])), _wtoi(argv[3]));
    if (argc < 2) {
        puts("usage: test_e2e <pox_layer.dll>");
        return 2;
    }
    // Stay out of the shared memory a running game and viewer are using.
    SetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", (L".test" + std::to_wstring(GetCurrentProcessId())).c_str());
    // Most tests check a frame right after submitting it; TestReleaseCopy checks the default, copying as images are released.
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", L"1");
    fake::Layer layer;
    if (!fake::LoadLayer(argv[1], &layer)) {
        puts("FAIL: could not load the layer or negotiate with it");
        return 1;
    }
    TestDisabledGame(layer);

    SetEnvironmentVariableW(L"POX_STABILIZER_FORCE_OFF", nullptr);

    // A game listed in disabled-games.txt beside the DLL gets no hooks.
    {
        puts("-- exclude list next to the DLL");
        std::wstring dir = argv[1];
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
        const std::wstring list = dir + L"\\disabled-games.txt";
        FILE* f = nullptr;
        if (_wfopen_s(&f, list.c_str(), L"w") == 0 && f) {
            fputs("some-other-game.exe\nTEST_E2E.exe  \n", f);
            fclose(f);
            CHECK(fake::CreateLayerInstance(layer));
            CHECK(reinterpret_cast<void*>(layer.endFrame) == reinterpret_cast<void*>(fake::EndFrame));
            DeleteFileW(list.c_str());
        } else {
            CHECK(!"could not write the test exclude list");
        }
    }

    if (!fake::CreateLayerInstance(layer)) {
        puts("FAIL: could not create a layer instance");
        return 1;
    }
    pox::SharedMapping map;
    if (!map.Open()) {
        puts("FAIL: shared memory");
        return 1;
    }
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    factory->EnumAdapters1(0, &adapter);
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    printf("adapter: %ls\n", desc.Description);

    TestD3D11(layer, map, adapter.Get());
    TestReleaseCopy(layer, map, adapter.Get());
    TestKilledReader(layer, map, adapter.Get(), false);
    TestKilledReader(layer, map, adapter.Get(), true);
    TestD3D12(layer, map, adapter.Get());
    // Again the default way, each image copied as the game releases it: one per frame, both eyes side by side included.
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", nullptr);
    puts("-- (D3D12 again, copied as released)");
    TestD3D12(layer, map, adapter.Get());
    SetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", L"1");
    TestStabilizedWarp(layer, map, adapter.Get());
    TestWarpGeometryAtLargeTilt(adapter.Get());
    TestEdgeFill(adapter.Get());
    TestBothEyesWarp(adapter.Get());
    TestDarkEdgeAtJoin(adapter.Get());
    TestMaskFill(adapter.Get());
    TestHalfSizeCopy(adapter.Get());
    TestNoLinesInFill(adapter.Get());
    TestRoundLensMask(adapter.Get());
    TestGlowAtJoin(adapter.Get());
    TestNearPostByJoin(adapter.Get());
    TestBlackShadows(adapter.Get());
    TestSettingsCarryOver();
    TestGameProfiles();
    TestClipboard();

    printf(failures ? "test_e2e: %d FAILED\n" : "test_e2e: all passed\n", failures);
    return failures ? 1 : 0;
}
