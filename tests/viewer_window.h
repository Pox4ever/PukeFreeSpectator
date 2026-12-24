// Runs a real viewer and looks at its window through Windows.Graphics.Capture, which is what OBS's Window Capture uses.
#pragma once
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

#include <dwmapi.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

inline int g_failed = 0;
inline void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

// Starts a program in a job that ends with this test, so nothing is left behind if the test fails.
inline HANDLE Start(HANDLE job, std::wstring command, DWORD* pid) {
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return nullptr;
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    *pid = pi.dwProcessId;
    return pi.hProcess;
}

inline HWND ViewerWindow(DWORD pid) {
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

    // One picture of the window as it is now: 4 bytes a pixel, blue first, with the alpha OBS blends by.
    struct Picture {
        std::vector<uint8_t> bgra;
        int width = 0, height = 0;
    };
    Picture Snapshot(int waitMs = 3000) {
        Picture out;
        const uint64_t end = GetTickCount64() + waitMs;
        while (GetTickCount64() < end) {
            const auto frame = pool_.TryGetNextFrame();
            if (!frame) {
                Sleep(1);
                continue;
            }
            winrt::com_ptr<ID3D11Texture2D> texture, staging;
            const auto access = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(access->GetInterface(IID_PPV_ARGS(texture.put()))) || !Read(texture.get(), staging, &m)) break;
            out.width = frame.ContentSize().Width;
            out.height = frame.ContentSize().Height;
            for (int y = 0; y < out.height; ++y) {
                const auto* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                out.bgra.insert(out.bgra.end(), row, row + static_cast<size_t>(out.width) * 4);
            }
            context_->Unmap(staging.get(), 0);
            break;
        }
        return out;
    }

private:
    bool Read(ID3D11Texture2D* texture, winrt::com_ptr<ID3D11Texture2D>& staging, D3D11_MAPPED_SUBRESOURCE* m) {
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&d, nullptr, staging.put()))) return false;
        context_->CopyResource(staging.get(), texture);
        return SUCCEEDED(context_->Map(staging.get(), 0, D3D11_MAP_READ, 0, m));
    }
    void Look(ID3D11Texture2D* texture, Result* r) {
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        winrt::com_ptr<ID3D11Texture2D> staging;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (!Read(texture, staging, &m)) return;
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

// Goes by a window's size the way OBS 33's Window Capture does (libobs-winrt/winrt-capture.cpp), "Client Area" on: a picture with
// a new size only makes it prepare for that size, and the next one is taken at it. A window that then stays as it is never
// sends that one, and OBS keeps showing the old size.
class ObsCapture {
public:
    bool Start(HWND window) {
        window_ = window;
        winrt::com_ptr<ID3D11Device> device;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr)))
            return false;
        winrt::com_ptr<IInspectable> inspectable;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), inspectable.put()))) return false;
        device_ = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();
        const auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        if (FAILED(interop->CreateForWindow(window, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)))) return false;
        size_ = item.Size();
        pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(device_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size_);
        session_ = pool_.CreateCaptureSession(item);
        session_.StartCapture();
        return true;
    }
    void Stop() {
        if (session_) session_.Close();
        if (pool_) pool_.Close();
    }
    // Takes what comes in `ms`, and returns how many pictures that was.
    int Watch(int ms) {
        int frames = 0;
        for (const uint64_t end = GetTickCount64() + ms; GetTickCount64() < end;) {
            const auto frame = pool_.TryGetNextFrame();
            if (!frame) {
                Sleep(1);
                continue;
            }
            ++frames;
            const auto surface = frame.Surface().Description();
            const DPI_AWARENESS_CONTEXT before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            RECT client{}, outer{};
            POINT corner{};
            GetClientRect(window_, &client);
            DwmGetWindowAttribute(window_, DWMWA_EXTENDED_FRAME_BOUNDS, &outer, sizeof(outer));
            ClientToScreen(window_, &corner);
            SetThreadDpiAwarenessContext(before);
            width = std::min<int>(client.right, surface.Width - std::max<int>(0, corner.x - outer.left));
            height = std::min<int>(client.bottom, surface.Height - std::max<int>(0, corner.y - outer.top));
            const auto now = frame.ContentSize();
            if (now == size_) continue;
            size_ = now;
            pool_.Recreate(device_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size_);
        }
        return frames;
    }
    int width = 0, height = 0;  // of the picture OBS has now

private:
    HWND window_ = nullptr;
    wgd::Direct3D11::IDirect3DDevice device_{nullptr};
    winrt::Windows::Graphics::SizeInt32 size_{};
    wgc::Direct3D11CaptureFramePool pool_{nullptr};
    wgc::GraphicsCaptureSession session_{nullptr};
};
