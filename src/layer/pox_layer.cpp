// OpenXR API layer. It copies one eye of the game's projection layer (or both, when the viewer asks), plus the pose
// each was rendered with, into shared textures for the viewer. It never changes what the game sends to the runtime.
// Any failure here turns capture off and leaves the game running.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <share.h>
#include <shlobj.h>
#include <wrl/client.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../common/data_dir.h"
#include "../common/shared.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kLayerName[] = "XR_APILAYER_POX_stabilizer";

std::wstring LocalDataDir() { return pox::DataDir(); }

// The folder holding this DLL. Readable in every launch, unlike the user folder in some Steam launches.
std::wstring ModuleDir() {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ModuleDir), &self) ||
        GetModuleFileNameW(self, path, MAX_PATH) == 0)
        return {};
    std::wstring dir = path;
    const size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash);
}

void Log(const char* fmt, ...) {
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    const std::wstring dir = LocalDataDir();
    FILE* f = nullptr;
    int primaryError = 0;
    if (!dir.empty()) {
        CreateDirectoryW(dir.c_str(), nullptr);
        f = _wfsopen((dir + L"\\layer.log").c_str(), L"a", _SH_DENYNO);  // _wfopen_s would lock out other games
        if (!f) primaryError = errno;
    }
    bool usedFallback = false;
    if (!f) {  // Keep a record of why the usual log can't be written.
        wchar_t temp[MAX_PATH] = {};
        if (GetTempPathW(MAX_PATH, temp) > 0) f = _wfsopen((std::wstring(temp) + L"PukeFreeSpectator-layer.log").c_str(), L"a", _SH_DENYNO);
        usedFallback = f != nullptr;
    }
    if (!f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%02d:%02d:%02d [%lu] ", t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
    if (usedFallback) fprintf(f, "(main log unavailable: folder '%ls', errno %d) ", dir.c_str(), primaryError);
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

std::wstring Lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

// The layer works for every OpenXR game unless the user listed it in disabled-games.txt, for example
// an online game with anti-cheat. For a listed game it forwards every call and hooks nothing.
bool GameIsEnabled() {
    wchar_t forced[8] = {};
    if (GetEnvironmentVariableW(L"POX_STABILIZER_FORCE_OFF", forced, 8) > 0) return false;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring exe = path;
    const size_t slash = exe.find_last_of(L"\\/");
    if (slash != std::wstring::npos) exe = exe.substr(slash + 1);
    exe = Lower(exe);

    // A list next to the DLL also counts, so an exclusion still applies if the user folder can't be read.
    bool excluded = false;
    int listsRead = 0;
    for (const std::wstring& dir : {LocalDataDir(), ModuleDir()}) {
        if (dir.empty()) continue;
        std::wifstream file(dir + L"\\disabled-games.txt");
        if (!file.is_open()) continue;
        ++listsRead;
        std::wstring line;
        while (std::getline(file, line)) {
            while (!line.empty() && std::iswspace(line.back())) line.pop_back();
            if (Lower(line) == exe) excluded = true;
        }
    }
    Log("exclude check for '%ls': %d list(s) read, %s", exe.c_str(), listsRead, excluded ? "excluded, forwarding everything" : "not excluded");
    return !excluded;
}

DXGI_FORMAT ToTypeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        default:
            return f;
    }
}

struct SourceDesc {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT mipLevels = 1;
    UINT sampleCount = 1;
};

// One eye's part of a swapchain image.
struct CopyJob {
    void* src = nullptr;
    UINT subresource = 0;
    bool uavOnly = false;
    RECT rect{};
    bool toOther = false;  // the slot's second texture (the other eye) instead of its main one
};

// Copies swapchain images to shared textures through the game's own graphics API, each job to the slot's main texture
// or, with toOther, its second one. `part` tells apart two copies into the same slot that may both be in flight (each
// eye from its own swapchain, copied as each is released).
class Backend {
public:
    virtual ~Backend() = default;
    virtual LUID AdapterLuid() = 0;
    virtual SourceDesc Describe(void* texture) = 0;
    virtual bool CreateTargets(UINT width, UINT height, DXGI_FORMAT format, DWORD pid, int generation, bool withOther) = 0;
    virtual bool Copy(const CopyJob* jobs, int count, UINT slot, uint64_t fenceValue, int part = 0) = 0;
    virtual bool FenceStuck() = 0;  // see pox::kFenceStuck
};

class D3D11Backend final : public Backend {
public:
    bool Init(ID3D11Device* device) {
        device_ = device;
        device_->GetImmediateContext(&context_);
        return SUCCEEDED(device_.As(&device5_)) && SUCCEEDED(context_.As(&context4_));
    }
    LUID AdapterLuid() override {
        LUID luid{};
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)))
            luid = desc.AdapterLuid;
        return luid;
    }
    SourceDesc Describe(void* texture) override {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(texture)->GetDesc(&d);
        return {d.Format, d.MipLevels, d.SampleDesc.Count};
    }
    bool CreateTargets(UINT width, UINT height, DXGI_FORMAT format, DWORD pid, int generation, bool withOther) override {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = width;
        d.Height = height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        auto make = [&](ComPtr<ID3D11Texture2D>& target, Handle& handle, const std::wstring& name) {
            target.Reset();
            handle.reset();
            ComPtr<IDXGIResource1> res;
            HANDLE h = nullptr;
            if (FAILED(device_->CreateTexture2D(&d, nullptr, &target)) || FAILED(target.As(&res)) ||
                FAILED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name.c_str(), &h)))
                return false;
            handle.reset(h);
            return true;
        };
        for (UINT i = 0; i < pox::kSlots; ++i) {
            if (!make(targets_[i], handles_[i], pox::SharedObjectName(pid, generation, pox::SlotName(i).c_str()))) return false;
            others_[i].Reset();
            otherHandles_[i].reset();
            if (withOther && !make(others_[i], otherHandles_[i], pox::SharedObjectName(pid, generation, pox::OtherSlotName(i).c_str()))) return false;
        }
        fence_.Reset();
        if (FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_)))) return false;
        HANDLE h = nullptr;
        if (FAILED(fence_->CreateSharedHandle(nullptr, GENERIC_ALL, pox::SharedObjectName(pid, generation, L"f").c_str(), &h)))
            return false;
        fenceHandle_.reset(h);
        return true;
    }
    bool Copy(const CopyJob* jobs, int count, UINT slot, uint64_t fenceValue, int) override {
        for (int i = 0; i < count; ++i) {
            ID3D11Texture2D* target = jobs[i].toOther ? others_[slot].Get() : targets_[slot].Get();
            if (!target) continue;
            const RECT& r = jobs[i].rect;
            const D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0, static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
            context_->CopySubresourceRegion(target, 0, 0, 0, 0, static_cast<ID3D11Texture2D*>(jobs[i].src), jobs[i].subresource, &box);
        }
        context4_->Signal(fence_.Get(), fenceValue);
        context_->Flush();
        return true;
    }
    bool FenceStuck() override { return fence_ && fence_->GetCompletedValue() == pox::kFenceStuck; }

private:
    struct HandleCloser {
        void operator()(void* h) const { if (h) CloseHandle(h); }
    };
    using Handle = std::unique_ptr<void, HandleCloser>;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Texture2D> targets_[pox::kSlots];
    ComPtr<ID3D11Texture2D> others_[pox::kSlots];
    ComPtr<ID3D11Fence> fence_;
    Handle handles_[pox::kSlots];
    Handle otherHandles_[pox::kSlots];
    Handle fenceHandle_;
};

class D3D12Backend final : public Backend {
public:
    bool Init(ID3D12Device* device, ID3D12CommandQueue* queue) {
        device_ = device;
        queue_ = queue;
        for (UINT i = 0; i < kLists; ++i) {
            if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators_[i]))) ||
                FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[i].Get(), nullptr, IID_PPV_ARGS(&lists_[i]))))
                return false;
            lists_[i]->Close();
        }
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done_)))) return false;
        idleEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return idleEvent_ != nullptr;
    }
    ~D3D12Backend() override {
        WaitIdle();
        if (idleEvent_) CloseHandle(idleEvent_);
    }
    LUID AdapterLuid() override { return device_->GetAdapterLuid(); }
    SourceDesc Describe(void* texture) override {
        const D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(texture)->GetDesc();
        return {d.Format, d.MipLevels, d.SampleDesc.Count};
    }
    bool CreateTargets(UINT width, UINT height, DXGI_FORMAT format, DWORD pid, int generation, bool withOther) override {
        WaitIdle();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = width;
        d.Height = height;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        auto make = [&](ComPtr<ID3D12Resource>& target, Handle& handle, const std::wstring& name) {
            target.Reset();
            handle.reset();
            HANDLE h = nullptr;
            if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&target))) ||
                FAILED(device_->CreateSharedHandle(target.Get(), nullptr, GENERIC_ALL, name.c_str(), &h)))
                return false;
            handle.reset(h);
            return true;
        };
        for (UINT i = 0; i < pox::kSlots; ++i) {
            if (!make(targets_[i], handles_[i], pox::SharedObjectName(pid, generation, pox::SlotName(i).c_str()))) return false;
            others_[i].Reset();
            otherHandles_[i].reset();
            if (withOther && !make(others_[i], otherHandles_[i], pox::SharedObjectName(pid, generation, pox::OtherSlotName(i).c_str()))) return false;
        }
        fence_.Reset();
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_)))) return false;
        HANDLE h = nullptr;
        if (FAILED(device_->CreateSharedHandle(fence_.Get(), nullptr, GENERIC_ALL, pox::SharedObjectName(pid, generation, L"f").c_str(), &h)))
            return false;
        fenceHandle_.reset(h);
        return true;
    }
    bool Copy(const CopyJob* jobs, int count, UINT slot, uint64_t fenceValue, int part) override {
        const UINT l = slot * 2 + (part ? 1 : 0);
        // Never stall the game. If this list's last copy hasn't finished, skip the frame.
        if (done_->GetCompletedValue() < listDone_[l]) return false;
        if (FAILED(allocators_[l]->Reset()) || FAILED(lists_[l]->Reset(allocators_[l].Get(), nullptr))) return false;

        // Both eyes can be the same subresource (side by side), which may only be transitioned once.
        D3D12_RESOURCE_BARRIER barriers[2]{};
        UINT barrierCount = 0;
        for (int i = 0; i < count; ++i) {
            auto* src = static_cast<ID3D12Resource*>(jobs[i].src);
            bool seen = false;
            for (UINT b = 0; b < barrierCount; ++b) seen |= barriers[b].Transition.pResource == src && barriers[b].Transition.Subresource == jobs[i].subresource;
            if (seen) continue;
            D3D12_RESOURCE_BARRIER& barrier = barriers[barrierCount++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = src;
            barrier.Transition.Subresource = jobs[i].subresource;
            barrier.Transition.StateBefore = jobs[i].uavOnly ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
        lists_[l]->ResourceBarrier(barrierCount, barriers);

        for (int i = 0; i < count; ++i) {
            ID3D12Resource* target = jobs[i].toOther ? others_[slot].Get() : targets_[slot].Get();
            if (!target) continue;
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = target;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = static_cast<ID3D12Resource*>(jobs[i].src);
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = jobs[i].subresource;
            const RECT& r = jobs[i].rect;
            const D3D12_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0, static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
            lists_[l]->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
        }

        for (UINT b = 0; b < barrierCount; ++b) std::swap(barriers[b].Transition.StateBefore, barriers[b].Transition.StateAfter);
        lists_[l]->ResourceBarrier(barrierCount, barriers);
        if (FAILED(lists_[l]->Close())) return false;

        ID3D12CommandList* lists[] = {lists_[l].Get()};
        queue_->ExecuteCommandLists(1, lists);
        if (SUCCEEDED(queue_->Signal(done_.Get(), doneValue_ + 1))) listDone_[l] = ++doneValue_;
        return SUCCEEDED(queue_->Signal(fence_.Get(), fenceValue));
    }
    bool FenceStuck() override { return fence_ && fence_->GetCompletedValue() == pox::kFenceStuck; }

private:
    void WaitIdle() {
        if (!done_ || !idleEvent_ || done_->GetCompletedValue() >= doneValue_) return;
        if (SUCCEEDED(done_->SetEventOnCompletion(doneValue_, idleEvent_))) WaitForSingleObject(idleEvent_, 1000);
    }
    struct HandleCloser {
        void operator()(void* h) const { if (h) CloseHandle(h); }
    };
    using Handle = std::unique_ptr<void, HandleCloser>;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    static constexpr UINT kLists = pox::kSlots * 2;  // per slot, one per eye copied on its own
    ComPtr<ID3D12CommandAllocator> allocators_[kLists];
    ComPtr<ID3D12GraphicsCommandList> lists_[kLists];
    ComPtr<ID3D12Resource> targets_[pox::kSlots];
    ComPtr<ID3D12Resource> others_[pox::kSlots];
    ComPtr<ID3D12Fence> fence_;
    Handle handles_[pox::kSlots];
    Handle otherHandles_[pox::kSlots];
    Handle fenceHandle_;
    // The layer's own record of which copies are done, apart from the shared fence: that one can get stuck, and reusing
    // a command list or freeing a texture that's still in use could take the game down.
    ComPtr<ID3D12Fence> done_;
    uint64_t listDone_[kLists] = {};
    uint64_t doneValue_ = 0;
    HANDLE idleEvent_ = nullptr;
};

struct SwapchainInfo {
    int64_t format = 0;
    bool isColor = false;
    bool uavOnly = false;
    std::vector<void*> images;
    std::deque<uint32_t> acquired;
    int lastReleased = -1;
};

struct Next {
    PFN_xrGetInstanceProcAddr getInstanceProcAddr = nullptr;
    PFN_xrDestroyInstance destroyInstance = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrDestroySession destroySession = nullptr;
    PFN_xrCreateSwapchain createSwapchain = nullptr;
    PFN_xrDestroySwapchain destroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages enumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage acquireSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage releaseSwapchainImage = nullptr;
    PFN_xrEndFrame endFrame = nullptr;
};

// One frame as the game submitted it: its views (pose, FOV, which swapchain and where) and the image each view's
// swapchain had last released, which is the image the runtime shows for it.
struct PendingView {
    XrCompositionLayerProjectionView view{};
    int released = -1;
};
struct PendingFrame {
    bool valid = false;
    uint32_t viewCount = 0;
    PendingView views[2];
    XrTime displayTime = 0;
};

struct State {
    Next next;
    bool enabled = false;
    bool broken = false;
    std::mutex mutex;
    std::unordered_map<XrSwapchain, SwapchainInfo> swapchains;
    XrSession session = XR_NULL_HANDLE;
    std::unique_ptr<Backend> backend;
    pox::SharedMapping mapping;
    bool mappingOpen = false;
    UINT targetWidth = 0, targetHeight = 0;
    bool targetsHaveOther = false;
    DXGI_FORMAT targetFormat = DXGI_FORMAT_UNKNOWN;
    int64_t viewFormat = 0;
    int generation = 0;
    uint64_t fenceValue = 0;
    uint64_t remadeMs = 0;  // when a stuck fence last made us start over
    PendingFrame pending;  // the frame before the current one, copied at the next xrEndFrame (the "late" way)

    // Copying as the game releases an image (the "release" way): where the last frame's views were in their swapchains,
    // so a released image can be copied before the frame that shows it ends; and what has been copied for the next frame.
    std::mutex captureMutex;  // the copies, the fence value and these, between the release and xrEndFrame threads
    struct LastView {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        XrRect2Di rect{};
        uint32_t arrayIndex = 0;
    };
    LastView lastViews[2];
    uint32_t lastViewCount = 0;
    struct Staged {
        bool valid = false;
        int generation = 0;
        int64_t seq = 0;
        UINT slot = 0;
        int mainEye = 0;
        bool both = false;
        uint64_t fence = 0;
        bool done[2] = {};
        XrSwapchain swapchain[2] = {};
        int image[2] = {-1, -1};
        XrRect2Di rect[2]{};
    } staged;
    enum class Mode { Release, Late, Now } mode = Mode::Release, fileMode = Mode::Release;
    uint64_t modeCheckedMs = 0;
    // How frames were copied since the last report, logged once a minute: if most are copied at xrEndFrame in the
    // "release" way, the game's frames don't match what that way expects.
    uint64_t atRelease = 0, atEnd = 0, reportMs = 0;
};
State g;

void MarkBroken(const char* why) {
    if (!g.broken) Log("capture disabled: %s", why);
    g.broken = true;
}

// Logs each reason for skipping a frame once per session, so a game that never shares a frame says why.
enum SkipReason { kNoBackend, kForeignSession, kNoProjection, kEmptyRect, kUnknownSwapchain, kNotColor, kNothingReleased, kSkipReasonCount };
bool g_skipLogged[kSkipReasonCount] = {};
template <typename... Args>
void LogSkip(SkipReason reason, const char* fmt, Args... args) {
    if (g_skipLogged[reason]) return;
    g_skipLogged[reason] = true;
    Log(fmt, args...);
}

void Publish(const PendingFrame& f, bool useStaged);

// How frames are copied. "release" (the default) copies each image as the game releases it, which is when the runtime
// takes it too: everything the game drew into it is already queued, and nothing of the next frame can be. Copying a
// frame later instead ("late", the earlier way) read whatever the image held by then; in one game that paired the
// picture with the wrong pose for most frames after the headset had been asleep, so the viewer followed the head.
// "now" copies at xrEndFrame. A file layer_mode.txt in the data folder holding one of these words picks another way
// while the game runs, to compare; it's read every two seconds.
void ReadMode() {
    const uint64_t now = GetTickCount64();
    if (now - g.modeCheckedMs >= 2000) {
        g.modeCheckedMs = now;
        g.fileMode = State::Mode::Release;
        const std::wstring dir = LocalDataDir();
        if (!dir.empty() && !pox::UnderTest()) {  // a test is never steered by the player's file
            std::ifstream file(dir + L"\\layer_mode.txt");
            std::string word;
            if (file >> word) {
                if (word == "late") g.fileMode = State::Mode::Late;
                else if (word == "now") g.fileMode = State::Mode::Now;
            }
        }
    }
    wchar_t atOnce[4] = {};
    const State::Mode mode = GetEnvironmentVariableW(L"POX_LAYER_PUBLISH_AT_ONCE", atOnce, 4) > 0 ? State::Mode::Now : g.fileMode;
    if (mode != g.mode) {
        Log("copying frames: %s", mode == State::Mode::Release ? "as each image is released" : mode == State::Mode::Late ? "a frame late" : "at xrEndFrame");
        g.mode = mode;
        g.pending.valid = false;
        g.staged.valid = false;
    }
}

// The game released an image of a swapchain. If the last frame showed a view from that swapchain, copy that view's
// part now into the slot the next frame will be published in. Runs with g.captureMutex held.
void StageReleased(XrSwapchain swapchain, void* image, int index, bool uavOnly) {
    if (!g.enabled || g.broken || !g.mappingOpen || !g.backend || g.mode != State::Mode::Release || g.lastViewCount == 0) return;
    if (g.targetWidth == 0 || g.generation == 0) return;  // the first frames are copied at xrEndFrame, which makes the targets
    pox::SharedHeader* header = g.mapping.header();
    const uint64_t tick = static_cast<uint64_t>(header->viewerTickMs);
    if (tick == 0 || GetTickCount64() - tick > pox::kViewerTimeoutMs) return;
    if (!pox::HeaderIsMine(header, GetCurrentProcessId(), g.generation)) return;
    const int mainEye = static_cast<int>(std::min<uint32_t>(static_cast<uint32_t>(header->requestedEye), g.lastViewCount - 1));
    const bool both = header->requestBothEyes != 0 && g.lastViewCount >= 2 && g.targetsHaveOther;

    CopyJob jobs[2];
    int count = 0, part = 0;
    const SourceDesc desc = g.backend->Describe(image);
    for (int k = 0; k < (both ? 2 : 1); ++k) {
        const State::LastView& v = g.lastViews[k == 0 ? mainEye : mainEye ^ 1];
        if (v.swapchain != swapchain) continue;
        if (v.rect.extent.width <= 0 || v.rect.extent.height <= 0 || static_cast<UINT>(v.rect.extent.width) > g.targetWidth ||
            static_cast<UINT>(v.rect.extent.height) > g.targetHeight)
            return;  // the frame's own copy at xrEndFrame resizes the targets
        CopyJob& j = jobs[count++];
        j.src = image;
        j.uavOnly = uavOnly;
        j.subresource = v.arrayIndex * desc.mipLevels;
        j.rect = {v.rect.offset.x, v.rect.offset.y, v.rect.offset.x + v.rect.extent.width, v.rect.offset.y + v.rect.extent.height};
        j.toOther = k == 1;
        if (count == 1) part = k;
    }
    if (count == 0) return;

    State::Staged& s = g.staged;
    if (!s.valid || s.generation != g.generation || s.seq <= header->latestSeq || s.mainEye != mainEye || s.both != both) {
        int64_t seq = header->latestSeq + 1;
        if (static_cast<LONG>(seq % pox::kSlots) + 1 == header->viewerReadingSlot) ++seq;  // never write what the viewer is reading
        s = {};
        s.valid = true;
        s.generation = g.generation;
        s.seq = seq;
        s.slot = static_cast<UINT>(seq % pox::kSlots);
        s.mainEye = mainEye;
        s.both = both;
    }
    const uint64_t fenceValue = g.fenceValue + 1;
    if (!g.backend->Copy(jobs, count, s.slot, fenceValue, part)) return;
    g.fenceValue = fenceValue;
    s.fence = fenceValue;
    for (int i = 0; i < count; ++i) {
        const int k = jobs[i].toOther ? 1 : 0;
        const State::LastView& v = g.lastViews[k == 0 ? mainEye : mainEye ^ 1];
        s.done[k] = true;
        s.swapchain[k] = swapchain;
        s.image[k] = index;
        s.rect[k] = v.rect;
    }
}

// Called at each xrEndFrame, before the frame goes to the runtime. Copies the frame before this one: a game can still
// be drawing the current frame's image on the GPU when it calls xrEndFrame (Into the Radius 2 did, now and then; the
// copy then held that image's previous contents, three frames old, under the new pose, and the viewer jumped). A frame
// later its drawing is done. One frame of delay doesn't matter to a stabilized spectator view. POX_LAYER_PUBLISH_AT_ONCE
// copies the current frame instead (the tests use it to check a frame right after submitting it).
void CaptureFrame(const XrFrameEndInfo* info) {
    if (!g.enabled || g.broken || !g.mappingOpen) return;
    std::lock_guard<std::mutex> capture(g.captureMutex);
    ReadMode();
    pox::SharedHeader* header = g.mapping.header();
    const uint64_t tick = static_cast<uint64_t>(header->viewerTickMs);
    if (tick == 0 || GetTickCount64() - tick > pox::kViewerTimeoutMs) {  // no viewer: no cost
        g.pending.valid = false;
        return;
    }
    if (!g.backend) return LogSkip(kNoBackend, "skipping frames: the session has no D3D11 or D3D12 copy setup");

    const XrCompositionLayerProjection* projection = nullptr;
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (info->layers[i] && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            break;
        }
    }
    if (!projection || projection->viewCount == 0) {
        char types[160] = {};
        for (uint32_t i = 0; i < info->layerCount && i < 8; ++i) {
            char one[24];
            snprintf(one, sizeof(one), "%s%d", i ? "," : "", info->layers[i] ? static_cast<int>(info->layers[i]->type) : 0);
            strncat_s(types, one, _TRUNCATE);
        }
        g.pending.valid = false;
        return LogSkip(kNoProjection, "skipping frames: no projection layer (%u layers, types %s)", info->layerCount, types);
    }
    PendingFrame now;
    now.valid = true;
    now.viewCount = std::min<uint32_t>(projection->viewCount, 2);
    now.displayTime = info->displayTime;
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        for (uint32_t i = 0; i < now.viewCount; ++i) {
            now.views[i].view = projection->views[i];
            auto it = g.swapchains.find(projection->views[i].subImage.swapchain);
            now.views[i].released = it != g.swapchains.end() ? it->second.lastReleased : -1;
        }
    }
    if (g.mode == State::Mode::Release) {
        // The images were copied as they were released, unless this frame's views moved or something changed; then
        // this frame is copied now, as before.
        g.pending.valid = false;
        Publish(now, true);
        g.staged.valid = false;
        g.lastViewCount = now.viewCount;
        for (uint32_t i = 0; i < now.viewCount; ++i) {
            const XrCompositionLayerProjectionView& v = now.views[i].view;
            g.lastViews[i] = {v.subImage.swapchain, v.subImage.imageRect, v.subImage.imageArrayIndex};
        }
        return;
    }
    g.lastViewCount = 0;
    if (g.mode == State::Mode::Now) {
        g.pending.valid = false;
        Publish(now, false);
        return;
    }
    if (g.pending.valid) Publish(g.pending, false);
    g.pending = now;
}

// Copies one frame's chosen eye (and the other, if asked) to the viewer and publishes it. With useStaged, the copies
// made as its images were released are used if they are this frame's.
void Publish(const PendingFrame& f, bool useStaged) {
    pox::SharedHeader* header = g.mapping.header();
    const uint32_t eye = std::min<uint32_t>(static_cast<uint32_t>(header->requestedEye), f.viewCount - 1);

    // Finds the image a view was rendered into.
    struct Source {
        const XrCompositionLayerProjectionView* view = nullptr;
        CopyJob job;
        int64_t viewFormat = 0;
        SourceDesc desc;
        UINT w = 0, h = 0;
    };
    auto find = [](const PendingView& pv, Source* out) {
        const XrCompositionLayerProjectionView& view = pv.view;
        const XrRect2Di& r = view.subImage.imageRect;
        if (r.extent.width <= 0 || r.extent.height <= 0) {
            LogSkip(kEmptyRect, "skipping frames: a view's image rectangle is empty");
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(g.mutex);
            auto it = g.swapchains.find(view.subImage.swapchain);
            if (it == g.swapchains.end()) {
                LogSkip(kUnknownSwapchain, "skipping frames: a view uses a swapchain the layer didn't see created (%zu known)", g.swapchains.size());
                return false;
            }
            if (!it->second.isColor) {
                LogSkip(kNotColor, "skipping frames: a view's swapchain wasn't created as a colour target");
                return false;
            }
            if (pv.released < 0 || pv.released >= static_cast<int>(it->second.images.size())) {
                LogSkip(kNothingReleased, "skipping frames: no released image to copy (last released %d, %zu images known)", pv.released,
                        it->second.images.size());
                return false;
            }
            out->job.src = it->second.images[pv.released];
            out->job.uavOnly = it->second.uavOnly;
            out->viewFormat = it->second.format;
        }
        out->view = &pv.view;
        out->desc = g.backend->Describe(out->job.src);
        out->job.subresource = view.subImage.imageArrayIndex * out->desc.mipLevels;
        out->job.rect = {r.offset.x, r.offset.y, r.offset.x + r.extent.width, r.offset.y + r.extent.height};
        out->w = static_cast<UINT>(r.extent.width);
        out->h = static_cast<UINT>(r.extent.height);
        return true;
    };
    Source main, other;
    if (!find(f.views[eye], &main)) return;
    const SourceDesc& src = main.desc;
    if (src.sampleCount > 1) return MarkBroken("multisampled swapchains are not supported");
    const DXGI_FORMAT family = ToTypeless(src.format);
    // The other eye comes along only if it can share the main eye's textures' format.
    const bool both = header->requestBothEyes != 0 && f.viewCount >= 2 && find(f.views[eye ^ 1], &other) &&
                      other.desc.sampleCount == 1 && ToTypeless(other.desc.format) == family && other.viewFormat == main.viewFormat;
    const int64_t viewFormat = main.viewFormat;
    const UINT w = both ? std::max(main.w, other.w) : main.w, h = both ? std::max(main.h, other.h) : main.h;
    const bool stuck = g.targetWidth != 0 && GetTickCount64() - g.remadeMs >= pox::kRemakeIntervalMs && g.backend->FenceStuck();
    if (stuck) {
        g.remadeMs = GetTickCount64();
        Log("a program reading the frames was killed, which leaves the shared fence stuck; making new textures");
    }
    if (stuck || w > g.targetWidth || h > g.targetHeight || family != g.targetFormat || viewFormat != g.viewFormat || (both && !g.targetsHaveOther)) {
        const UINT newW = std::max(w, g.targetWidth), newH = std::max(h, g.targetHeight);
        const int generation = static_cast<int>(header->generation) + 1;
        const DWORD pid = GetCurrentProcessId();
        const bool withOther = both || g.targetsHaveOther;
        if (!g.backend->CreateTargets(newW, newH, family, pid, generation, withOther)) return MarkBroken("could not create shared textures");
        g.targetWidth = newW;
        g.targetHeight = newH;
        g.targetsHaveOther = withOther;
        g.targetFormat = family;
        g.viewFormat = viewFormat;
        g.generation = generation;
        g.fenceValue = 0;
        Log("shared textures ready: %ux%u, format %d, generation %d, second eye %s", newW, newH, static_cast<int>(viewFormat), generation,
            withOther ? "yes" : "no");
    }
    if (!pox::HeaderIsMine(header, GetCurrentProcessId(), g.generation))
        pox::ClaimHeader(header, GetCurrentProcessId(), g.backend->AdapterLuid(), g.targetWidth, g.targetHeight, static_cast<uint32_t>(g.viewFormat), g.generation);

    // The copies made at release belong to this frame if each eye's image is the one its swapchain last released and
    // its part of it is where the last frame's was.
    const State::Staged& s = g.staged;
    bool staged = useStaged && s.valid && s.generation == g.generation && s.seq > header->latestSeq && s.mainEye == static_cast<int>(eye) &&
                  s.both == both && static_cast<LONG>(s.slot) + 1 != header->viewerReadingSlot;
    for (int k = 0; staged && k < (both ? 2 : 1); ++k) {
        const PendingView& pv = f.views[k == 0 ? eye : eye ^ 1];
        const XrRect2Di& r = pv.view.subImage.imageRect;
        staged = s.done[k] && s.swapchain[k] == pv.view.subImage.swapchain && s.image[k] == pv.released && s.rect[k].offset.x == r.offset.x &&
                 s.rect[k].offset.y == r.offset.y && s.rect[k].extent.width == r.extent.width && s.rect[k].extent.height == r.extent.height;
    }
    int64_t seq = 0;
    UINT slot = 0;
    uint64_t fenceValue = 0;
    if (useStaged) ++(staged ? g.atRelease : g.atEnd);
    const uint64_t nowMs = GetTickCount64();
    if (g.reportMs == 0) g.reportMs = nowMs;
    if (nowMs - g.reportMs >= 60000) {
        if (g.atRelease + g.atEnd > 0) Log("last minute: %llu frames copied as released, %llu at xrEndFrame", g.atRelease, g.atEnd);
        g.atRelease = g.atEnd = 0;
        g.reportMs = nowMs;
    }
    if (staged) {
        seq = s.seq;
        slot = s.slot;
        fenceValue = s.fence;
    } else {
        seq = header->latestSeq + 1;
        // Past a slot that a copy made at release went to: it may still be in flight, and its list busy.
        if (s.valid && s.generation == g.generation && s.seq >= seq) seq = s.seq + 1;
        if (static_cast<LONG>(seq % pox::kSlots) + 1 == header->viewerReadingSlot) ++seq;  // never write what the viewer is reading
        slot = static_cast<UINT>(seq % pox::kSlots);
        fenceValue = g.fenceValue + 1;
        other.job.toOther = true;
        const CopyJob jobs[2] = {main.job, other.job};
        if (!g.backend->Copy(jobs, both ? 2 : 1, slot, fenceValue)) return;
        g.fenceValue = fenceValue;
    }

    auto describe = [](const Source& s, pox::EyeView* v) {
        const XrCompositionLayerProjectionView& view = *s.view;
        v->orientation[0] = view.pose.orientation.x;
        v->orientation[1] = view.pose.orientation.y;
        v->orientation[2] = view.pose.orientation.z;
        v->orientation[3] = view.pose.orientation.w;
        v->position[0] = view.pose.position.x;
        v->position[1] = view.pose.position.y;
        v->position[2] = view.pose.position.z;
        v->tanLeft = tanf(view.fov.angleLeft);
        v->tanRight = tanf(view.fov.angleRight);
        v->tanUp = tanf(view.fov.angleUp);
        v->tanDown = tanf(view.fov.angleDown);
        v->uMax = static_cast<float>(s.w) / static_cast<float>(g.targetWidth);
        v->vMax = static_cast<float>(s.h) / static_cast<float>(g.targetHeight);
    };
    pox::FrameInfo& frame = header->frames[slot];
    pox::EyeView mainView{};
    describe(main, &mainView);
    static_assert(offsetof(pox::FrameInfo, vMax) + sizeof(float) == sizeof(pox::EyeView), "FrameInfo must start with an EyeView");
    std::memcpy(&frame, &mainView, sizeof(mainView));
    frame.hasOther = both ? 1 : 0;
    if (both) describe(other, &frame.other);
    frame.generation = g.generation;
    frame.displayTimeNs = f.displayTime;
    frame.fenceValue = fenceValue;
    InterlockedExchange64(&header->latestSeq, seq);
    SetEvent(g.mapping.event());
}

XRAPI_ATTR XrResult XRAPI_CALL HookCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    const XrResult result = g.next.createSession(instance, info, session);
    if (XR_FAILED(result)) return result;
    try {
        std::unique_ptr<Backend> backend;
        for (auto* s = static_cast<const XrBaseInStructure*>(info->next); s; s = s->next) {
            if (s->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
                auto b = std::make_unique<D3D11Backend>();
                if (b->Init(reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(s)->device)) backend = std::move(b);
                else Log("D3D11 device lacks shared fence support");
                break;
            }
            if (s->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
                auto* binding = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(s);
                auto b = std::make_unique<D3D12Backend>();
                if (b->Init(binding->device, binding->queue)) backend = std::move(b);
                else Log("could not set up D3D12 copy resources");
                break;
            }
        }
        if (!backend) Log("session has no supported graphics binding (only D3D11 and D3D12 are supported)");
        else Log("session created (%s)", dynamic_cast<D3D11Backend*>(backend.get()) ? "D3D11" : "D3D12");
        for (bool& logged : g_skipLogged) logged = false;
        if (!g.mappingOpen) {
            g.mappingOpen = g.mapping.Open();
            if (!g.mappingOpen) Log("could not open shared memory");
        }
        g.backend = std::move(backend);
        g.session = *session;
        g.pending.valid = false;
        {
            std::lock_guard<std::mutex> capture(g.captureMutex);
            g.staged.valid = false;
            g.lastViewCount = 0;
        }
        g.broken = false;
        g.remadeMs = 0;
        g.targetWidth = g.targetHeight = 0;
        g.targetsHaveOther = false;
        g.targetFormat = DXGI_FORMAT_UNKNOWN;
        g.viewFormat = 0;
    } catch (...) {
        MarkBroken("exception in session setup");
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL HookDestroySession(XrSession session) {
    if (session == g.session) {
        g.backend.reset();
        g.session = XR_NULL_HANDLE;
    }
    return g.next.destroySession(session);
}

XRAPI_ATTR XrResult XRAPI_CALL HookCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    const bool color = (info->usageFlags & (XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT)) != 0 &&
                       (info->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0;
    XrResult result = XR_ERROR_RUNTIME_FAILURE;
    if (color) {  // Ask for copy permission, and fall back to the game's request if the runtime refuses.
        XrSwapchainCreateInfo withCopy = *info;
        withCopy.usageFlags |= XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT;
        result = g.next.createSwapchain(session, &withCopy, swapchain);
    }
    if (XR_FAILED(result)) result = g.next.createSwapchain(session, info, swapchain);
    if (XR_FAILED(result)) return result;

    Log("swapchain created: format %lld, usage 0x%llx, %ux%u, %u layers, %u samples%s", static_cast<long long>(info->format),
        static_cast<unsigned long long>(info->usageFlags), info->width, info->height, info->arraySize, info->sampleCount, color ? "" : " (not colour)");
    SwapchainInfo sc;
    sc.format = info->format;
    sc.isColor = color;
    sc.uavOnly = (info->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) == 0;
    std::lock_guard<std::mutex> lock(g.mutex);
    g.swapchains[*swapchain] = std::move(sc);
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL HookDestroySwapchain(XrSwapchain swapchain) {
    {
        std::lock_guard<std::mutex> capture(g.captureMutex);
        g.lastViewCount = 0;  // a new swapchain may get the same handle
        g.staged.valid = false;
    }
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        g.swapchains.erase(swapchain);
    }
    return g.next.destroySwapchain(swapchain);
}

XRAPI_ATTR XrResult XRAPI_CALL HookEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images) {
    const XrResult result = g.next.enumerateSwapchainImages(swapchain, capacity, count, images);
    if (XR_FAILED(result) || capacity == 0 || !images) return result;
    std::lock_guard<std::mutex> lock(g.mutex);
    auto it = g.swapchains.find(swapchain);
    if (it == g.swapchains.end()) return result;
    it->second.images.clear();
    for (uint32_t i = 0; i < *count; ++i) {
        if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR)
            it->second.images.push_back(reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture);
        else if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR)
            it->second.images.push_back(reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL HookAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
    const XrResult result = g.next.acquireSwapchainImage(swapchain, info, index);
    if (XR_SUCCEEDED(result)) {
        std::lock_guard<std::mutex> lock(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end()) it->second.acquired.push_back(*index);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL HookReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* info) {
    const XrResult result = g.next.releaseSwapchainImage(swapchain, info);
    if (XR_SUCCEEDED(result)) {
        void* image = nullptr;
        int index = -1;
        bool uavOnly = false;
        {
            std::lock_guard<std::mutex> lock(g.mutex);
            auto it = g.swapchains.find(swapchain);
            if (it != g.swapchains.end() && !it->second.acquired.empty()) {
                index = static_cast<int>(it->second.acquired.front());
                it->second.lastReleased = index;
                it->second.acquired.pop_front();
                if (it->second.isColor && index < static_cast<int>(it->second.images.size())) image = it->second.images[index];
                uavOnly = it->second.uavOnly;
            }
        }
        if (image) {
            try {
                std::lock_guard<std::mutex> capture(g.captureMutex);
                StageReleased(swapchain, image, index, uavOnly);
            } catch (...) {
                MarkBroken("exception copying a released image");
            }
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL HookEndFrame(XrSession session, const XrFrameEndInfo* info) {
    if (session != g.session) LogSkip(kForeignSession, "skipping frames: they come from a session the layer didn't see created");
    if (session == g.session) {
        try {
            CaptureFrame(info);
        } catch (...) {
            MarkBroken("exception during capture");
        }
    }
    return g.next.endFrame(session, info);
}

XRAPI_ATTR XrResult XRAPI_CALL HookDestroyInstance(XrInstance instance) {
    g.backend.reset();
    g.session = XR_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        g.swapchains.clear();
    }
    return g.next.destroyInstance(instance);
}

XRAPI_ATTR XrResult XRAPI_CALL LayerGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!g.next.getInstanceProcAddr) return XR_ERROR_HANDLE_INVALID;
    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(LayerGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    if (g.enabled) {
#define POX_HOOK(apiName, hook)                                    \
    if (std::strcmp(name, apiName) == 0) {                         \
        *function = reinterpret_cast<PFN_xrVoidFunction>(hook);    \
        return XR_SUCCESS;                                         \
    }
        POX_HOOK("xrDestroyInstance", HookDestroyInstance)
        POX_HOOK("xrCreateSession", HookCreateSession)
        POX_HOOK("xrDestroySession", HookDestroySession)
        POX_HOOK("xrCreateSwapchain", HookCreateSwapchain)
        POX_HOOK("xrDestroySwapchain", HookDestroySwapchain)
        POX_HOOK("xrEnumerateSwapchainImages", HookEnumerateSwapchainImages)
        POX_HOOK("xrAcquireSwapchainImage", HookAcquireSwapchainImage)
        POX_HOOK("xrReleaseSwapchainImage", HookReleaseSwapchainImage)
        POX_HOOK("xrEndFrame", HookEndFrame)
#undef POX_HOOK
    }
    return g.next.getInstanceProcAddr(instance, name, function);
}

XRAPI_ATTR XrResult XRAPI_CALL LayerCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo, XrInstance* instance) {
    if (!layerInfo || layerInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO || !layerInfo->nextInfo ||
        layerInfo->nextInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO || std::strcmp(layerInfo->nextInfo->layerName, kLayerName) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;

    XrApiLayerCreateInfo chained = *layerInfo;
    chained.nextInfo = layerInfo->nextInfo->next;
    const XrResult result = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &chained, instance);
    if (XR_FAILED(result)) return result;

    g.next = {};
    g.next.getInstanceProcAddr = layerInfo->nextInfo->nextGetInstanceProcAddr;
    g.enabled = GameIsEnabled();
    if (!g.enabled) return result;

    auto resolve = [&](const char* name, auto& fn) {
        PFN_xrVoidFunction f = nullptr;
        if (XR_FAILED(g.next.getInstanceProcAddr(*instance, name, &f)) || !f) return false;
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(f);
        return true;
    };
    const bool ok = resolve("xrDestroyInstance", g.next.destroyInstance) && resolve("xrCreateSession", g.next.createSession) &&
                    resolve("xrDestroySession", g.next.destroySession) && resolve("xrCreateSwapchain", g.next.createSwapchain) &&
                    resolve("xrDestroySwapchain", g.next.destroySwapchain) &&
                    resolve("xrEnumerateSwapchainImages", g.next.enumerateSwapchainImages) &&
                    resolve("xrAcquireSwapchainImage", g.next.acquireSwapchainImage) &&
                    resolve("xrReleaseSwapchainImage", g.next.releaseSwapchainImage) && resolve("xrEndFrame", g.next.endFrame);
    if (!ok) {
        Log("could not resolve runtime functions; forwarding everything");
        g.enabled = false;
        return result;
    }
    XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
    PFN_xrGetInstanceProperties getProps = nullptr;
    if (resolve("xrGetInstanceProperties", getProps) && XR_SUCCEEDED(getProps(*instance, &props)))
        Log("active for '%s' on runtime '%s'", info->applicationInfo.applicationName, props.runtimeName);
    return result;
}

}  // namespace

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loaderInfo, const char* layerName, XrNegotiateApiLayerRequest* request) {
    if (!loaderInfo || !request || !layerName || std::strcmp(layerName, kLayerName) != 0 ||
        loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;
    Log("loader negotiated with the layer");
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = XR_API_VERSION_1_0;
    request->getInstanceProcAddr = LayerGetInstanceProcAddr;
    request->createApiLayerInstance = LayerCreateApiLayerInstance;
    return XR_SUCCESS;
}
