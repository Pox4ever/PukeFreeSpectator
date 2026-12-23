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
#include <utility>

#pragma warning(push)
#pragma warning(disable : 4005 4100 4127 4996)
#include <openvr.h>
#pragma warning(pop)

#include "../common/shared.h"
#include "../common/stabilizer.h"
#include "lens_mask.h"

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
        if (pox::UnderTest()) return false;  // never the player's SteamVR from a test
        const uint64_t now = GetTickCount64();
        if (now < nextAttemptMs_) return false;
        nextAttemptMs_ = now + 2000;
        if (!LoadApi()) return false;
        vr::EVRInitError error = vr::VRInitError_None;
        init_(&error, vr::VRApplication_Background, "");
        if (error != vr::VRInitError_None) return false;
        system_ = static_cast<vr::IVRSystem*>(getInterface_(vr::IVRSystem_Version, &error));
        compositor_ = static_cast<vr::IVRCompositor*>(getInterface_(vr::IVRCompositor_Version, &error));
        applications_ = static_cast<vr::IVRApplications*>(getInterface_(vr::IVRApplications_Version, &error));
        overlays_ = static_cast<vr::IVROverlay*>(getInterface_(vr::IVROverlay_Version, &error));
        if (!system_ || !compositor_) {
            Shutdown();
            return false;
        }
        ++connections_;
        return true;
    }

    // Counts connections, so a caller can do something once per connection.
    int Connections() const { return connections_; }
    // The part of an eye's picture that the headset's lenses can't show, which most games leave black. Asked once per
    // connection, and kept after it: it's the same headset. Empty if SteamVR has none.
    const LensMask& Lens(int eye) {
        const uint64_t now = GetTickCount64();
        if (system_ && lensOn_ != connections_ && now >= nextLensMs_) {
            nextLensMs_ = now + 2000;
            LensMask found[2];
            for (int e = 0; e < 2; ++e) {
                const vr::HiddenAreaMesh_t mesh = system_->GetHiddenAreaMesh(e == 0 ? vr::Eye_Left : vr::Eye_Right);
                if (mesh.pVertexData) found[e] = LensMaskFrom(mesh.pVertexData->v, mesh.unTriangleCount);
            }
            if (!found[0].reach.empty() && !found[1].reach.empty()) {
                for (int e = 0; e < 2; ++e) lens_[e] = std::move(found[e]);
                lensOn_ = connections_;
            }
        }
        return lens_[eye];
    }
    // SteamVR asked its apps to quit, since the last call.
    bool TakeQuit() { return std::exchange(quit_, false); }
    // Answers SteamVR's events while connected, such as its request to quit.
    void KeepUp() {
        if (system_) PumpEvents();
    }
    // SteamVR gives the headset driver the game's own image only while some overlay is visible, with the overlays in a
    // second layer. With none, it draws everything into one image, and the capture driver, which can't tell that from one
    // with a menu in it, sends nothing (measured in Into the Radius: 0 or 90 frames a second, following this overlay).
    // So this shows an overlay of our own: 1 cm, and fully transparent.
    void KeepLayersApart(bool on) {
        if (!system_ || !overlays_) return;
        if (on && overlay_ == vr::k_ulOverlayHandleInvalid) {
            if (overlays_->CreateOverlay("pukefreespectator.layers", "PukeFreeSpectator (invisible)", &overlay_) != vr::VROverlayError_None) {
                overlay_ = vr::k_ulOverlayHandleInvalid;
                return;
            }
            uint8_t clear[16 * 16 * 4] = {};
            const vr::HmdMatrix34_t ahead{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -2}}};
            overlays_->SetOverlayRaw(overlay_, clear, 16, 16, 4);
            overlays_->SetOverlayWidthInMeters(overlay_, 0.01f);
            overlays_->SetOverlayTransformTrackedDeviceRelative(overlay_, vr::k_unTrackedDeviceIndex_Hmd, &ahead);
            overlayShown_ = false;
        }
        if (overlay_ == vr::k_ulOverlayHandleInvalid || on == overlayShown_) return;
        if ((on ? overlays_->ShowOverlay(overlay_) : overlays_->HideOverlay(overlay_)) == vr::VROverlayError_None) overlayShown_ = on;
    }
    // Lets go of the mirror's textures, but stays connected.
    void DropMirror() {
        ReleaseMirror();
        for (Mirror& m : mirrors_) m = {};
    }

    // Makes this program one of SteamVR's overlay apps, which SteamVR can start along with itself, as the player chooses
    // in its settings. `manifest` describes it (binary, arguments, name). A copy registered from another folder is
    // replaced. Returns what went wrong, or nothing.
    std::string Register(const std::wstring& manifest, const char* appKey, bool autoLaunch) {
        if (!applications_) return "no IVRApplications";
        char path[MAX_PATH * 3] = {};
        WideCharToMultiByte(CP_UTF8, 0, manifest.c_str(), -1, path, sizeof(path), nullptr, nullptr);
        const std::string mine = path;
        const size_t slash = mine.find_last_of("\\/") + 1;
        if (applications_->IsApplicationInstalled(appKey)) {
            // The manifest sits beside the binary, under the same name.
            char binary[MAX_PATH * 3] = {};
            applications_->GetApplicationPropertyString(appKey, vr::VRApplicationProperty_BinaryPath_String, binary, sizeof(binary));
            std::string folder = binary;
            folder = folder.substr(0, folder.find_last_of("\\/") + 1);
            if (_stricmp(folder.c_str(), mine.substr(0, slash).c_str()) != 0)
                applications_->RemoveApplicationManifest((folder + mine.substr(slash)).c_str());
        }
        if (!applications_->IsApplicationInstalled(appKey)) {
            const vr::EVRApplicationError e = applications_->AddApplicationManifest(path, false);
            if (e != vr::VRApplicationError_None) return std::string("adding the manifest: ") + applications_->GetApplicationsErrorNameFromEnum(e);
        }
        if (applications_->GetApplicationAutoLaunch(appKey) != autoLaunch) {
            const vr::EVRApplicationError e = applications_->SetApplicationAutoLaunch(appKey, autoLaunch);
            if (e != vr::VRApplicationError_None) return std::string("setting autolaunch: ") + applications_->GetApplicationsErrorNameFromEnum(e);
        }
        return {};
    }

    // The game SteamVR is showing, or 0. Call it now and then while connected: it also answers SteamVR's request to quit.
    DWORD SceneProcess() { return system_ && PumpEvents() ? compositor_->GetCurrentSceneFocusProcess() : 0; }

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
        ID3D11ShaderResourceView* otherSrv;  // the other eye, if info.hasOther
    };

    // Copies the current mirror image of the main eye, and of the other one if asked. Returns false if SteamVR has none yet.
    bool Next(ID3D11Device* device, ID3D11DeviceContext* ctx, int eye, bool bothEyes, MirrorPoseMode poseMode, Frame* out) {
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
        if (device != device_ || now - lastOpenMs_ > 2000) {
            ReleaseMirror();
            device_ = device;
            lastOpenMs_ = now;
        }
        if (!CopyEye(device, ctx, eye)) return false;
        const bool haveOther = bothEyes && CopyEye(device, ctx, eye ^ 1);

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
        const EyeView main = ViewOf(head, eye);
        FrameInfo& f = out->info;
        f = {};
        for (int i = 0; i < 4; ++i) f.orientation[i] = main.orientation[i];
        for (int i = 0; i < 3; ++i) f.position[i] = main.position[i];
        f.tanLeft = main.tanLeft;
        f.tanRight = main.tanRight;
        f.tanUp = main.tanUp;
        f.tanDown = main.tanDown;
        f.uMax = main.uMax;
        f.vMax = main.vMax;
        f.hasOther = haveOther;
        if (haveOther) f.other = ViewOf(head, eye ^ 1);
        f.fenceValue = timing.m_nFrameIndex;  // not a fence on this path; only used by the diagnostic log
        // Our own clock: the timing struct's system time was seen jumping by thousands of seconds, which
        // made the stabilizer snap.
        f.displayTimeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        out->srv = mirrors_[eye].localSrv.Get();
        out->otherSrv = haveOther ? mirrors_[eye ^ 1].localSrv.Get() : nullptr;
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
        for (Mirror& m : mirrors_) m = {};
        if (system_ && shutdown_) shutdown_();
        system_ = nullptr;
        compositor_ = nullptr;
        applications_ = nullptr;
        overlays_ = nullptr;  // SteamVR removes our overlay along with the connection
        overlay_ = vr::k_ulOverlayHandleInvalid;
        overlayShown_ = false;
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
                quit_ = true;
                nextAttemptMs_ = GetTickCount64() + 10000;  // don't connect again to a SteamVR that's closing
                return false;
            }
        }
        return true;
    }

    // One eye's mirror: SteamVR's texture, and our copy of it.
    struct Mirror {
        ID3D11ShaderResourceView* srv = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> local;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> localSrv;
    };

    bool CopyEye(ID3D11Device* device, ID3D11DeviceContext* ctx, int eye) {
        Mirror& m = mirrors_[eye];
        if (!m.srv) {
            void* srv = nullptr;
            const auto e = compositor_->GetMirrorTextureD3D11(eye == 0 ? vr::Eye_Left : vr::Eye_Right, device, &srv);
            if (e != vr::VRCompositorError_None || !srv) return false;
            m.srv = static_cast<ID3D11ShaderResourceView*>(srv);
            Microsoft::WRL::ComPtr<ID3D11Resource> res;
            m.srv->GetResource(&res);
            res.As(&m.tex);
            res.As(&m.keyedMutex);
        }
        if (!m.tex || !EnsureLocal(device, m)) return false;
        if (m.keyedMutex && m.keyedMutex->AcquireSync(0, 5) != S_OK) return false;
        ctx->CopyResource(m.local.Get(), m.tex.Get());
        if (m.keyedMutex) m.keyedMutex->ReleaseSync(0);
        return true;
    }

    // Where an eye is and what it sees, with the head at `head`.
    EyeView ViewOf(const vr::HmdMatrix34_t& head, int eye) {
        const vr::EVREye e = eye == 0 ? vr::Eye_Left : vr::Eye_Right;
        const vr::HmdMatrix34_t toHead = system_->GetEyeToHeadTransform(e);
        const Quat q = Normalize(Mul(QuatFromMatrix(head), QuatFromMatrix(toHead)));
        EyeView v{};
        v.orientation[0] = q.x;
        v.orientation[1] = q.y;
        v.orientation[2] = q.z;
        v.orientation[3] = q.w;
        for (int r = 0; r < 3; ++r) {
            v.position[r] = head.m[r][3];
            for (int c = 0; c < 3; ++c) v.position[r] += head.m[r][c] * toHead.m[c][3];
        }
        float left = -1, right = 1, top = -1, bottom = 1;
        system_->GetProjectionRaw(e, &left, &right, &top, &bottom);
        v.tanLeft = left;
        v.tanRight = right;
        // OpenVR's names are swapped: "bottom" is the up tangent and "top" the down one (see pox_compositor.cpp).
        v.tanUp = bottom;
        v.tanDown = top;
        v.uMax = v.vMax = 1.0f;
        return v;
    }

    bool EnsureLocal(ID3D11Device* device, Mirror& m) {
        D3D11_TEXTURE2D_DESC d{};
        m.tex->GetDesc(&d);
        if (m.local) {
            D3D11_TEXTURE2D_DESC c{};
            m.local->GetDesc(&c);
            Microsoft::WRL::ComPtr<ID3D11Device> owner;
            m.local->GetDevice(&owner);
            if (owner.Get() == device && c.Width == d.Width && c.Height == d.Height && c.Format == d.Format) return true;
        }
        m.localSrv.Reset();
        m.local.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC source{};
        m.srv->GetDesc(&source);
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = 0;
        d.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &m.local))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = source.Format;
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        return SUCCEEDED(device->CreateShaderResourceView(m.local.Get(), &v, &m.localSrv));
    }

    // Keeps our copies.
    void ReleaseMirror() {
        for (Mirror& m : mirrors_) {
            m.keyedMutex.Reset();
            m.tex.Reset();
            if (m.srv && compositor_) compositor_->ReleaseMirrorTextureD3D11(m.srv);
            m.srv = nullptr;
        }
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
    vr::IVRApplications* applications_ = nullptr;
    vr::IVROverlay* overlays_ = nullptr;
    vr::VROverlayHandle_t overlay_ = vr::k_ulOverlayHandleInvalid;
    bool overlayShown_ = false;
    int connections_ = 0;
    LensMask lens_[2];
    int lensOn_ = 0;  // the connection they were asked on
    uint64_t nextLensMs_ = 0;
    bool quit_ = false;
    Mirror mirrors_[2];
    ID3D11Device* device_ = nullptr;
    uint32_t lastFrameIndex_ = 0;
    uint32_t lastFramePresents_ = 0;
    uint64_t nextAttemptMs_ = 0;
    uint64_t lastOpenMs_ = 0;
};

}  // namespace pox
