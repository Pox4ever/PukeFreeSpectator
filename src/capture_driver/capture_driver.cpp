// pox capture driver: a SteamVR driver add-on with no devices that hands the game's own image to the viewer.
//
// With Virtual Desktop, SteamVR's own "oculus" driver passes each frame to LibOVR's ovr_EndFrame, which Virtual Desktop
// provides (VirtualDesktop.LibOVRRT64_1.dll). While a game runs, layer 0 of that frame is the game's own image with the
// pose it was rendered with, and SteamVR's overlays come in a layer of their own. This add-on points the oculus
// driver's pointers to ovr_EndFrame and ovr_SubmitFrame2 at a pass-through that copies layer 0 into the viewer's shared
// textures (only while the viewer runs), then hands the frame on unchanged. Background and measurements:
// docs/capture-driver-plan.md.
//
// Safety: every frame goes on exactly as it came, whatever happens here. Copying runs under an exception handler and
// stops for good after repeated failures. The pointers are checked every 2 s (if the oculus driver rewrites them, they
// are looked up again) and put back at shutdown. On setups without the oculus driver and LibOVR it does nothing.
//
// Files, in %LOCALAPPDATA%\PukeFreeSpectator: capture_driver.log, and capture_driver_off (if present when SteamVR starts,
// the driver stays idle). Install and remove: tools\capture_driver.ps1.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>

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

#include "../common/data_dir.h"
#include "../common/process_name.h"
#include "../common/shared.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

namespace {

std::mutex g_logMutex;
std::wstring g_dir, g_logPath;

void Log(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logPath.empty()) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"a") != 0 || !f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d.%03d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputc('\n', f);
    fclose(f);
}

// Where the log and the off switch live. Tests point it elsewhere with POX_CAPTURE_DRIVER_DIR.
void SetUpFolder() {
    wchar_t over[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"POX_CAPTURE_DRIVER_DIR", over, MAX_PATH) > 0) {
        g_dir = over;
    } else {
        g_dir = pox::DataDir();
        if (g_dir.empty()) return;
    }
    CreateDirectoryW(g_dir.c_str(), nullptr);
    g_logPath = g_dir + L"\\capture_driver.log";
    // Keep the log small: start over past 1 MB, keeping the previous one.
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > 1024 * 1024))
        MoveFileExW(g_logPath.c_str(), (g_dir + L"\\capture_driver.old.log").c_str(), MOVEFILE_REPLACE_EXISTING);
}

// Readable memory only; a bad pointer must never crash SteamVR.
bool Readable(const void* p, size_t size) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!p || !VirtualQuery(p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    return static_cast<const uint8_t*>(p) + size <= static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
}

// ---- Copying layer 0 to the viewer ----

// ovrLayerEyeFov in the current LibOVR: Type, Flags, 128 reserved bytes, then these.
constexpr size_t kColorTexture = 136, kViewport = 152, kFov = 184, kRenderPose = 216, kLayerSize = 280;
constexpr int kLayerEyeFov = 1, kLayerEyeFovDepth = 2;  // the same fields up to the pose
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

struct Stats {
    long frames = 0, published = 0, noGame = 0, standBack = 0, noViewer = 0;
};

class Publisher {
public:
    void Init(HMODULE ovr) {
        getLength_ = reinterpret_cast<SwapChainIntFn>(GetProcAddress(ovr, "ovr_GetTextureSwapChainLength"));
        getIndex_ = reinterpret_cast<SwapChainIntFn>(GetProcAddress(ovr, "ovr_GetTextureSwapChainCurrentIndex"));
        getBuffer_ = reinterpret_cast<GetBufferDxFn>(GetProcAddress(ovr, "ovr_GetTextureSwapChainBufferDX"));
        if (!getLength_ || !getIndex_ || !getBuffer_) Log("LibOVR lacks the swap chain functions; frames pass through without copying");
    }
    Stats stats;

    void Publish(void* session, const void* const* layers, unsigned count) {
        ++stats.frames;
        if (!getLength_ || !getIndex_ || !getBuffer_) return;
        if (!mappingOpen_ && !mappingFailed_) {
            mappingOpen_ = mapping_.Open();
            mappingFailed_ = !mappingOpen_;
            if (mappingFailed_) Log("the viewer's shared memory could not be opened; frames pass through without copying");
        }
        if (!mappingOpen_) return;
        pox::SharedHeader* h = mapping_.header();
        const uint64_t now = GetTickCount64();
        const uint64_t tick = static_cast<uint64_t>(h->viewerTickMs);
        if (tick == 0 || now - tick > pox::kViewerTimeoutMs) {  // no viewer: no cost
            ++stats.noViewer;
            return;
        }
        // With one layer, SteamVR has composited everything (a menu, the dashboard, loading), overlays included. It also
        // does so when no overlay is visible at all, which the viewer prevents (KeepLayersApart in steamvr_source.h).
        if (count < 2 || !layers || !Readable(layers, sizeof(void*) * count) || !layers[0] || !Readable(layers[0], kLayerSize)) {
            ++stats.noGame;
            return;
        }
        const auto* layer = static_cast<const uint8_t*>(layers[0]);
        const int type = *reinterpret_cast<const int*>(layer);
        if (type != kLayerEyeFov && type != kLayerEyeFovDepth) {
            ++stats.noGame;
            return;
        }
        // An OpenXR game's own layer has an equally exact image and runs in the game, so it goes first. The compositor
        // DLL steps aside for us by itself, so don't step aside for it.
        const LONG64 latest = h->latestSeq;
        const DWORD me = GetCurrentProcessId();
        if (latest != lastPublished_ && latest != 0) {
            // Someone else published. Normally the header names them; an older OpenXR layer doesn't rename the header
            // after creating its textures, so a frame that isn't ours under a header that still names us is also
            // someone else's, and only a game's layer would do that.
            const bool headerIsOurs = h->producerPid == me;
            const bool frameIsOurs = headerIsOurs && h->frames[latest % pox::kSlots].generation == generation_ && generation_ != 0;
            if (!frameIsOurs) {
                pox::Producer kind = pox::Producer::Game;
                if (!headerIsOurs) {
                    if (h->producerPid != kindPid_) {
                        kindPid_ = h->producerPid;
                        kind_ = pox::ProducerKind(kindPid_);
                    }
                    kind = kind_;
                }
                if (kind == pox::Producer::Game) otherMs_ = now;
            }
        }
        lastPublished_ = latest;
        if (otherMs_ != 0 && now - otherMs_ < 500) {
            ++stats.standBack;
            return;
        }

        const int main = h->requestedEye ? 1 : 0;
        const bool both = h->requestBothEyes != 0;
        ComPtr<ID3D11Texture2D> tex[2];
        for (int k = 0; k < (both ? 2 : 1); ++k) {
            const int eye = k == 0 ? main : main ^ 1;
            void* chain = *reinterpret_cast<void* const*>(layer + kColorTexture + 8 * eye);
            if (!chain) chain = *reinterpret_cast<void* const*>(layer + kColorTexture);  // one chain for both eyes
            int len = 0, cur = 0;
            if (!chain || getLength_(session, chain, &len) < 0 || getIndex_(session, chain, &cur) < 0 || len <= 0) return;
            // By the time the frame is submitted, the image just committed is the one before the current index
            // (measured: picture and pose agree at this image, a frame apart at the current one).
            const int idx = (cur - 1 + len) % len;
            if (getBuffer_(session, chain, idx, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex[k].GetAddressOf())) < 0 || !tex[k]) return;
        }
        D3D11_TEXTURE2D_DESC d{};
        tex[0]->GetDesc(&d);
        if (d.SampleDesc.Count != 1) return;
        ComPtr<ID3D11Device> device;
        tex[0]->GetDevice(&device);
        if (!Ensure(device.Get(), d, both, h)) return;
        if (!pox::HeaderIsMine(h, me, generation_)) pox::ClaimHeader(h, me, adapterLuid_, width_, height_, static_cast<uint32_t>(viewFormat_), generation_);

        int64_t seq = latest + 1;
        if (static_cast<LONG>(seq % pox::kSlots) + 1 == h->viewerReadingSlot) ++seq;  // never write what the viewer is reading
        const UINT slot = static_cast<UINT>(seq % pox::kSlots);
        pox::FrameInfo& f = h->frames[slot];
        pox::EyeView views[2]{};
        for (int k = 0; k < (both ? 2 : 1); ++k) {
            const int eye = k == 0 ? main : main ^ 1;
            const int* vp = reinterpret_cast<const int*>(layer + kViewport + 16 * eye);              // x, y, w, h
            const float* fov = reinterpret_cast<const float*>(layer + kFov + 16 * eye);           // up, down, left, right
            const float* pose = reinterpret_cast<const float*>(layer + kRenderPose + 28 * eye);   // quat xyzw, position
            D3D11_TEXTURE2D_DESC td{};
            tex[k]->GetDesc(&td);
            if (td.SampleDesc.Count != 1 || Typeless(td.Format) != family_) return;
            const UINT x0 = std::min<UINT>(static_cast<UINT>(std::max(vp[0], 0)), td.Width), y0 = std::min<UINT>(static_cast<UINT>(std::max(vp[1], 0)), td.Height);
            const UINT w = std::min<UINT>(static_cast<UINT>(std::max(vp[2], 0)), std::min(td.Width - x0, width_));
            const UINT ht = std::min<UINT>(static_cast<UINT>(std::max(vp[3], 0)), std::min(td.Height - y0, height_));
            if (w == 0 || ht == 0) return;
            const D3D11_BOX box{x0, y0, 0, x0 + w, y0 + ht, 1};
            context_->CopySubresourceRegion(k == 0 ? targets_[slot].Get() : others_[slot].Get(), 0, 0, 0, 0, tex[k].Get(), 0, &box);
            pox::EyeView& v = views[k];
            for (int i = 0; i < 4; ++i) v.orientation[i] = pose[i];
            for (int i = 0; i < 3; ++i) v.position[i] = pose[4 + i];
            v.tanLeft = -fov[2];  // LibOVR's tangents are all positive
            v.tanRight = fov[3];
            v.tanUp = fov[0];
            v.tanDown = -fov[1];
            v.uMax = static_cast<float>(w) / static_cast<float>(width_);
            v.vMax = static_cast<float>(ht) / static_cast<float>(height_);
        }
        const uint64_t value = ++fenceValue_;
        context4_->Signal(fence_.Get(), value);
        context_->Flush();
        std::memcpy(&f, &views[0], sizeof(views[0]));
        f.other = views[1];
        f.hasOther = both ? 1 : 0;
        f.generation = generation_;
        LARGE_INTEGER c, q;
        QueryPerformanceCounter(&c);
        QueryPerformanceFrequency(&q);
        f.displayTimeNs = static_cast<int64_t>(static_cast<double>(c.QuadPart) * 1e9 / static_cast<double>(q.QuadPart));
        f.fenceValue = value;
        InterlockedExchange64(&h->latestSeq, seq);
        lastPublished_ = seq;
        SetEvent(mapping_.event());
        ++stats.published;
    }

private:
    bool Ensure(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& src, bool both, pox::SharedHeader* h) {
        const DXGI_FORMAT family = Typeless(src.Format);
        // A stuck fence (see pox::kFenceStuck) means starting over with new textures.
        const bool stuck = fence_ && GetTickCount64() - remadeMs_ >= pox::kRemakeIntervalMs && fence_->GetCompletedValue() == pox::kFenceStuck;
        if (stuck) remadeMs_ = GetTickCount64();
        if (!stuck && device == device_.Get() && src.Width == width_ && src.Height == height_ && family == family_ && (!both || hasOthers_)) return true;
        // Rate-limited: if creating fails, don't retry every frame.
        const uint64_t now = GetTickCount64();
        if (lastFailMs_ && now - lastFailMs_ < 5000) return false;
        device_ = device;
        device_->GetImmediateContext(&context_);
        if (FAILED(device_.As(&device5_)) || FAILED(context_.As(&context4_))) return Fail("the game image's device has no shared fences");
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
        auto make = [&](ComPtr<ID3D11Texture2D>& t, HANDLE& handle, const std::wstring& name) {
            t.Reset();
            if (handle) CloseHandle(handle);
            handle = nullptr;
            ComPtr<IDXGIResource1> res;
            return SUCCEEDED(device_->CreateTexture2D(&d, nullptr, &t)) && SUCCEEDED(t.As(&res)) &&
                   SUCCEEDED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name.c_str(), &handle));
        };
        for (UINT i = 0; i < pox::kSlots; ++i) {
            if (!make(targets_[i], handles_[i], pox::SharedObjectName(pid, generation, pox::SlotName(i).c_str()))) return Fail("could not create a shared texture");
            others_[i].Reset();
            if (otherHandles_[i]) CloseHandle(otherHandles_[i]);
            otherHandles_[i] = nullptr;
            if (both && !make(others_[i], otherHandles_[i], pox::SharedObjectName(pid, generation, pox::OtherSlotName(i).c_str())))
                return Fail("could not create a shared texture for the other eye");
        }
        fence_.Reset();
        if (fenceHandle_) CloseHandle(fenceHandle_);
        fenceHandle_ = nullptr;
        if (FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_))) ||
            FAILED(fence_->CreateSharedHandle(nullptr, GENERIC_ALL, pox::SharedObjectName(pid, generation, L"f").c_str(), &fenceHandle_)))
            return Fail("could not create the shared fence");
        fenceValue_ = 0;
        width_ = src.Width;
        height_ = src.Height;
        family_ = family;
        viewFormat_ = ViewFormat(family);
        hasOthers_ = both;
        generation_ = generation;
        lastFailMs_ = 0;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad))) adapterLuid_ = ad.AdapterLuid;
        pox::ClaimHeader(h, pid, adapterLuid_, width_, height_, static_cast<uint32_t>(viewFormat_), generation_);
        Log("sharing the game's image: %ux%u, format %d (read as %d), generation %d, second eye %s", width_, height_, src.Format, viewFormat_, generation,
            both ? "yes" : "no");
        return true;
    }
    bool Fail(const char* why) {
        Log("%s; trying again in 5 s", why);
        device_.Reset();
        width_ = height_ = 0;
        lastFailMs_ = GetTickCount64();
        return false;
    }

    SwapChainIntFn getLength_ = nullptr, getIndex_ = nullptr;
    GetBufferDxFn getBuffer_ = nullptr;
    pox::SharedMapping mapping_;
    bool mappingOpen_ = false, mappingFailed_ = false;
    LONG64 lastPublished_ = 0;
    uint64_t otherMs_ = 0, lastFailMs_ = 0, remadeMs_ = 0;
    DWORD kindPid_ = 0;
    pox::Producer kind_ = pox::Producer::None;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Texture2D> targets_[pox::kSlots], others_[pox::kSlots];
    HANDLE handles_[pox::kSlots] = {}, otherHandles_[pox::kSlots] = {}, fenceHandle_ = nullptr;
    ComPtr<ID3D11Fence> fence_;
    uint64_t fenceValue_ = 0;
    LUID adapterLuid_{};
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT family_ = DXGI_FORMAT_UNKNOWN, viewFormat_ = DXGI_FORMAT_UNKNOWN;
    bool hasOthers_ = false;
    int generation_ = 0;
};
Publisher g_publisher;
volatile LONG g_failures = 0;
constexpr LONG kMaxFailures = 20;

void PublishSafely(void* session, const void* const* layers, unsigned count) {
    if (g_failures >= kMaxFailures) return;
    __try {
        g_publisher.Publish(session, layers, count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&g_failures) == kMaxFailures) Log("copying failed %ld times; stopped copying until SteamVR restarts", kMaxFailures);
    }
}

// ---- The pass-through ----

// LibOVR: ovrResult ovr_EndFrame(ovrSession, long long frameIndex, const ovrViewScaleDesc*, const ovrLayerHeader* const*, unsigned)
using EndFrameFn = int(__cdecl*)(void* session, long long frameIndex, const void* viewScale, const void* const* layers, unsigned count);

struct Hook {
    const char* name;
    void* fn;                                  // our pass-through
    EndFrameFn volatile original = nullptr;
    std::vector<void**> slots;                 // where the oculus driver keeps its pointer
};
int __cdecl HookEndFrame(void*, long long, const void*, const void* const*, unsigned);
int __cdecl HookSubmitFrame(void*, long long, const void*, const void* const*, unsigned);
// VD's LibOVR exports ovr_SubmitFrame2, not ovr_SubmitFrame; driver_oculus keeps pointers to both of these.
Hook g_hooks[2] = {{"ovr_EndFrame", reinterpret_cast<void*>(&HookEndFrame)}, {"ovr_SubmitFrame2", reinterpret_cast<void*>(&HookSubmitFrame)}};
volatile LONG g_inFlight = 0;

int PassThrough(Hook& hook, void* session, long long frameIndex, const void* viewScale, const void* const* layers, unsigned count) {
    InterlockedIncrement(&g_inFlight);
    const EndFrameFn original = hook.original;
    PublishSafely(session, layers, count);
    const int result = original(session, frameIndex, viewScale, layers, count);
    InterlockedDecrement(&g_inFlight);
    return result;
}
int __cdecl HookEndFrame(void* s, long long i, const void* v, const void* const* l, unsigned c) { return PassThrough(g_hooks[0], s, i, v, l, c); }
int __cdecl HookSubmitFrame(void* s, long long i, const void* v, const void* const* l, unsigned c) { return PassThrough(g_hooks[1], s, i, v, l, c); }

// Every pointer-sized value equal to `target` in a module's data sections.
std::vector<void**> FindPointers(HMODULE module, void* target) {
    std::vector<void**> found;
    auto* base = reinterpret_cast<uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++section) {
        if (!(section->Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_INITIALIZED_DATA))) continue;
        if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        // Page by page: a section can span regions with different protection, and one unreadable page mustn't hide
        // the rest.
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

bool WriteSlot(void** slot, void* expected, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    const bool swapped = InterlockedCompareExchangePointer(slot, value, expected) == expected;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return swapped;
}

HMODULE FindLibOvr() {
    HMODULE ovr = GetModuleHandleW(L"VirtualDesktop.LibOVRRT64_1.dll");
    return ovr ? ovr : GetModuleHandleW(L"LibOVRRT64_1.dll");
}

bool g_disabled = false, g_installed = false;
HANDLE g_activeEvent = nullptr;  // held open while hooked in: tells the viewer the compositor DLL isn't needed
uint64_t g_startMs = 0, g_lastTryMs = 0, g_lastCheckMs = 0, g_lastStatsMs = 0;
int g_tries = 0;
bool g_saidWaiting = false, g_saidNoPointers = false;

void TryInstall() {
    HMODULE oculus = GetModuleHandleW(L"driver_oculus.dll");
    HMODULE ovr = FindLibOvr();
    if (!oculus || !ovr) {
        if (!g_saidWaiting) Log("waiting for SteamVR's oculus driver and LibOVR (driver_oculus %p, LibOVR %p)", oculus, ovr);
        g_saidWaiting = true;
        return;
    }
    ++g_tries;
    int total = 0;
    for (Hook& h : g_hooks) {
        void* target = reinterpret_cast<void*>(GetProcAddress(ovr, h.name));
        h.slots.clear();
        if (!target) continue;
        h.original = reinterpret_cast<EndFrameFn>(target);  // set before any slot points at us
        for (void** slot : FindPointers(oculus, target))
            if (WriteSlot(slot, target, h.fn)) h.slots.push_back(slot);
        total += static_cast<int>(h.slots.size());
    }
    // The oculus driver may only fill its table once its LibOVR session starts, so keep looking until then.
    if (total == 0) {
        if (!g_saidNoPointers) Log("no pointers to ovr_EndFrame or ovr_SubmitFrame2 in driver_oculus yet; still looking");
        g_saidNoPointers = true;
        return;
    }
    wchar_t ovrPath[MAX_PATH] = {};
    GetModuleFileNameW(ovr, ovrPath, MAX_PATH);
    g_publisher.Init(ovr);
    g_installed = true;
    if (!g_activeEvent) g_activeEvent = CreateEventW(nullptr, TRUE, FALSE, pox::CaptureDriverActiveName().c_str());
    Log("installed: %zu pointer(s) to ovr_EndFrame, %zu to ovr_SubmitFrame2; LibOVR is %ls", g_hooks[0].slots.size(), g_hooks[1].slots.size(), ovrPath);
}

// Puts back every pointer that still points at us.
void Uninstall() {
    HMODULE ovr = FindLibOvr();
    for (Hook& h : g_hooks) {
        // If LibOVR was reloaded, its current address is the right one to put back.
        void* current = ovr ? reinterpret_cast<void*>(GetProcAddress(ovr, h.name)) : nullptr;
        void* restore = current ? current : reinterpret_cast<void*>(h.original);
        for (void** slot : h.slots) WriteSlot(slot, h.fn, restore);
        h.slots.clear();
    }
    g_installed = false;
    if (g_activeEvent) CloseHandle(g_activeEvent);
    g_activeEvent = nullptr;
}

// If the oculus driver rewrote its pointers (a new LibOVR session), look them up again.
void CheckInstalled() {
    for (const Hook& h : g_hooks)
        for (void** slot : h.slots)
            if (!Readable(slot, sizeof(void*)) || *slot != h.fn) {
                Log("the oculus driver's pointers changed; looking them up again");
                Uninstall();
                g_lastTryMs = 0;
                return;
            }
}

void Tick() {
    if (g_disabled) return;
    const uint64_t now = GetTickCount64();
    if (!g_startMs) g_startMs = now;
    if (!g_installed) {
        // Twice a second for the first three minutes, then every 10 s (a headset connected later).
        const uint64_t interval = now - g_startMs < 180000 ? 500 : 10000;
        if (now - g_lastTryMs < interval) return;
        g_lastTryMs = now;
        TryInstall();
        return;
    }
    if (now - g_lastCheckMs >= 2000) {
        g_lastCheckMs = now;
        CheckInstalled();
    }
    if (now - g_lastStatsMs >= 60000) {
        g_lastStatsMs = now;
        const Stats& s = g_publisher.stats;
        if (s.frames) Log("so far: %ld frames, %ld copied, %ld without a game layer, %ld left to the OpenXR layer, %ld without a viewer", s.frames,
                          s.published, s.noGame, s.standBack, s.noViewer);
    }
}

// vr::IServerTrackedDeviceProvider_004, declared by hand: nothing else of the driver API is needed.
class Provider {
public:
    virtual int Init(void* /*IVRDriverContext*/) {
        g_disabled = !g_dir.empty() && GetFileAttributesW((g_dir + L"\\capture_driver_off").c_str()) != INVALID_FILE_ATTRIBUTES;
        Log("loaded into pid %lu%s", GetCurrentProcessId(), g_disabled ? "; capture_driver_off is present, so staying idle" : "");
        return 0;  // VRInitError_None
    }
    virtual void Cleanup() {
        Uninstall();
        // Let frames already inside the pass-through finish before SteamVR unloads this DLL.
        for (int i = 0; i < 100 && g_inFlight > 0; ++i) Sleep(5);
        const Stats& s = g_publisher.stats;
        Log("unloaded: %ld frames, %ld copied", s.frames, s.published);
    }
    virtual const char* const* GetInterfaceVersions() {
        static const char* const kVersions[] = {"IServerTrackedDeviceProvider_004", nullptr};
        return kVersions;
    }
    virtual void RunFrame() { Tick(); }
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
        SetUpFolder();
    }
    return TRUE;
}
