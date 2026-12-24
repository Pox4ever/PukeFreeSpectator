// Minimizes a real viewer and checks that a screen recorder still gets a moving picture: it looks through
// Windows.Graphics.Capture, which is what OBS's Window Capture uses. A viewer window shows for about 15 seconds. It runs
// under its own names and settings, so a running game and your own viewer aren't touched. Run build.cmd first.
//
//   build\test_minimize.exe [viewer exe, default pox_viewer.exe beside this one]
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <cstdio>
#include <string>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

namespace {

int g_failed = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

// Starts a program in a job that ends with this test, so nothing is left behind if the test fails.
HANDLE Start(HANDLE job, std::wstring command, DWORD* pid) {
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return nullptr;
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    *pid = pi.dwProcessId;
    return pi.hProcess;
}

HWND ViewerWindow(DWORD pid) {
    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, L"PoxVrViewer.Mozilla", nullptr)) != nullptr;) {
        DWORD owner = 0;
        GetWindowThreadProcessId(h, &owner);
        if (owner == pid) return h;
    }
    return nullptr;
}

class Recorder {
public:
    bool Start(HWND window) {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device_.put(), nullptr,
                                     context_.put())))
            return false;
        winrt::com_ptr<IInspectable> inspectable;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(device_.as<IDXGIDevice>().get(), inspectable.put()))) return false;
        const auto device = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();
        const auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        if (FAILED(interop->CreateForWindow(window, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)))) return false;
        pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
        session_ = pool_.CreateCaptureSession(item);
        session_.StartCapture();
        return true;
    }
    void Stop() {
        if (session_) session_.Close();
        if (pool_) pool_.Close();
    }

    struct Result {
        int frames = 0, black = 0, changed = 0;
        int width = 0, height = 0;
    };
    // What a recorder gets in `ms`: how many frames, how many of them black, and how many that differ from the one before.
    Result Watch(int ms) {
        while (pool_.TryGetNextFrame()) {}  // from before
        Result r;
        const uint64_t end = GetTickCount64() + ms;
        while (GetTickCount64() < end) {
            const auto frame = pool_.TryGetNextFrame();
            if (!frame) {
                Sleep(1);
                continue;
            }
            winrt::com_ptr<ID3D11Texture2D> texture;
            const auto access = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            if (FAILED(access->GetInterface(IID_PPV_ARGS(texture.put())))) continue;
            r.width = frame.ContentSize().Width;
            r.height = frame.ContentSize().Height;
            Look(texture.get(), &r);
        }
        return r;
    }

private:
    void Look(ID3D11Texture2D* texture, Result* r) {
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        winrt::com_ptr<ID3D11Texture2D> staging;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(device_->CreateTexture2D(&d, nullptr, staging.put()))) return;
        context_->CopyResource(staging.get(), texture);
        if (FAILED(context_->Map(staging.get(), 0, D3D11_MAP_READ, 0, &m))) return;
        // A grid of points in the middle, away from the title bar and the edges.
        uint32_t bright = 0, hash = 2166136261u;
        for (UINT y = 0; y < 32; ++y)
            for (UINT x = 0; x < 32; ++x) {
                const auto* p = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(d.Height / 4 + y * d.Height / 64) * m.RowPitch + static_cast<size_t>(d.Width / 4 + x * d.Width / 64) * 4;
                bright += p[0] + p[1] + p[2] > 30;
                for (int i = 0; i < 3; ++i) hash = (hash ^ p[i]) * 16777619u;
            }
        context_->Unmap(staging.get(), 0);
        ++r->frames;
        r->black += bright < 32 * 32 / 10;
        r->changed += hash != lastHash_;
        lastHash_ = hash;
    }

    winrt::com_ptr<ID3D11Device> device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    wgc::Direct3D11CaptureFramePool pool_{nullptr};
    wgc::GraphicsCaptureSession session_{nullptr};
    uint32_t lastHash_ = 0;
};

Recorder::Result g_normal;
void CheckPicture(Recorder& recorder, const char* when) {
    const Recorder::Result r = recorder.Watch(1500);
    printf("%s: %d frames, %d new pictures, %d black, %dx%d\n", when, r.frames, r.changed, r.black, r.width, r.height);
    Check(r.frames > 0 && r.black == 0, "never black");
    Check(r.changed >= 20 && (!g_normal.frames || r.changed * 2 >= g_normal.changed), "keeps moving");
    if (g_normal.frames) Check(r.width == g_normal.width && r.height == g_normal.height, "same size");
}

bool OutOfSight(HWND h) { return !IsIconic(h) && IsWindowVisible(h) && !MonitorFromWindow(h, MONITOR_DEFAULTTONULL); }

// Brings the viewer to the front, as its taskbar button does. Windows may refuse that to a program in the background; then
// the viewer is told the same thing directly.
void BringBack(HWND h) {
    SetForegroundWindow(h);
    Sleep(300);
    if (OutOfSight(h)) {
        puts("  (Windows refused the switch, so sending the message it would send)");
        SendMessageW(h, WM_ACTIVATE, WA_ACTIVE, 0);
    }
    Sleep(300);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    winrt::init_apartment();
    wchar_t self[MAX_PATH] = {}, temp[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring dir = std::wstring(self).substr(0, std::wstring(self).find_last_of(L'\\') + 1);
    const std::wstring viewer = argc > 1 ? argv[1] : dir + L"pox_viewer.exe";
    GetTempPathW(MAX_PATH, temp);
    const std::wstring settings = std::wstring(temp) + L"pox_minimize_test";
    CreateDirectoryW(settings.c_str(), nullptr);
    SetEnvironmentVariableW(L"POX_VIEWER_TEST_DIR", settings.c_str());
    SetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", L".minimizetest");

    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    DWORD gamePid = 0, viewerPid = 0;
    const HANDLE game = Start(job, L"\"" + dir + L"fake_game.exe\" \"" + dir + L"pox_layer.dll\" 40", &gamePid);
    const HANDLE shown = Start(job, L"\"" + viewer + L"\"", &viewerPid);
    if (!game || !shown) {
        puts("could not start the fake game and the viewer");
        return 1;
    }
    HWND h = nullptr;
    for (int i = 0; i < 100 && !(h = ViewerWindow(viewerPid)); ++i) Sleep(50);
    if (!h) {
        puts("no viewer window");
        return 1;
    }
    Sleep(2000);
    Recorder recorder;
    if (!recorder.Start(h)) {
        puts("could not record the window");
        return 1;
    }
    Sleep(500);
    RECT before{}, after{};
    GetWindowRect(h, &before);
    CheckPicture(recorder, "window open");
    g_normal = recorder.Watch(1500);

    PostMessageW(h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    Sleep(500);
    CheckPicture(recorder, "after its minimize button");
    Check(OutOfSight(h), "out of sight");
    Check(GetForegroundWindow() != h, "not in front any more");
    BringBack(h);
    GetWindowRect(h, &after);
    Check(EqualRect(&before, &after), "back where it was");

    ShowWindowAsync(h, SW_MINIMIZE);
    Sleep(700);
    CheckPicture(recorder, "after another program minimized it");
    Check(OutOfSight(h), "out of sight");
    ShowWindowAsync(h, SW_MINIMIZE);  // and again, while it's out of sight
    Sleep(700);
    CheckPicture(recorder, "minimized twice");
    Check(OutOfSight(h), "out of sight");
    BringBack(h);
    GetWindowRect(h, &after);
    Check(EqualRect(&before, &after), "back where it was");
    CheckPicture(recorder, "window open again");

    recorder.Stop();
    PostMessageW(h, WM_CLOSE, 0, 0);
    Check(WaitForSingleObject(shown, 8000) == WAIT_OBJECT_0, "viewer closes");
    CloseHandle(job);  // ends the fake game
    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
