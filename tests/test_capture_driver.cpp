// Rehearses the capture driver without SteamVR: a fake LibOVR handing out real swap-chain textures, a fake oculus driver
// holding pointers to it, the capture driver loaded and run as SteamVR would, and the viewer's own CaptureReader checking
// what arrives. Usage: test_capture_driver <driver_poxcapture.dll>; the fakes are expected beside this exe.
#define NOMINMAX
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include "../src/viewer/capture_reader.h"
using Microsoft::WRL::ComPtr;

static int g_failures = 0;
#define CHECK(x)                                              \
    do {                                                      \
        if (!(x)) {                                           \
            printf("FAIL line %d: %s\n", __LINE__, #x);       \
            ++g_failures;                                     \
        }                                                     \
    } while (0)

// vr::IServerTrackedDeviceProvider_004, as the driver declares it.
struct Provider {
    virtual int Init(void*) = 0;
    virtual void Cleanup() = 0;
    virtual const char* const* GetInterfaceVersions() = 0;
    virtual void RunFrame() = 0;
    virtual bool ShouldBlockStandbyMode() = 0;
    virtual void EnterStandby() = 0;
    virtual void LeaveStandby() = 0;
};

static bool Pixel(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, uint8_t out[4]) {
    ComPtr<ID3D11Resource> r;
    srv->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    r.As(&t);
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &s))) return false;
    ctx->CopyResource(s.Get(), t.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    memcpy(out, static_cast<uint8_t*>(m.pData) + 10 * m.RowPitch + 10 * 4, 4);
    ctx->Unmap(s.Get(), 0);
    return true;
}

namespace {
using SubmitFn = int (*)(long long, float, unsigned, bool);
SubmitFn g_submit = nullptr;
bool (*g_direct)() = nullptr;
long long g_commits = 0;  // the fake LibOVR moves its current index once per submitted frame

int Submit(float yaw, unsigned layers = 2, bool useSubmit2 = false) {
    ++g_commits;
    return g_submit(g_commits, yaw, layers, useSubmit2);
}
// The colour of the image committed for the newest frame: image (commits - 1) % 3 of its chain.
int ExpectedColour() { return 50 + 60 * static_cast<int>((g_commits - 1) % 3); }

Provider* LoadDriver(const wchar_t* path, HMODULE* module) {
    *module = LoadLibraryW(path);
    if (!*module) return nullptr;
    auto factory = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(*module, "HmdDriverFactory"));
    CHECK(factory && factory("IVRSomethingElse_001", nullptr) == nullptr);
    return factory ? static_cast<Provider*>(factory("IServerTrackedDeviceProvider_004", nullptr)) : nullptr;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        puts("usage: test_capture_driver <driver_poxcapture.dll>");
        return 2;
    }
    // Private shared memory and a private folder for the driver's log and off switch.
    SetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", L".drivertest");
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring dir = std::wstring(temp) + L"pox_capture_driver_test";
    CreateDirectoryW(dir.c_str(), nullptr);
    DeleteFileW((dir + L"\\capture_driver.log").c_str());
    DeleteFileW((dir + L"\\capture_driver_off").c_str());
    SetEnvironmentVariableW(L"POX_CAPTURE_DRIVER_DIR", dir.c_str());

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring here = exe;
    here = here.substr(0, here.find_last_of(L"\\/"));
    HMODULE ovr = LoadLibraryW((here + L"\\VirtualDesktop.LibOVRRT64_1.dll").c_str());
    HMODULE oculus = LoadLibraryW((here + L"\\driver_oculus.dll").c_str());
    if (!ovr || !oculus) {
        puts("the fake LibOVR or oculus driver is missing beside this exe");
        return 1;
    }
    reinterpret_cast<void (*)()>(GetProcAddress(oculus, "SetUp"))();
    g_submit = reinterpret_cast<SubmitFn>(GetProcAddress(oculus, "SubmitTestFrame"));
    g_direct = reinterpret_cast<bool (*)()>(GetProcAddress(oculus, "PointersAreLibOvrs"));
    auto rewrite = reinterpret_cast<void (*)()>(GetProcAddress(oculus, "RewritePointers"));
    auto* frames = reinterpret_cast<volatile long*>(GetProcAddress(ovr, "g_frames"));

    pox::SharedMapping map;
    if (!map.Open()) {
        puts("no shared memory");
        return 1;
    }
    pox::SharedHeader* h = map.header();
    InterlockedExchange64(&h->viewerTickMs, 0);
    const auto viewerHere = [&] { InterlockedExchange64(&h->viewerTickMs, static_cast<LONG64>(GetTickCount64())); };

    puts("-- loading and installing");
    HMODULE driver = nullptr;
    Provider* p = LoadDriver(argv[1], &driver);
    CHECK(p != nullptr);
    if (!p) return 1;
    CHECK(p->Init(nullptr) == 0);
    CHECK(g_direct());  // nothing changes before the first RunFrame
    CHECK(!pox::CaptureDriverActive());
    p->RunFrame();
    CHECK(!g_direct());  // installed
    CHECK(pox::CaptureDriverActive());  // and says so, so the viewer skips the compositor DLL

    puts("-- no viewer: frames pass through, nothing is copied");
    {
        const LONG64 seq = h->latestSeq;
        const long before = *frames;
        for (int i = 0; i < 5; ++i) CHECK(Submit(0.01f * i, 2, i % 2 == 1) == 7);
        CHECK(*frames == before + 5);
        CHECK(h->latestSeq == seq);
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    dev.As(&dxgi);
    dxgi->GetAdapter(&adapter);
    pox::CaptureReader reader;
    CHECK(reader.Init(dev.Get(), adapter.Get()));

    // Reads the newest frame and checks it is the image committed for it, with its pose, FOV and used area.
    const auto checkFrame = [&](float yaw, int mainEye, bool both) {
        pox::CaptureReader::Frame f{};
        if (!reader.Next(h, &f)) return false;
        uint8_t m[4] = {}, o[4] = {};
        const bool readOk = Pixel(dev.Get(), ctx.Get(), f.srv, m) && (!both || (f.otherSrv && Pixel(dev.Get(), ctx.Get(), f.otherSrv, o)));
        const int expected = ExpectedColour();
        // Left eye red, right eye blue.
        const auto colourOk = [&](const uint8_t* px, int eye) {
            return eye == 0 ? std::abs(px[0] - expected) <= 2 && px[2] == 0 : std::abs(px[2] - expected) <= 2 && px[0] == 0;
        };
        const bool colours = readOk && colourOk(m, mainEye) && (!both || colourOk(o, mainEye ^ 1));
        const float x = mainEye == 0 ? -0.032f : 0.032f;
        const bool pose = std::fabs(f.info.orientation[1] - std::sin(yaw * 0.5f)) < 1e-5f && std::fabs(f.info.position[0] - x) < 1e-5f &&
                          (!both || std::fabs(f.info.other.position[0] + x) < 1e-5f);
        // The fake's FOV: left eye left 1.2 / right 0.8, right eye the mirror; up 1.0, down 0.9.
        const float left = mainEye == 0 ? 1.2f : 0.8f, right = mainEye == 0 ? 0.8f : 1.2f;
        const bool fov = std::fabs(f.info.tanLeft + left) < 1e-5f && std::fabs(f.info.tanRight - right) < 1e-5f && std::fabs(f.info.tanUp - 1.0f) < 1e-5f &&
                         std::fabs(f.info.tanDown + 0.9f) < 1e-5f;
        const bool area = std::fabs(f.info.uMax - 400.0f / 512.0f) < 1e-4f && std::fabs(f.info.vMax - 300.0f / 512.0f) < 1e-4f;
        const bool shape = f.info.hasOther == (both ? 1 : 0);
        if (!(colours && pose && fov && area && shape))
            printf("   frame %lld: main %u,%u,%u other %u,%u,%u expected %d | colours %d pose %d fov %d area %d both %d\n", g_commits, m[0], m[1], m[2], o[0], o[1],
                   o[2], expected, colours, pose, fov, area, shape);
        return colours && pose && fov && area && shape;
    };

    puts("-- viewer running: each frame arrives as the image just committed, with its pose, FOV and used area");
    {
        InterlockedExchange(&h->requestedEye, 0);
        InterlockedExchange(&h->requestBothEyes, 1);
        int good = 0;
        for (int k = 0; k < 12; ++k) {
            viewerHere();
            const float yaw = 0.05f * k;
            CHECK(Submit(yaw, 2, k % 2 == 1) == 7);  // through both functions
            if (checkFrame(yaw, 0, true)) ++good;
        }
        printf("   both eyes, main left: %d of 12 right\n", good);
        CHECK(good == 12);
        CHECK(h->producerPid == GetCurrentProcessId());
        // The right eye as the main one, then one eye alone.
        InterlockedExchange(&h->requestedEye, 1);
        good = 0;
        for (int k = 0; k < 6; ++k) {
            viewerHere();
            CHECK(Submit(0.1f * k) == 7);
            if (checkFrame(0.1f * k, 1, true)) ++good;
        }
        InterlockedExchange(&h->requestBothEyes, 0);
        for (int k = 0; k < 6; ++k) {
            viewerHere();
            CHECK(Submit(0.1f * k) == 7);
            if (checkFrame(0.1f * k, 1, false)) ++good;
        }
        printf("   main right, both eyes then one: %d of 12 right\n", good);
        CHECK(good == 12);
        InterlockedExchange(&h->requestedEye, 0);
        InterlockedExchange(&h->requestBothEyes, 1);
    }

    puts("-- SteamVR's own single layer (menus, dashboard, loading): nothing is copied");
    {
        const LONG64 seq = h->latestSeq;
        for (int i = 0; i < 4; ++i) {
            viewerHere();
            CHECK(Submit(0.0f, 1) == 7);
        }
        CHECK(h->latestSeq == seq);
    }

    puts("-- an OpenXR game's own layer is publishing: the driver stands back, then takes over again");
    {
        // Pretend another process (pid 4, not SteamVR's) published a frame of its own.
        const auto otherPublishes = [&] {
            h->producerPid = 4;
            InterlockedExchange(&h->generation, 1000);
            InterlockedExchange64(&h->latestSeq, h->latestSeq + 1);
        };
        int copied = 0;
        for (int i = 0; i < 6; ++i) {
            viewerHere();
            otherPublishes();
            const LONG64 seq = h->latestSeq;
            CHECK(Submit(0.0f) == 7);
            if (h->latestSeq != seq) ++copied;
            Sleep(20);
        }
        printf("   frames copied while the other source was active: %d of 6\n", copied);
        CHECK(copied == 0);
        Sleep(700);  // the other source has gone quiet
        int good = 0;
        for (int k = 0; k < 4; ++k) {
            viewerHere();
            CHECK(Submit(0.2f) == 7);
            if (checkFrame(0.2f, 0, true)) ++good;
        }
        printf("   after it stopped: %d of 4 right, header names this process: %d\n", good, h->producerPid == GetCurrentProcessId());
        CHECK(good == 4);
        CHECK(h->producerPid == GetCurrentProcessId());
    }

    puts("-- an older OpenXR layer that doesn't rename the header: the driver still stands back");
    {
        // Its frames carry its own generation, but the header still names the driver (as the installed layer did
        // before ClaimHeader, which made the two take turns frame by frame).
        const auto oldLayerPublishes = [&] {
            const LONG64 seq = h->latestSeq + 1;
            h->frames[seq % pox::kSlots].generation = 999;
            InterlockedExchange64(&h->latestSeq, seq);
        };
        CHECK(h->producerPid == GetCurrentProcessId());
        int copied = 0;
        for (int i = 0; i < 6; ++i) {
            viewerHere();
            oldLayerPublishes();
            const LONG64 seq = h->latestSeq;
            CHECK(Submit(0.0f) == 7);
            if (h->latestSeq != seq) ++copied;
            Sleep(20);
        }
        printf("   frames copied while it was active: %d of 6\n", copied);
        CHECK(copied == 0);
        Sleep(700);
        viewerHere();
        CHECK(Submit(0.2f) == 7);
        CHECK(checkFrame(0.2f, 0, true));
    }

    puts("-- the oculus driver rewrites its pointers: the driver finds them again");
    {
        rewrite();
        CHECK(g_direct());
        const LONG64 seq = h->latestSeq;
        viewerHere();
        CHECK(Submit(0.0f) == 7);
        CHECK(h->latestSeq == seq);  // bypassed for now
        const uint64_t start = GetTickCount64();
        while (g_direct() && GetTickCount64() - start < 5000) {
            p->RunFrame();
            Sleep(50);
        }
        printf("   back in after %llu ms\n", static_cast<unsigned long long>(GetTickCount64() - start));
        CHECK(!g_direct());
        viewerHere();
        CHECK(Submit(0.3f) == 7);
        CHECK(checkFrame(0.3f, 0, true));
    }

    puts("-- shutdown: the pointers are put back and frames still pass after unloading");
    {
        p->Cleanup();
        CHECK(g_direct());
        CHECK(!pox::CaptureDriverActive());
        FreeLibrary(driver);
        const long before = *frames;
        CHECK(Submit(0.0f) == 7);
        CHECK(*frames == before + 1);
    }

    puts("-- off switch: with capture_driver_off present, the driver stays idle");
    {
        const std::wstring off = dir + L"\\capture_driver_off";
        HANDLE f = CreateFileW(off.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        CloseHandle(f);
        Provider* q = LoadDriver(argv[1], &driver);
        CHECK(q != nullptr);
        if (q) {
            q->Init(nullptr);
            for (int i = 0; i < 4; ++i) {
                q->RunFrame();
                Sleep(200);
            }
            CHECK(g_direct());
            CHECK(!pox::CaptureDriverActive());  // idle: the viewer should fall back to the compositor DLL
            q->Cleanup();
        }
        FreeLibrary(driver);
        DeleteFileW(off.c_str());
    }

    // The log says what happened, in the test folder.
    {
        FILE* f = nullptr;
        _wfopen_s(&f, (dir + L"\\capture_driver.log").c_str(), L"r");
        CHECK(f != nullptr);
        std::string text;
        if (f) {
            char buf[512];
            while (fgets(buf, sizeof(buf), f)) text += buf;
            fclose(f);
        }
        CHECK(text.find("installed:") != std::string::npos);
        CHECK(text.find("pointers changed") != std::string::npos);
        CHECK(text.find("staying idle") != std::string::npos);
    }

    puts(g_failures ? "test_capture_driver: FAILED" : "test_capture_driver: all passed");
    return g_failures ? 1 : 0;
}
