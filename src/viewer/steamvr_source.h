// Game-independent capture from SteamVR's mirror texture. It works with any game SteamVR is running,
// with nothing loaded into the game. OpenVR documents this image as "composited", so overlays are
// expected to be part of it. Loads SteamVR's own openvr_api.dll, and never starts SteamVR itself.
#pragma once
#include <d3d11.h>
#include <dxgi1_6.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#pragma warning(push)
#pragma warning(disable : 4005 4100 4127 4996)
#include <openvr.h>
#pragma warning(pop)

#include "../common/shared.h"
#include "../common/stabilizer.h"

namespace pox {

// Measured with mirror_probe: the render pose from frame timing matches the mirror image at about 1:1
// with almost no delay, while the latest pose overshoots it by 30-65%.
enum class MirrorPoseMode { RenderPose, Latest };

class SteamVrSource {
public:
    ~SteamVrSource() { Shutdown(); }

    bool Connected() const { return system_ != nullptr; }
    vr::IVRCompositor* Compositor() const { return compositor_; }

    // Attaches if SteamVR is running. Safe to call often; retries at most every two seconds.
    bool TryConnect() {
        if (system_) return true;
        const uint64_t now = GetTickCount64();
        if (now - lastAttemptMs_ < 2000) return false;
        lastAttemptMs_ = now;
        if (!LoadApi()) return false;
        vr::EVRInitError error = vr::VRInitError_None;
        init_(&error, vr::VRApplication_Background, "");
        if (error != vr::VRInitError_None) return false;
        system_ = static_cast<vr::IVRSystem*>(getInterface_(vr::IVRSystem_Version, &error));
        compositor_ = static_cast<vr::IVRCompositor*>(getInterface_(vr::IVRCompositor_Version, &error));
        if (!system_ || !compositor_) {
            Shutdown();
            return false;
        }
        return true;
    }

    bool AdapterLuid(LUID* out) {
        if (!system_) return false;
        int32_t index = 0;
        system_->GetDXGIOutputInfo(&index);
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        if (index < 0 || FAILED(factory->EnumAdapters1(static_cast<UINT>(index), &adapter))) return false;
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        *out = d.AdapterLuid;
        return true;
    }

    struct Frame {
        FrameInfo info;
        ID3D11ShaderResourceView* srv;
    };

    // Copies the current mirror image for one eye. Returns false if SteamVR has none yet.
    bool Next(ID3D11Device* device, ID3D11DeviceContext* ctx, int eye, MirrorPoseMode poseMode, Frame* out) {
        if (!system_) return false;
        if (!PumpEvents()) return false;
        // One image, one pose. Warping the same image again with a newer pose would add jitter.
        // mirror_probe found same-frame pairing leaves less shake than moving a frame either way.
        vr::Compositor_FrameTiming timing{};
        timing.m_nSize = sizeof(timing);
        const bool haveTiming = compositor_->GetFrameTiming(&timing, 0) && timing.m_HmdPose.bPoseIsValid;
        if (poseMode == MirrorPoseMode::RenderPose) {
            if (!haveTiming) return false;
            if (timing.m_nFrameIndex == lastFrameIndex_ && timing.m_nNumFramePresents == lastFramePresents_) return false;
        }
        const uint64_t now = GetTickCount64();
        // Reopen now and then: SteamVR swaps the texture when its render resolution changes.
        if (device != device_ || eye != eye_ || now - lastOpenMs_ > 2000) ReleaseMirror();
        if (!mirrorSrv_) {
            void* srv = nullptr;
            const auto e = compositor_->GetMirrorTextureD3D11(eye == 0 ? vr::Eye_Left : vr::Eye_Right, device, &srv);
            if (e != vr::VRCompositorError_None || !srv) return false;
            mirrorSrv_ = static_cast<ID3D11ShaderResourceView*>(srv);
            device_ = device;
            eye_ = eye;
            lastOpenMs_ = now;
            Microsoft::WRL::ComPtr<ID3D11Resource> res;
            mirrorSrv_->GetResource(&res);
            res.As(&mirrorTex_);
            res.As(&keyedMutex_);
        }
        if (!mirrorTex_ || !EnsureLocal(device)) return false;

        const bool locked = keyedMutex_ && SUCCEEDED(keyedMutex_->AcquireSync(0, 5));
        if (keyedMutex_ && !locked) return false;
        ctx->CopyResource(local_.Get(), mirrorTex_.Get());
        if (locked) keyedMutex_->ReleaseSync(0);

        vr::HmdMatrix34_t head{};
        if (poseMode == MirrorPoseMode::RenderPose) {
            head = timing.m_HmdPose.mDeviceToAbsoluteTracking;
            lastFrameIndex_ = timing.m_nFrameIndex;
            lastFramePresents_ = timing.m_nNumFramePresents;
        } else {
            vr::TrackedDevicePose_t pose{};
            system_->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.0f, &pose, 1);
            if (!pose.bPoseIsValid) return false;
            head = pose.mDeviceToAbsoluteTracking;
        }
        const Quat headQ = QuatFromMatrix(head);
        const Quat eyeQ = QuatFromMatrix(system_->GetEyeToHeadTransform(eye == 0 ? vr::Eye_Left : vr::Eye_Right));
        const Quat q = Normalize(Mul(headQ, eyeQ));
        float left = -1, right = 1, top = -1, bottom = 1;
        system_->GetProjectionRaw(eye == 0 ? vr::Eye_Left : vr::Eye_Right, &left, &right, &top, &bottom);

        FrameInfo& f = out->info;
        f = {};
        f.orientation[0] = q.x;
        f.orientation[1] = q.y;
        f.orientation[2] = q.z;
        f.orientation[3] = q.w;
        f.tanLeft = left;
        f.tanRight = right;
        // OpenVR's names are swapped: "bottom" is the up tangent and "top" the down one (see pox_compositor.cpp).
        f.tanUp = bottom;
        f.tanDown = top;
        f.uMax = f.vMax = 1.0f;
        f.fenceValue = timing.m_nFrameIndex;  // not a fence on this path; only used by the diagnostic log
        // Our own clock: the timing struct's system time was seen jumping by thousands of seconds, which
        // made the stabilizer snap.
        f.displayTimeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        out->srv = localSrv_.Get();
        return true;
    }

    static Quat QuatFromMatrix(const vr::HmdMatrix34_t& m) {
        const float (*r)[4] = m.m;
        const float trace = r[0][0] + r[1][1] + r[2][2];
        Quat q;
        if (trace > 0) {
            const float s = std::sqrt(trace + 1.0f) * 2.0f;
            q = {(r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s, 0.25f * s};
        } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
            const float s = std::sqrt(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f;
            q = {0.25f * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s, (r[2][1] - r[1][2]) / s};
        } else if (r[1][1] > r[2][2]) {
            const float s = std::sqrt(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f;
            q = {(r[0][1] + r[1][0]) / s, 0.25f * s, (r[1][2] + r[2][1]) / s, (r[0][2] - r[2][0]) / s};
        } else {
            const float s = std::sqrt(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f;
            q = {(r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25f * s, (r[1][0] - r[0][1]) / s};
        }
        return Normalize(q);
    }

    void Shutdown() {
        ReleaseMirror();
        localSrv_.Reset();
        local_.Reset();
        if (system_ && shutdown_) shutdown_();
        system_ = nullptr;
        compositor_ = nullptr;
    }

private:
    bool LoadApi() {
        if (module_) return true;
        PWSTR raw = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw))) return false;
        std::wstring vrpath = std::wstring(raw) + L"\\openvr\\openvrpaths.vrpath";
        CoTaskMemFree(raw);
        std::ifstream file(vrpath);
        std::stringstream text;
        text << file.rdbuf();
        const std::string s = text.str();
        size_t p = s.find("\"runtime\"");
        if (p == std::string::npos) return false;
        p = s.find('[', p);
        if (p == std::string::npos) return false;
        p = s.find('"', p);
        if (p == std::string::npos) return false;
        std::string dir;
        for (++p; p < s.size() && s[p] != '"'; ++p) {
            if (s[p] == '\\' && p + 1 < s.size()) ++p;
            dir += s[p];
        }
        module_ = LoadLibraryA((dir + "\\bin\\win64\\openvr_api.dll").c_str());
        if (!module_) return false;
        init_ = reinterpret_cast<InitFn>(GetProcAddress(module_, "VR_InitInternal2"));
        shutdown_ = reinterpret_cast<ShutdownFn>(GetProcAddress(module_, "VR_ShutdownInternal"));
        getInterface_ = reinterpret_cast<GetInterfaceFn>(GetProcAddress(module_, "VR_GetGenericInterface"));
        return init_ && shutdown_ && getInterface_;
    }

    // SteamVR waits for apps to acknowledge when it shuts down.
    bool PumpEvents() {
        vr::VREvent_t event{};
        while (system_->PollNextEvent(&event, sizeof(event))) {
            if (event.eventType == vr::VREvent_Quit) {
                system_->AcknowledgeQuit_Exiting();
                Shutdown();
                return false;
            }
        }
        return true;
    }

    bool EnsureLocal(ID3D11Device* device) {
        D3D11_TEXTURE2D_DESC d{};
        mirrorTex_->GetDesc(&d);
        if (local_) {
            D3D11_TEXTURE2D_DESC c{};
            local_->GetDesc(&c);
            Microsoft::WRL::ComPtr<ID3D11Device> owner;
            local_->GetDevice(&owner);
            if (owner.Get() == device && c.Width == d.Width && c.Height == d.Height && c.Format == d.Format) return true;
        }
        localSrv_.Reset();
        local_.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC source{};
        mirrorSrv_->GetDesc(&source);
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = 0;
        d.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &local_))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = source.Format;
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        return SUCCEEDED(device->CreateShaderResourceView(local_.Get(), &v, &localSrv_));
    }

    void ReleaseMirror() {
        keyedMutex_.Reset();
        mirrorTex_.Reset();
        if (mirrorSrv_ && compositor_) compositor_->ReleaseMirrorTextureD3D11(mirrorSrv_);
        mirrorSrv_ = nullptr;
    }

    using InitFn = uint32_t(VR_CALLTYPE*)(vr::EVRInitError*, vr::EVRApplicationType, const char*);
    using ShutdownFn = void(VR_CALLTYPE*)();
    using GetInterfaceFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);

    HMODULE module_ = nullptr;
    InitFn init_ = nullptr;
    ShutdownFn shutdown_ = nullptr;
    GetInterfaceFn getInterface_ = nullptr;
    vr::IVRSystem* system_ = nullptr;
    vr::IVRCompositor* compositor_ = nullptr;
    ID3D11ShaderResourceView* mirrorSrv_ = nullptr;
    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> mirrorTex_;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> local_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> localSrv_;
    int eye_ = 0;
    uint32_t lastFrameIndex_ = 0;
    uint32_t lastFramePresents_ = 0;
    uint64_t lastAttemptMs_ = 0;
    uint64_t lastOpenMs_ = 0;
};

}  // namespace pox
