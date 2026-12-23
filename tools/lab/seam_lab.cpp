// Join lab. "grab <dir> <count> <ms>": saves live frame pairs at full size with their info, acting as the viewer
// (right eye main, both eyes). "render <dir> <n> <out.png> [yawDeg] [zoom] [wide|strong|mild]": draws the viewer's output for a saved pair
// with the current WarpRenderer, view turned by yawDeg (moves the join), zoom > 1 narrows the output around the join.
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <string>
#include <memory>
#include <vector>
#include "../../src/viewer/capture_reader.h"
#include "../../src/viewer/warp_renderer.h"
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
using Microsoft::WRL::ComPtr;

struct Saved {
    pox::FrameInfo info;
    D3D11_TEXTURE2D_DESC desc;
    DXGI_FORMAT viewFormat;
    UINT bpp;
};

static UINT Bpp(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
        default: return 4;
    }
}

static bool SaveRaw(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, const std::wstring& path, D3D11_TEXTURE2D_DESC* outDesc) {
    ComPtr<ID3D11Resource> r;
    srv->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    r.As(&t);
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    *outDesc = d;
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.MiscFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &s))) return false;
    ctx->CopyResource(s.Get(), t.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"wb");
    const UINT row = d.Width * Bpp(d.Format);
    for (UINT y = 0; y < d.Height; ++y) fwrite(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, 1, row, f);
    fclose(f);
    ctx->Unmap(s.Get(), 0);
    return true;
}

static uint8_t g_atLeast = 0;  // for LoadRaw: no 8-bit colour darker than this
static ComPtr<ID3D11ShaderResourceView> LoadRaw(ID3D11Device* dev, const std::wstring& path, const D3D11_TEXTURE2D_DESC& desc, DXGI_FORMAT view, bool flip = false) {
    std::vector<uint8_t> data(static_cast<size_t>(desc.Width) * desc.Height * Bpp(desc.Format));
    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"rb");
    if (!f) return nullptr;
    fread(data.data(), 1, data.size(), f);
    fclose(f);
    if (flip) {  // left to right
        const size_t bpp = Bpp(desc.Format), row = static_cast<size_t>(desc.Width) * bpp;
        std::vector<uint8_t> px(bpp);
        for (size_t y = 0; y < desc.Height; ++y)
            for (size_t a = 0, b = desc.Width - 1; a < b; ++a, --b) {
                uint8_t* pa = &data[y * row + a * bpp];
                uint8_t* pb = &data[y * row + b * bpp];
                memcpy(px.data(), pa, bpp); memcpy(pa, pb, bpp); memcpy(pb, px.data(), bpp);
            }
    }
    if (Bpp(desc.Format) == 4)
        for (size_t i = 0; i < data.size(); ++i)
            if (i % 4 != 3) data[i] = std::max(data[i], g_atLeast);
    D3D11_TEXTURE2D_DESC d = desc;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.MiscFlags = 0; d.CPUAccessFlags = 0; d.MipLevels = 1;
    const D3D11_SUBRESOURCE_DATA init{data.data(), d.Width * Bpp(d.Format), 0};
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(dev->CreateTexture2D(&d, &init, &t))) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = view;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    dev->CreateShaderResourceView(t.Get(), &sd, &srv);
    return srv;
}

static bool SavePng(const std::wstring& path, UINT w, UINT h, const uint8_t* rgba, UINT pitch) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICStream> stream;
    wic->CreateStream(&stream);
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    enc->CreateNewFrame(&frame, nullptr);
    frame->Initialize(nullptr);
    frame->SetSize(w, h);
    std::vector<uint8_t> bgra(static_cast<size_t>(pitch) * h);  // PNG wants BGRA
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) { bgra[i] = rgba[i + 2]; bgra[i + 1] = rgba[i + 1]; bgra[i + 2] = rgba[i]; bgra[i + 3] = 255; }
    rgba = bgra.data();
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);
    frame->WritePixels(h, pitch, pitch * h, const_cast<BYTE*>(rgba));
    frame->Commit();
    enc->Commit();
    return true;
}

// A copy of the picture that no one writes over.
static ComPtr<ID3D11ShaderResourceView> OwnCopy(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv) {
    ComPtr<ID3D11Resource> r;
    srv->GetResource(&r);
    ComPtr<ID3D11Texture2D> t, copy;
    r.As(&t);
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.MiscFlags = 0; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.Usage = D3D11_USAGE_DEFAULT; d.CPUAccessFlags = 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    srv->GetDesc(&sd);
    ComPtr<ID3D11ShaderResourceView> out;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &copy)) || FAILED(dev->CreateShaderResourceView(copy.Get(), &sd, &out))) return nullptr;
    ctx->CopyResource(copy.Get(), t.Get());
    return out;
}

static int Grab(const std::wstring& dir, int count, int ms) {
    pox::SharedMapping map;
    if (!map.Open()) { puts("no shared memory"); return 1; }
    pox::SharedHeader* h = map.header();
    ComPtr<IDXGIFactory4> factory;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapterByLuid(h->adapterLuid, IID_PPV_ARGS(&adapter)))) { puts("no adapter"); return 1; }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    pox::CaptureReader reader;
    if (!reader.Init(dev.Get(), adapter.Get())) { puts("reader init failed"); return 1; }
    // The main eye is whichever the viewer asks for (right if no viewer has run), so both choices can be grabbed.
    // With a viewer open, only read along (see capture_probe --passive): write nothing, read through a copy of the header.
    const bool passive = static_cast<LONG64>(GetTickCount64()) - h->viewerTickMs < 1000;
    if (passive) puts("a viewer is open: reading along");
    auto snapshot = std::make_unique<pox::SharedHeader>();
    ComPtr<ID3D11Query> done;
    const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
    dev->CreateQuery(&qd, &done);
    if (!passive) InterlockedExchange(&h->requestBothEyes, 1);
    for (int n = 0; n < count; ++n) {
        pox::CaptureReader::Frame frame{};
        ComPtr<ID3D11ShaderResourceView> mainCopy, otherCopy;
        int got = 0;
        for (int i = 0; i < 2000 && got < 2; ++i) {
            if (!passive) InterlockedExchange64(&h->viewerTickMs, static_cast<LONG64>(GetTickCount64()));
            Sleep(1);
            if (passive) memcpy(snapshot.get(), h, sizeof(*h));
            const LONG64 seq = passive ? snapshot->latestSeq : h->latestSeq;
            if (!reader.Next(passive ? snapshot.get() : h, &frame) || !frame.otherSrv) continue;
            mainCopy = OwnCopy(dev.Get(), ctx.Get(), frame.srv);
            otherCopy = OwnCopy(dev.Get(), ctx.Get(), frame.otherSrv);
            if (!mainCopy || !otherCopy) return 1;
            ctx->End(done.Get());
            ctx->Flush();
            while (ctx->GetData(done.Get(), nullptr, 0, 0) == S_FALSE) Sleep(0);
            if (h->latestSeq < seq + pox::kSlots - 1) ++got;  // else it may have been written over meanwhile
        }
        if (got < 2) { puts("no frames"); return 1; }
        Saved s{};
        s.info = frame.info;
        s.viewFormat = static_cast<DXGI_FORMAT>(h->viewDxgiFormat);
        D3D11_TEXTURE2D_DESC od{};
        const std::wstring base = dir + L"\\f" + std::to_wstring(n);
        if (!SaveRaw(dev.Get(), ctx.Get(), mainCopy.Get(), base + L"_main.raw", &s.desc) || !SaveRaw(dev.Get(), ctx.Get(), otherCopy.Get(), base + L"_other.raw", &od)) return 1;
        s.bpp = Bpp(s.desc.Format);
        FILE* f = nullptr;
        _wfopen_s(&f, (base + L".info").c_str(), L"wb");
        fwrite(&s, sizeof(s), 1, f);
        fclose(f);
        printf("frame %d: %ux%u format %d view %d, main tan %.3f %.3f %.3f %.3f, uv %.3f %.3f\n", n, s.desc.Width, s.desc.Height, s.desc.Format, s.viewFormat,
               s.info.tanLeft, s.info.tanRight, s.info.tanUp, s.info.tanDown, s.info.uMax, s.info.vMax);
        for (int k = 0; k < ms / 10; ++k) {
            if (!passive) InterlockedExchange64(&h->viewerTickMs, static_cast<LONG64>(GetTickCount64()));
            Sleep(10);
        }
    }
    return 0;
}

static int Render(const std::wstring& dir, int n, const std::wstring& out, float yawDeg, float zoom, pox::Preset preset) {
    const std::wstring base = dir + L"\\f" + std::to_wstring(n);
    Saved s{};
    FILE* f = nullptr;
    _wfopen_s(&f, (base + L".info").c_str(), L"rb");
    if (!f) { puts("no info"); return 1; }
    fread(&s, sizeof(s), 1, f);
    fclose(f);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    // POX_LAB_SWAP=1 makes the other eye the main one, to compare both choices on the same frame.
    const bool swap = GetEnvironmentVariableW(L"POX_LAB_SWAP", nullptr, 0) > 0;
    if (swap) {
        pox::EyeView mainView{};
        static_assert(sizeof(pox::EyeView) <= sizeof(pox::FrameInfo), "");
        memcpy(&mainView, &s.info, sizeof(mainView));
        memcpy(&s.info, &s.info.other, sizeof(mainView));
        s.info.other = mainView;
    }
    // POX_LAB_MIRROR=1 mirrors the whole frame left to right: the main eye becomes the other side's eye of a mirrored
    // world. If the viewer treats both sides alike, the output is exactly the mirror of the unmirrored one.
    const bool mirror = GetEnvironmentVariableW(L"POX_LAB_MIRROR", nullptr, 0) > 0;
    if (mirror) {
        auto flipView = [](float* o, float* pos, float* tanL, float* tanR) {
            o[1] = -o[1]; o[2] = -o[2]; pos[0] = -pos[0];
            const float l = *tanL; *tanL = -*tanR; *tanR = -l;
        };
        flipView(s.info.orientation, s.info.position, &s.info.tanLeft, &s.info.tanRight);
        flipView(s.info.other.orientation, s.info.other.position, &s.info.other.tanLeft, &s.info.other.tanRight);
    }
    auto mainSrv = LoadRaw(dev.Get(), base + (swap ? L"_other.raw" : L"_main.raw"), s.desc, s.viewFormat, mirror);
    auto otherSrv = LoadRaw(dev.Get(), base + (swap ? L"_main.raw" : L"_other.raw"), s.desc, s.viewFormat, mirror);
    if (!mainSrv || !otherSrv) { puts("load failed"); return 1; }

    const UINT W = 1600, H = 900;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> target, staging;
    dev->CreateTexture2D(&td, nullptr, &target);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> rtv;
    dev->CreateRenderTargetView(target.Get(), &rd, &rtv);
    td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);

    pox::WarpRenderer warp;
    if (!warp.Init(dev.Get())) { puts("warp init failed"); return 1; }
    const pox::FrameInfo& info = s.info;
    const pox::Quat source = pox::Normalize({info.orientation[0], info.orientation[1], info.orientation[2], info.orientation[3]});
    const float half = yawDeg * 0.5f * pox::kPi / 180.0f;
    const pox::Quat view = pox::Normalize(pox::Mul(source, pox::Quat{0, std::sin(half), 0, std::cos(half)}));
    pox::WarpRenderer::Eye main;
    main.srv = mainSrv.Get();
    main.fov = {info.tanLeft, info.tanRight, info.tanUp, info.tanDown};
    main.uMax = info.uMax; main.vMax = info.vMax;
    pox::WarpRenderer::SecondEye second;
    const pox::EyeView& o = info.other;
    const pox::Quat other = pox::Normalize({o.orientation[0], o.orientation[1], o.orientation[2], o.orientation[3]});
    second.srv = otherSrv.Get();
    second.fov = {o.tanLeft, o.tanRight, o.tanUp, o.tanDown};
    second.uMax = o.uMax; second.vMax = o.vMax;
    // mask0.bin and mask1.bin beside the frames: SteamVR's lens mask per eye (see lens_mask.h). POX_LAB_NOMASK=1: ignore them.
    pox::LensMask lens[2];
    const bool mainIsRight = std::fabs(main.fov.left) < std::fabs(main.fov.right);
    for (int e = 0; e < 2 && !GetEnvironmentVariableW(L"POX_LAB_NOMASK", nullptr, 0); ++e) {
        FILE* mf = nullptr;
        _wfopen_s(&mf, (dir + L"\\mask" + std::to_wstring(e) + L".bin").c_str(), L"rb");
        if (!mf) continue;
        lens[e].reach.resize(2 * pox::LensMask::kRows);
        if (fread(lens[e].reach.data(), sizeof(float), lens[e].reach.size(), mf) != lens[e].reach.size()) lens[e].reach.clear();
        fclose(mf);
    }
    main.lens = &lens[mainIsRight ? 1 : 0];
    second.lens = &lens[mainIsRight ? 0 : 1];
    second.alignSeam = GetEnvironmentVariableW(L"POX_LAB_NOALIGN", nullptr, 0) == 0;  // POX_LAB_NOALIGN=1: line-up off
    second.undoVignette = GetEnvironmentVariableW(L"POX_LAB_NOUNDO", nullptr, 0) == 0;  // POX_LAB_NOUNDO=1: leave the edge darkening
    second.matchBlur = GetEnvironmentVariableW(L"POX_LAB_MATCHBLUR", nullptr, 0) > 0;  // POX_LAB_MATCHBLUR=1: match the blur at the join
    const pox::TanFov covered = pox::PlaceEyes(source, info.position, other, o.position, view, &main, &second);
    pox::TanFov outFov = pox::ComputeOutputFov(covered, pox::PresetParams(preset).cropDeg, true, static_cast<float>(W) / H);
    if (zoom > 1) {
        // Narrow the output around the main eye's join edge (its left edge for the right eye), in the output camera.
        const bool joinOnLeft = std::fabs(main.fov.left) < std::fabs(main.fov.right);  // the main eye's inner side
        const float cx = (joinOnLeft ? main.fov.left : main.fov.right) * 0.92f, cy = 0.5f * (outFov.up + outFov.down);
        const float hw = 0.5f * (outFov.right - outFov.left) / zoom, hh = 0.5f * (outFov.up - outFov.down) / zoom;
        outFov = {cx - hw, cx + hw, cy + hh, cy - hh};
    }
    // POX_LAB_SINGLE=1 draws the main eye alone, with POX_LAB_FILL=1 also with the blur fill. 400 frames: the vignette is followed over about a second.
    const bool single = GetEnvironmentVariableW(L"POX_LAB_SINGLE", nullptr, 0) > 0;
    // POX_LAB_LEAK=1 starts with a frame in which a faint glow covers the black mask too, as a light near it does.
    if (GetEnvironmentVariableW(L"POX_LAB_LEAK", nullptr, 0) > 0) {
        g_atLeast = 2;
        pox::WarpRenderer::Eye leakyMain = main;
        pox::WarpRenderer::SecondEye leakySecond = second;
        const auto a = LoadRaw(dev.Get(), base + (swap ? L"_other.raw" : L"_main.raw"), s.desc, s.viewFormat, mirror);
        const auto b = LoadRaw(dev.Get(), base + (swap ? L"_main.raw" : L"_other.raw"), s.desc, s.viewFormat, mirror);
        g_atLeast = 0;
        leakyMain.lens = leakySecond.lens = nullptr;  // as in the viewer, which draws before SteamVR has told it the shape
        leakyMain.srv = a.Get();
        leakySecond.srv = b.Get();
        warp.Render(ctx.Get(), rtv.Get(), W, H, leakyMain, outFov, true, &leakySecond);
    }
    for (int i = 0; i < 400; ++i) warp.Render(ctx.Get(), rtv.Get(), W, H, main, outFov, !single || GetEnvironmentVariableW(L"POX_LAB_FILL", nullptr, 0) > 0, single ? nullptr : &second);
    float undone = 0, measured = 0, shift = 0, strips[16] = {};
    warp.ReadVignette(ctx.Get(), &undone, &measured, &shift, strips);
    printf("vignette measured %.3f, undone %.3f, join moved in %.3f\n", measured, undone, shift);
    printf("main/other brightness by 0.01 from the edge, vignette undone:");
    for (float s : strips) printf(" %.2f", s);
    printf("\n");
    float rowDepth[pox::WarpRenderer::kSeamRows], rowClarity[pox::WarpRenderer::kSeamRows];
    if (warp.ReadSeamRows(ctx.Get(), rowDepth, rowClarity)) {
        printf("rows top to bottom, metres (* = this row had its own answer):");
        for (int r = 0; r < pox::WarpRenderer::kSeamRows; ++r) printf(" %.1f%s", 1.0f / std::max(rowDepth[r], 1e-3f), rowClarity[r] > 0 ? "*" : "");
        printf("\n");
    }
    if (second.matchBlur) printf("blur level for the other eye at the join: %.2f\n", warp.ReadBlurLevel(ctx.Get()));
    printf("seam inverse depth %.3f /m (%.2f m)\n", warp.ReadSeamDepth(ctx.Get()), 1.0f / std::max(warp.ReadSeamDepth(ctx.Get()), 1e-3f));
    ctx->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m);
    const bool ok = SavePng(out, W, H, static_cast<const uint8_t*>(m.pData), m.RowPitch);
    ctx->Unmap(staging.Get(), 0);
    return ok ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 5 && std::wstring(argv[1]) == L"grab") return Grab(argv[2], _wtoi(argv[3]), _wtoi(argv[4]));
    if (argc >= 5 && std::wstring(argv[1]) == L"render")
        return Render(argv[2], _wtoi(argv[3]), argv[4], argc > 5 ? static_cast<float>(_wtof(argv[5])) : 0.0f, argc > 6 ? static_cast<float>(_wtof(argv[6])) : 1.0f,
                      argc <= 7 ? pox::Preset::Wide : std::wstring(argv[7]) == L"strong" ? pox::Preset::Strong : std::wstring(argv[7]) == L"mild" ? pox::Preset::Mild : pox::Preset::Wide);
    puts("usage: seam_lab grab <dir> <count> <ms> | render <dir> <n> <out.png> [yawDeg] [zoom] [strong]");
    return 2;
}
