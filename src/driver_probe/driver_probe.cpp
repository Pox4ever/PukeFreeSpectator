// RETIRED (2026-11-06): replaced by src/capture_driver, and no longer built. Kept as the record of phase 0 in
// docs/capture-driver-plan.md until the project is under version control.
//
// Read-only probe: a SteamVR driver add-on with no devices, used once to learn what reaches Virtual Desktop.
//
// With Virtual Desktop, SteamVR's own "oculus" driver hands each frame to LibOVR's ovr_EndFrame (or ovr_SubmitFrame),
// which VD provides (VirtualDesktop.LibOVRRT64_1.dll). This probe finds the oculus driver's pointers to those functions
// and points them at a pass-through that logs the layers of the first frames: count, type, flags and raw bytes, which
// are decoded afterwards. It changes no frame, and puts the pointers back when SteamVR shuts down.
//
// Install:   vrpathreg adddriver <folder with driver.vrdrivermanifest>     (then restart SteamVR)
// Remove:    vrpathreg removedriver <same folder>
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../common/shared.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace {

std::mutex g_logMutex;
std::wstring g_logPath;

void Log(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"a") != 0 || !f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputc('\n', f);
    fclose(f);
}

void LogHex(const char* label, const void* data, size_t size) {
    const auto* b = static_cast<const uint8_t*>(data);
    std::string line;
    char part[8];
    for (size_t i = 0; i < size; ++i) {
        snprintf(part, sizeof(part), "%02x", b[i]);
        line += part;
        if (i % 4 == 3) line += ' ';
    }
    Log("%s %s", label, line.c_str());
}

// LibOVR: ovrResult ovr_EndFrame(ovrSession, long long frameIndex, const ovrViewScaleDesc*, const ovrLayerHeader* const*, unsigned)
using EndFrameFn = int(__cdecl*)(void* session, long long frameIndex, const void* viewScale, const void* const* layers, unsigned count);

struct Hook {
    const char* name;
    EndFrameFn original = nullptr;
    std::vector<void**> slots;  // where the oculus driver keeps its pointer
};
// VD's LibOVR exports ovr_SubmitFrame2, not ovr_SubmitFrame; driver_oculus keeps pointers to both of these.
Hook g_hooks[2] = {{"ovr_EndFrame"}, {"ovr_SubmitFrame2"}};
volatile LONG g_calls = 0;

// Readable memory only; a bad pointer must never crash SteamVR.
bool Readable(const void* p, size_t size) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!p || !VirtualQuery(p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    return static_cast<const uint8_t*>(p) + size <= static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
}

std::string g_lastShape;
int g_shapeChanges = 0;

void LogFrame(const char* which, long long frameIndex, const void* const* layers, unsigned count) {
    const LONG n = InterlockedIncrement(&g_calls);
    // The layer count and types, to notice a game starting or an overlay opening.
    std::string shape = std::to_string(count) + ":";
    if (layers && Readable(layers, sizeof(void*) * count))
        for (unsigned i = 0; i < count && i < 16; ++i)
            shape += layers[i] && Readable(layers[i], 4) ? std::to_string(*static_cast<const int*>(layers[i])) + "," : std::string("-,");
    const bool changed = shape != g_lastShape;
    if (changed) {
        g_lastShape = shape;
        ++g_shapeChanges;
    }
    // In full: the first 12 frames and the first frame of each new shape (up to 40). Otherwise a summary every 900
    // frames (about every 10 s).
    const bool full = n <= 12 || (changed && g_shapeChanges <= 40);
    if (!full && n % 900 != 0) return;
    if (changed && n > 12) Log("layer shape changed to %s", shape.c_str());
    Log("%s call %ld: frame %lld, %u layer(s)", which, n, frameIndex, count);
    if (!layers || !Readable(layers, sizeof(void*) * count)) return;
    for (unsigned i = 0; i < count && i < 16; ++i) {
        const void* layer = layers[i];
        if (!layer) {
            Log("  layer %u: null (disabled)", i);
            continue;
        }
        if (!Readable(layer, 8)) {
            Log("  layer %u: unreadable", i);
            continue;
        }
        const int type = *static_cast<const int*>(layer);
        const unsigned flags = *reinterpret_cast<const unsigned*>(static_cast<const uint8_t*>(layer) + 4);
        Log("  layer %u at %p: type %d, flags 0x%x", i, layer, type, flags);
        if (full) {
            const size_t dump = Readable(layer, 448) ? 448 : 64;
            char label[32];
            snprintf(label, sizeof(label), "   bytes(%zu)", dump);
            LogHex(label, layer, dump);
        }
    }
}

// Phase 0 of docs/capture-driver-plan.md: also publish layer 0 (the game's own image, while a game runs) to the
// viewer through the usual shared memory, so the existing viewer and capture_probe can check it.
//
// ovrLayerEyeFov in the current LibOVR: Type, Flags, 128 reserved bytes, then these.
constexpr size_t kColorTexture = 136, kViewport = 152, kFov = 184, kRenderPose = 216;
using SwapChainIntFn = int(__cdecl*)(void* session, void* chain, int* out);
using GetBufferDxFn = int(__cdecl*)(void* session, void* chain, int index, IID iid, void** out);

DXGI_FORMAT Typeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        default: return f;
    }
}
// How the viewer should read it. Typeless 8-bit game images are sRGB.
DXGI_FORMAT ViewFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return f;
    }
}

class LayerPublisher {
public:
    void Init(HMODULE ovr, const std::wstring& folder) {
        getLength_ = reinterpret_cast<SwapChainIntFn>(GetProcAddress(ovr, "ovr_GetTextureSwapChainLength"));
        getIndex_ = reinterpret_cast<SwapChainIntFn>(GetProcAddress(ovr, "ovr_GetTextureSwapChainCurrentIndex"));
        getBuffer_ = reinterpret_cast<GetBufferDxFn>(GetProcAddress(ovr, "ovr_GetTextureSwapChainBufferDX"));
        // Which image of the swap chain to read: by default the one before the current index (the one just committed);
        // a file beside the add-on switches to the current index, to compare.
        useCurrent_ = GetFileAttributesW((folder + L"\\use_current_index.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
        Log("publisher: LibOVR functions %s, reading the %s swap-chain image", getLength_ && getIndex_ && getBuffer_ ? "found" : "MISSING",
            useCurrent_ ? "current" : "previous");
    }

    void Publish(void* session, const void* const* layers, unsigned count) {
        if (!getLength_ || !getIndex_ || !getBuffer_ || count < 2 || !layers || !layers[0]) return;
        const auto* layer = static_cast<const uint8_t*>(layers[0]);
        const int type = *reinterpret_cast<const int*>(layer);
        if (type != 1 && type != 2) return;  // EyeFov, EyeFovDepth: same fields up to the pose
        if (!mappingOpen_ && !mappingFailed_) {
            mappingOpen_ = mapping_.Open();
            mappingFailed_ = !mappingOpen_;
            Log("shared memory %s", mappingOpen_ ? "open" : "could not be opened");
        }
        if (!mappingOpen_) return;
        pox::SharedHeader* h = mapping_.header();
        const uint64_t tick = static_cast<uint64_t>(h->viewerTickMs);
        if (tick == 0 || GetTickCount64() - tick > pox::kViewerTimeoutMs) return;  // no viewer: no cost

        const int main = h->requestedEye ? 1 : 0;
        const bool both = h->requestBothEyes != 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex[2];
        int indexUsed = -1, current = -1, length = -1;
        for (int k = 0; k < (both ? 2 : 1); ++k) {
            const int eye = k == 0 ? main : main ^ 1;
            void* chain = *reinterpret_cast<void* const*>(layer + kColorTexture + 8 * eye);
            if (!chain) chain = *reinterpret_cast<void* const*>(layer + kColorTexture);
            int len = 0, cur = 0;
            if (getLength_(session, chain, &len) < 0 || getIndex_(session, chain, &cur) < 0 || len <= 0) return;
            const int idx = useCurrent_ ? cur : (cur - 1 + len) % len;
            if (getBuffer_(session, chain, idx, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex[k].GetAddressOf())) < 0 || !tex[k]) return;
            if (k == 0) {
                indexUsed = idx;
                current = cur;
                length = len;
            }
        }
        D3D11_TEXTURE2D_DESC d{};
        tex[0]->GetDesc(&d);
        if (d.SampleDesc.Count != 1) return;
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        tex[0]->GetDevice(&device);
        if (!Ensure(device.Get(), d, both, h)) return;
        if (published_ < 30) Log("frame %d: swap chain index %d of %d (current %d), texture %ux%u format %d", published_, indexUsed, length, current, d.Width, d.Height, d.Format);

        int64_t seq = h->latestSeq + 1;
        if (static_cast<LONG>(seq % pox::kSlots) + 1 == h->viewerReadingSlot) ++seq;
        const UINT slot = static_cast<UINT>(seq % pox::kSlots);
        pox::FrameInfo& f = h->frames[slot];
        for (int k = 0; k < (both ? 2 : 1); ++k) {
            const int eye = k == 0 ? main : main ^ 1;
            const int* vp = reinterpret_cast<const int*>(layer + kViewport + 16 * eye);  // x, y, w, h
            const float* fov = reinterpret_cast<const float*>(layer + kFov + 16 * eye);  // up, down, left, right
            const float* pose = reinterpret_cast<const float*>(layer + kRenderPose + 28 * eye);  // quat xyzw, position
            D3D11_TEXTURE2D_DESC td{};
            tex[k]->GetDesc(&td);
            const UINT x0 = std::min<UINT>(static_cast<UINT>(std::max(vp[0], 0)), td.Width), y0 = std::min<UINT>(static_cast<UINT>(std::max(vp[1], 0)), td.Height);
            const UINT w = std::min<UINT>(static_cast<UINT>(std::max(vp[2], 0)), std::min(td.Width - x0, width_));
            const UINT ht = std::min<UINT>(static_cast<UINT>(std::max(vp[3], 0)), std::min(td.Height - y0, height_));
            if (w == 0 || ht == 0) return;
            const D3D11_BOX box{x0, y0, 0, x0 + w, y0 + ht, 1};
            context_->CopySubresourceRegion(k == 0 ? targets_[slot].Get() : others_[slot].Get(), 0, 0, 0, 0, tex[k].Get(), 0, &box);
            pox::EyeView v{};
            for (int i = 0; i < 4; ++i) v.orientation[i] = pose[i];
            for (int i = 0; i < 3; ++i) v.position[i] = pose[4 + i];
            v.tanLeft = -fov[2];
            v.tanRight = fov[3];
            v.tanUp = fov[0];
            v.tanDown = -fov[1];
            v.uMax = static_cast<float>(w) / static_cast<float>(width_);
            v.vMax = static_cast<float>(ht) / static_cast<float>(height_);
            if (k == 0) std::memcpy(&f, &v, sizeof(v));
            else f.other = v;
        }
        const uint64_t value = ++fenceValue_;
        context4_->Signal(fence_.Get(), value);
        context_->Flush();
        f.hasOther = both ? 1 : 0;
        f.generation = generation_;
        LARGE_INTEGER c, q;
        QueryPerformanceCounter(&c);
        QueryPerformanceFrequency(&q);
        f.displayTimeNs = static_cast<int64_t>(static_cast<double>(c.QuadPart) * 1e9 / static_cast<double>(q.QuadPart));
        f.fenceValue = value;
        InterlockedExchange64(&h->latestSeq, seq);
        SetEvent(mapping_.event());
        ++published_;
    }

private:
    bool Ensure(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& src, bool both, pox::SharedHeader* h) {
        const DXGI_FORMAT family = Typeless(src.Format);
        if (device == device_.Get() && src.Width == width_ && src.Height == height_ && family == family_ && (!both || hasOthers_)) return true;
        device_ = device;
        device_->GetImmediateContext(&context_);
        if (FAILED(device_.As(&device5_)) || FAILED(context_.As(&context4_))) {
            Log("the swap chain's device has no shared fences");
            device_.Reset();
            return false;
        }
        const int generation = static_cast<int>(h->generation) + 1;
        const DWORD pid = GetCurrentProcessId();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = src.Width;
        d.Height = src.Height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = family;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        auto make = [&](Microsoft::WRL::ComPtr<ID3D11Texture2D>& t, HANDLE& handle, const std::wstring& name) {
            t.Reset();
            if (handle) CloseHandle(handle);
            handle = nullptr;
            Microsoft::WRL::ComPtr<IDXGIResource1> res;
            return SUCCEEDED(device_->CreateTexture2D(&d, nullptr, &t)) && SUCCEEDED(t.As(&res)) &&
                   SUCCEEDED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name.c_str(), &handle));
        };
        for (UINT i = 0; i < pox::kSlots; ++i) {
            if (!make(targets_[i], handles_[i], pox::SharedObjectName(pid, generation, pox::SlotName(i).c_str()))) {
                Log("could not create shared texture %u", i);
                device_.Reset();
                return false;
            }
            others_[i].Reset();
            if (otherHandles_[i]) CloseHandle(otherHandles_[i]);
            otherHandles_[i] = nullptr;
            if (both && !make(others_[i], otherHandles_[i], pox::SharedObjectName(pid, generation, pox::OtherSlotName(i).c_str()))) {
                Log("could not create shared texture for the other eye %u", i);
                device_.Reset();
                return false;
            }
        }
        fence_.Reset();
        if (fenceHandle_) CloseHandle(fenceHandle_);
        fenceHandle_ = nullptr;
        if (FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_))) ||
            FAILED(fence_->CreateSharedHandle(nullptr, GENERIC_ALL, pox::SharedObjectName(pid, generation, L"f").c_str(), &fenceHandle_))) {
            Log("could not create the shared fence");
            device_.Reset();
            return false;
        }
        fenceValue_ = 0;
        width_ = src.Width;
        height_ = src.Height;
        family_ = family;
        hasOthers_ = both;
        generation_ = generation;
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad))) h->adapterLuid = ad.AdapterLuid;
        h->producerPid = pid;
        h->textureWidth = width_;
        h->textureHeight = height_;
        h->viewDxgiFormat = static_cast<uint32_t>(ViewFormat(src.Format));
        InterlockedExchange(&h->generation, generation);
        Log("sharing layer 0: %ux%u, format %d (read as %d), generation %d, second eye %s", width_, height_, src.Format, ViewFormat(src.Format), generation,
            both ? "yes" : "no");
        return true;
    }

    SwapChainIntFn getLength_ = nullptr, getIndex_ = nullptr;
    GetBufferDxFn getBuffer_ = nullptr;
    bool useCurrent_ = false;
    pox::SharedMapping mapping_;
    bool mappingOpen_ = false, mappingFailed_ = false;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> targets_[pox::kSlots], others_[pox::kSlots];
    HANDLE handles_[pox::kSlots] = {}, otherHandles_[pox::kSlots] = {}, fenceHandle_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence_;
    uint64_t fenceValue_ = 0;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT family_ = DXGI_FORMAT_UNKNOWN;
    bool hasOthers_ = false;
    int generation_ = 0, published_ = 0;
};
LayerPublisher g_publisher;
std::wstring g_folder;

void PublishSafely(void* session, const void* const* layers, unsigned count) {
    __try {
        g_publisher.Publish(session, layers, count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

int __cdecl HookEndFrame(void* session, long long frameIndex, const void* viewScale, const void* const* layers, unsigned count) {
    __try {
        LogFrame("ovr_EndFrame", frameIndex, layers, count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    PublishSafely(session, layers, count);
    return g_hooks[0].original(session, frameIndex, viewScale, layers, count);
}
int __cdecl HookSubmitFrame(void* session, long long frameIndex, const void* viewScale, const void* const* layers, unsigned count) {
    __try {
        LogFrame("ovr_SubmitFrame2", frameIndex, layers, count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    PublishSafely(session, layers, count);
    return g_hooks[1].original(session, frameIndex, viewScale, layers, count);
}
void* const g_hookFns[2] = {reinterpret_cast<void*>(&HookEndFrame), reinterpret_cast<void*>(&HookSubmitFrame)};

// Finds every pointer-sized value equal to `target` in a module's writable sections.
std::vector<void**> FindPointers(HMODULE module, void* target) {
    std::vector<void**> found;
    auto* base = reinterpret_cast<uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++section) {
        // Function pointer tables live in writable data; the import table can be read-only after loading, so take
        // initialized-data sections too.
        if (!(section->Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_INITIALIZED_DATA))) continue;
        if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        // Page by page: a section can span several memory regions with different protection, and one unreadable
        // page mustn't hide the rest.
        uint8_t* start = base + section->VirtualAddress;
        uint8_t* end = start + section->Misc.VirtualSize;
        for (uint8_t* page = start; page < end; page += 4096) {
            const size_t bytes = std::min<size_t>(4096, static_cast<size_t>(end - page)) & ~(sizeof(void*) - 1);
            if (!Readable(page, bytes)) continue;
            auto* p = reinterpret_cast<void**>(page);
            for (size_t i = 0; i < bytes / sizeof(void*); ++i)
                if (p[i] == target) found.push_back(p + i);
        }
    }
    return found;
}

bool g_installed = false, g_gaveUp = false;
int g_attempts = 0;
uint64_t g_startMs = 0, g_lastTryMs = 0;

void TryInstall() {
    // Every half second for up to three minutes: the oculus driver may only look up ovr_EndFrame at its first frame.
    const uint64_t now = GetTickCount64();
    if (g_installed || g_gaveUp || now - g_lastTryMs < 500) return;
    if (!g_startMs) g_startMs = now;
    g_lastTryMs = now;
    ++g_attempts;
    const bool last = now - g_startMs > 180000;
    if (last) g_gaveUp = true;
    HMODULE oculus = GetModuleHandleW(L"driver_oculus.dll");
    HMODULE ovr = GetModuleHandleW(L"VirtualDesktop.LibOVRRT64_1.dll");
    if (!ovr) ovr = GetModuleHandleW(L"LibOVRRT64_1.dll");
    if (!oculus || !ovr) {
        if (g_attempts == 1 || last) Log("waiting: driver_oculus %p, LibOVR %p%s", oculus, ovr, last ? "; giving up" : "");
        return;
    }
    wchar_t ovrPath[MAX_PATH] = {};
    GetModuleFileNameW(ovr, ovrPath, MAX_PATH);
    int total = 0;
    for (int h = 0; h < 2; ++h) {
        void* target = reinterpret_cast<void*>(GetProcAddress(ovr, g_hooks[h].name));
        if (!target) continue;
        g_hooks[h].slots = FindPointers(oculus, target);
        if (g_attempts == 1 || last || !g_hooks[h].slots.empty())
            Log("%s at %p: %zu pointer(s) in driver_oculus", g_hooks[h].name, target, g_hooks[h].slots.size());
        if (g_hooks[h].slots.empty()) continue;
        g_hooks[h].original = reinterpret_cast<EndFrameFn>(target);
        for (void** slot : g_hooks[h].slots) {
            DWORD old = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) continue;
            InterlockedExchangePointer(slot, g_hookFns[h]);
            VirtualProtect(slot, sizeof(void*), old, &old);
            ++total;
        }
    }
    // Pointers may only appear once the oculus driver has started its LibOVR session, so keep looking until then.
    if (total > 0) {
        g_installed = true;
        Log("installed on %d pointer(s); LibOVR is %ls", total, ovrPath);
        g_publisher.Init(ovr, g_folder);
    } else if (last) {
        Log("gave up: no pointers to ovr_EndFrame or ovr_SubmitFrame2 found in driver_oculus");
    }
}

void Uninstall() {
    for (Hook& h : g_hooks) {
        for (void** slot : h.slots) {
            DWORD old = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) continue;
            InterlockedCompareExchangePointer(slot, reinterpret_cast<void*>(h.original), g_hookFns[&h - g_hooks]);
            VirtualProtect(slot, sizeof(void*), old, &old);
        }
        h.slots.clear();
    }
    g_installed = false;
}

// vr::IServerTrackedDeviceProvider_004, declared by hand: the probe needs no other part of the driver API.
class Provider {
public:
    virtual int Init(void* /*IVRDriverContext*/) {
        Log("probe loaded into pid %lu", GetCurrentProcessId());
        return 0;  // VRInitError_None
    }
    virtual void Cleanup() {
        Uninstall();
        Log("probe unloaded after %ld frame(s)", g_calls);
    }
    virtual const char* const* GetInterfaceVersions() {
        static const char* const kVersions[] = {"IServerTrackedDeviceProvider_004", nullptr};
        return kVersions;
    }
    virtual void RunFrame() { TryInstall(); }
    virtual bool ShouldBlockStandbyMode() { return false; }
    virtual void EnterStandby() {}
    virtual void LeaveStandby() {}
};
Provider g_provider;

}  // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* interfaceName, int* returnCode) {
    if (interfaceName && std::strcmp(interfaceName, "IServerTrackedDeviceProvider_004") == 0) return &g_provider;
    if (returnCode) *returnCode = 105;  // VRInitError_Init_InterfaceNotFound
    return nullptr;
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(module, path, MAX_PATH);
        std::wstring dir = path;
        // The log goes in the add-on's root folder: <root>\bin\win64\driver_poxprobe.dll
        for (int up = 0; up < 3; ++up) dir = dir.substr(0, dir.find_last_of(L"\\/"));
        g_folder = dir;
        g_logPath = dir + L"\\pox_driver_probe.log";
    }
    return TRUE;
}
