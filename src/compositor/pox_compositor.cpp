// Loaded into vrcompositor.exe. It copies a game's eye image, before overlays are added, to the viewer, along with
// the exact pose the game rendered it with. It works for any game SteamVR runs and doesn't touch the game.
//
// How it finds the frame, from reverse engineering the compositor (SteamVR 2.18.4, and 2.19.7 for the Index):
// - A 400-byte constant buffer per eye is written once per frame. Bytes 0x00-0x3F hold the eye's camera matrix,
//   with the game's rotation transposed and the eye position in the last row. Byte 0x180 holds the image index.
// - Each eye's three images are bound together at pixel shader slots 0, 1 and 2, just after that eye's buffer.
// - With a headset SteamVR drives itself ("direct mode": Valve Index), the images are bound on a deferred context, where
//   the drawing is recorded before the poses are filled in, and with other buffers than the ones written: see
//   "Drawing recorded ahead" below.
// Those are checked by content, and if they stop matching after a SteamVR update, capture just stays off.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>

#include "../common/data_dir.h"
#include "../common/shared.h"
#include "../viewer/steamvr_source.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kEyeBufferSize = 400;
constexpr UINT kIndexOffset = 0x180;
constexpr size_t kViewOffset = 0x80;

std::wstring g_logPath;
std::recursive_mutex g_mutex;

void Log(const char* fmt, ...) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"a") != 0 || !f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputc('\n', f);
    fclose(f);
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

struct Eye {
    ID3D11Resource* buffer = nullptr;
    ComPtr<ID3D11Texture2D> images[3];
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    float position[3] = {};
    float right[3] = {};
    uint32_t lastPublishedIndex = 0xffffffff;
    DWORD ownerPid = 0;
    // The latest write of this eye's buffer, for publishing both eyes together.
    float matrix[16] = {};  // see GamePose
    uint32_t index = 0;
    uint64_t writeSerial = 0;
};
uint64_t g_writeSerial = 0;
uint64_t g_pairSerial = 0;  // the last write already used for a pair

// Publish only for a running game, not for a game that has closed or for SteamVR's own scene.
bool OwnerIsRunningGame(DWORD pid) {
    static DWORD s_pid = 0;
    static uint64_t s_checkedMs = 0;
    static bool s_result = false;
    const uint64_t now = GetTickCount64();
    if (pid == s_pid && now - s_checkedMs < 1000) return s_result;
    s_pid = pid;
    s_checkedMs = now;
    s_result = false;
    if (pid == 0 || pid == GetCurrentProcessId()) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    DWORD code = 0;
    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    if (GetExitCodeProcess(p, &code) && code == STILL_ACTIVE && QueryFullProcessImageNameW(p, 0, path, &size)) {
        std::wstring lower = path;
        for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
        s_result = lower.find(L"\\steamapps\\common\\steamvr\\") == std::wstring::npos;
    }
    CloseHandle(p);
    return s_result;
}
Eye g_eyes[2];
int g_lastWrittenEye = -1;
int g_nextBindEye = 0;
uint32_t g_lastPassIndex = 0xffffffff;
bool g_eyesOrdered = false;

// Only the most recently loaded copy publishes, so a newer build can be loaded without restarting SteamVR.
volatile LONG* g_newest = nullptr;
LONG g_myCopy = 0;
void ClaimNewest() {
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LONG), L"Local\\PoxVrTools.CompositorCopy");
    if (!m) return;
    g_newest = static_cast<volatile LONG*>(MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG)));
    if (g_newest) g_myCopy = InterlockedIncrement(g_newest);
}
bool IsNewestCopy() {
    return !g_newest || *g_newest == g_myCopy;
}

using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using SetSRVFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using OpenFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, HANDLE, REFIID, void**);
using SetCbFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
// Each patched context table keeps its own originals: one may already lead to an older copy of this DLL, another
// straight to d3d11.dll.
using CopyResFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
using ResolveFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
struct ContextHooks {
    void** table;
    bool deferred;  // records drawing for later instead of doing it
    MapFn map;
    UnmapFn unmap;
    SetSRVFn setSrv;
    SetCbFn vsCb, psCb;
    // Only hooked while tracing.
    SetSRVFn vsSrv, csSrv;
    CopyResFn copyRes;
    CopyRegionFn copyRegion;
    ResolveFn resolve;
};
constexpr LONG kMaxHooked = 24;
ContextHooks g_hooked[kMaxHooked] = {};
volatile LONG g_hookedCount = 0;  // entries are complete before this counts them, so hooks can read without a lock
const ContextHooks& HooksFor(ID3D11DeviceContext* c) {
    void** table = *reinterpret_cast<void***>(c);
    const LONG n = g_hookedCount;
    for (LONG i = 0; i < n; ++i)
        if (g_hooked[i].table == table) return g_hooked[i];
    return g_hooked[0];  // not reached: only patched tables lead here
}
OpenFn g_open = nullptr;
void** g_contextTable = nullptr;
std::map<ID3D11Resource*, void*> g_mapped;

// Publishes frames using the same shared memory protocol as the OpenXR layer.
class Publisher {
public:
    // Whether the viewer wants both eyes, and which one is its main eye. False if no viewer is running.
    bool WantsBoth(int* mainEye) {
        if (!Ready()) return false;
        const pox::SharedHeader* h = mapping_.header();
        const uint64_t viewerTick = static_cast<uint64_t>(h->viewerTickMs);
        if (viewerTick == 0 || GetTickCount64() - viewerTick > pox::kViewerTimeoutMs) return false;
        *mainEye = h->requestedEye ? 1 : 0;
        return h->requestBothEyes != 0;
    }

    // `otherSource` and `otherMatrix` are the other eye's, or null to publish the requested eye alone.
    void Publish(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, DXGI_FORMAT viewFormat, int eye, const float* m,
                 ID3D11Texture2D* otherSource = nullptr, const float* otherMatrix = nullptr) {
        if (!Ready()) return;
        pox::SharedHeader* h = mapping_.header();
        const uint64_t now = GetTickCount64();
        const uint64_t viewerTick = static_cast<uint64_t>(h->viewerTickMs);
        if (viewerTick == 0 || now - viewerTick > pox::kViewerTimeoutMs) return;  // no viewer: no cost
        if (static_cast<int>(h->requestedEye) != eye) return;

        // The OpenXR layer has an equally exact image and also runs in the game, so let it win while it's active.
        const LONG64 latest = h->latestSeq;
        if (latest != lastPublished_ && latest != 0) otherMs_ = now;
        lastPublished_ = latest;
        if (otherMs_ != 0 && now - otherMs_ < 500) return;

        D3D11_TEXTURE2D_DESC d{};
        source->GetDesc(&d);
        if (d.SampleDesc.Count > 1) return;
        const DXGI_FORMAT family = ToTypeless(d.Format);
        if (otherSource) {  // the other eye has to fit the same textures
            D3D11_TEXTURE2D_DESC od{};
            otherSource->GetDesc(&od);
            if (od.Width != d.Width || od.Height != d.Height || ToTypeless(od.Format) != family || od.SampleDesc.Count > 1) otherSource = nullptr;
        }
        const bool withOther = otherSource != nullptr || hasOther_;
        // A stuck fence (see pox::kFenceStuck) means starting over with new textures.
        const bool stuck = fence_ && now - remadeMs_ >= pox::kRemakeIntervalMs && fence_->GetCompletedValue() == pox::kFenceStuck;
        if (stuck) remadeMs_ = now;
        if (stuck || !device_ || d.Width != width_ || d.Height != height_ || family != family_ || viewFormat != viewFormat_ || withOther != hasOther_) {
            if (!Create(ctx, d.Width, d.Height, family, viewFormat, withOther, h)) return;
        }
        if (!system_ && !LoadSystem()) return;
        // Back after another source (the capture driver) had the viewer: say again that these frames are ours.
        if (!pox::HeaderIsMine(h, GetCurrentProcessId(), generation_))
            pox::ClaimHeader(h, GetCurrentProcessId(), adapterLuid_, width_, height_, static_cast<uint32_t>(viewFormat_), generation_);

        int64_t seq = latest + 1;
        if (static_cast<LONG>(seq % pox::kSlots) + 1 == h->viewerReadingSlot) ++seq;
        const UINT slot = static_cast<UINT>(seq % pox::kSlots);
        ctx->CopyResource(targets_[slot].Get(), source);
        if (otherSource) ctx->CopyResource(others_[slot].Get(), otherSource);
        const uint64_t value = ++fenceValue_;
        context4_->Signal(fence_.Get(), value);
        ctx->Flush();

        pox::FrameInfo& f = h->frames[slot];
        pox::EyeView mainView{};
        Describe(eye, m, &mainView);
        static_assert(offsetof(pox::FrameInfo, vMax) + sizeof(float) == sizeof(pox::EyeView), "FrameInfo must start with an EyeView");
        std::memcpy(&f, &mainView, sizeof(mainView));
        f.hasOther = otherSource ? 1 : 0;
        if (otherSource) Describe(eye ^ 1, otherMatrix, &f.other);
        f.generation = generation_;
        LARGE_INTEGER counter, frequency;
        QueryPerformanceCounter(&counter);
        QueryPerformanceFrequency(&frequency);
        f.displayTimeNs = static_cast<int64_t>(static_cast<double>(counter.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart));
        f.fenceValue = value;
        InterlockedExchange64(&h->latestSeq, seq);
        lastPublished_ = seq;
        SetEvent(mapping_.event());
    }

private:
    // An eye's pose from its buffer, plus its FOV from SteamVR.
    void Describe(int eye, const float* m, pox::EyeView* v) {
        // The buffer stores the rotation transposed relative to the game's matrix.
        vr::HmdMatrix34_t game{};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) game.m[r][c] = m[c * 4 + r];
            game.m[r][3] = m[12 + r];
        }
        const pox::Quat q = pox::SteamVrSource::QuatFromMatrix(game);
        float left = 0, right = 0, top = 0, bottom = 0;
        system_->GetProjectionRaw(eye == 0 ? vr::Eye_Left : vr::Eye_Right, &left, &right, &top, &bottom);
        v->orientation[0] = q.x;
        v->orientation[1] = q.y;
        v->orientation[2] = q.z;
        v->orientation[3] = q.w;
        v->position[0] = m[12];
        v->position[1] = m[13];
        v->position[2] = m[14];
        v->tanLeft = left;
        v->tanRight = right;
        // OpenVR's names are swapped: "bottom" is the up tangent and "top" the down one (Valve's ComposeProjection
        // builds a y-up matrix from bottom - top). Confirmed on Quest 3 by picture motion: up 0.966, down 1.428.
        v->tanUp = bottom;
        v->tanDown = top;
        v->uMax = v->vMax = 1.0f;
    }

    bool Ready() {
        if (!mappingOpen_ && !mappingFailed_) {
            mappingOpen_ = mapping_.Open();
            mappingFailed_ = !mappingOpen_;
            if (mappingFailed_) Log("could not open shared memory; a different version of the layer or viewer may be running");
        }
        return mappingOpen_;
    }
    bool LoadSystem() {
        HMODULE api = GetModuleHandleW(L"openvr_api.dll");
        if (!api) return false;
        using GetFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);
        auto get = reinterpret_cast<GetFn>(GetProcAddress(api, "VR_GetGenericInterface"));
        if (!get) return false;
        vr::EVRInitError error = vr::VRInitError_None;
        system_ = static_cast<vr::IVRSystem*>(get(vr::IVRSystem_Version, &error));
        if (!system_) Log("could not get IVRSystem (%s): error %d", vr::IVRSystem_Version, static_cast<int>(error));
        return system_ != nullptr;
    }
    bool Create(ID3D11DeviceContext* ctx, UINT w, UINT h, DXGI_FORMAT family, DXGI_FORMAT viewFormat, bool withOther, pox::SharedHeader* header) {
        device_.Reset();
        ctx->GetDevice(&device_);
        if (!device_ || FAILED(device_.As(&device5_)) || FAILED(ComPtr<ID3D11DeviceContext>(ctx).As(&context4_))) {
            device_.Reset();
            return false;
        }
        const int generation = static_cast<int>(header->generation) + 1;
        const DWORD pid = GetCurrentProcessId();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = family;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        auto make = [&](ComPtr<ID3D11Texture2D>& target, HANDLE& owned, const std::wstring& name) {
            target.Reset();
            ComPtr<IDXGIResource1> res;
            HANDLE handle = nullptr;
            if (FAILED(device_->CreateTexture2D(&d, nullptr, &target)) || FAILED(target.As(&res)) ||
                FAILED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name.c_str(), &handle)))
                return false;
            if (owned) CloseHandle(owned);
            owned = handle;
            return true;
        };
        for (UINT i = 0; i < pox::kSlots; ++i) {
            others_[i].Reset();
            if (otherHandles_[i]) CloseHandle(otherHandles_[i]);
            otherHandles_[i] = nullptr;
            if (!make(targets_[i], handles_[i], pox::SharedObjectName(pid, generation, pox::SlotName(i).c_str())) ||
                (withOther && !make(others_[i], otherHandles_[i], pox::SharedObjectName(pid, generation, pox::OtherSlotName(i).c_str())))) {
                Log("could not create shared texture %u", i);
                device_.Reset();
                return false;
            }
        }
        hasOther_ = withOther;
        fence_.Reset();
        HANDLE handle = nullptr;
        if (FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_))) ||
            FAILED(fence_->CreateSharedHandle(nullptr, GENERIC_ALL, pox::SharedObjectName(pid, generation, L"f").c_str(), &handle))) {
            Log("could not create shared fence");
            device_.Reset();
            return false;
        }
        if (fenceHandle_) CloseHandle(fenceHandle_);
        fenceHandle_ = handle;
        fenceValue_ = 0;
        width_ = w;
        height_ = h;
        family_ = family;
        viewFormat_ = viewFormat;
        generation_ = generation;

        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad))) adapterLuid_ = ad.AdapterLuid;
        pox::ClaimHeader(header, pid, adapterLuid_, w, h, static_cast<uint32_t>(viewFormat), generation);
        Log("sharing the game's image: %ux%u, view format %d, generation %d, second eye %s", w, h, static_cast<int>(viewFormat), generation,
            withOther ? "yes" : "no");
        return true;
    }

    pox::SharedMapping mapping_;
    bool mappingOpen_ = false, mappingFailed_ = false;
    vr::IVRSystem* system_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Texture2D> targets_[pox::kSlots];
    ComPtr<ID3D11Texture2D> others_[pox::kSlots];
    bool hasOther_ = false;
    ComPtr<ID3D11Fence> fence_;
    HANDLE handles_[pox::kSlots] = {};
    HANDLE otherHandles_[pox::kSlots] = {};
    HANDLE fenceHandle_ = nullptr;
    uint64_t fenceValue_ = 0, remadeMs_ = 0;
    LUID adapterLuid_{};
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT family_ = DXGI_FORMAT_UNKNOWN, viewFormat_ = DXGI_FORMAT_UNKNOWN;
    int generation_ = 0;
    LONG64 lastPublished_ = 0;
    uint64_t otherMs_ = 0;
};
Publisher g_publisher;

// A real eye buffer: a rotation matrix on top, a homogeneous 1 after the position, and a small image index.
bool LooksLikeEyeBuffer(const float* f, uint32_t index) {
    if (index > 2) return false;
    if (std::fabs(f[15] - 1.0f) > 1e-3f) return false;
    for (int r = 0; r < 3; ++r) {
        const float* row = f + r * 4;
        const float len = row[0] * row[0] + row[1] * row[1] + row[2] * row[2];
        if (std::fabs(len - 1.0f) > 0.02f || std::fabs(row[3]) > 1e-3f) return false;
    }
    return true;
}

// Short ordered record of what happens each frame, for checking the eye assignment.
int g_seqLeft = 0;  // raise to record the first events after loading
bool g_traceBinds = false;  // trace where game images are bound, not every buffer write
void Seq(const char* fmt, ...) {
    if (g_seqLeft <= 0 || !IsNewestCopy()) return;
    --g_seqLeft;
    char line[200];
    va_list a;
    va_start(a, fmt);
    vsprintf_s(line, fmt, a);
    va_end(a);
    Log("SEQ%ld %s", g_myCopy, line);
}

// Works out which buffer is the left eye once both have been seen.
void OrderEyes() {
    if (g_eyesOrdered || !g_eyes[0].buffer || !g_eyes[1].buffer) return;
    const float* a = g_eyes[0].position;
    const float* b = g_eyes[1].position;
    const float* right = g_eyes[0].right;
    const float along = (b[0] - a[0]) * right[0] + (b[1] - a[1]) * right[1] + (b[2] - a[2]) * right[2];
    if (std::fabs(along) < 0.01f) return;  // no usable eye separation yet
    if (along < 0) std::swap(g_eyes[0], g_eyes[1]);
    g_eyesOrdered = true;
    Log("eyes identified, separation %.1f mm", std::fabs(along) * 1000.0f);
}

// Publishes both eyes once both buffers have been written with the main eye's new image index. That's checked on
// every buffer write: some games are composited in two passes per frame and some in one, and the image binds that
// follow the writes don't happen for every game. If the eyes keep showing different indices, the main eye goes alone.
int g_unpairedMainWrites = 0;
void PublishPair(ID3D11DeviceContext* ctx, int mainEye) {
    Eye& m = g_eyes[mainEye];
    Eye& o = g_eyes[mainEye ^ 1];
    if (m.index == m.lastPublishedIndex || !m.images[m.index] || !OwnerIsRunningGame(m.ownerPid)) return;
    const bool paired = o.index == m.index && m.writeSerial > g_pairSerial && o.writeSerial > g_pairSerial && o.images[o.index] && o.ownerPid == m.ownerPid;
    Seq("PAIR? main index %u (last %u), other index %u, serials %llu %llu after %llu: %s", m.index, m.lastPublishedIndex, o.index, m.writeSerial,
        o.writeSerial, g_pairSerial, paired ? "pair" : "wait");
    if (!paired) {
        // Counted once per main-eye write, so a pass where the other eye comes second doesn't count.
        if (m.writeSerial == g_writeSerial && ++g_unpairedMainWrites >= 3) {
            m.lastPublishedIndex = m.index;
            g_publisher.Publish(ctx, m.images[m.index].Get(), m.viewFormat, mainEye, m.matrix);
        }
        return;
    }
    g_unpairedMainWrites = 0;
    g_pairSerial = g_writeSerial;
    m.lastPublishedIndex = m.index;
    g_publisher.Publish(ctx, m.images[m.index].Get(), m.viewFormat, mainEye, m.matrix, o.images[o.index].Get(), o.matrix);
}

// ---- Drawing recorded ahead ----
//
// Seen on a Valve Index (SteamVR 2.19.7, 2026-12-23), each frame, all on one thread:
//   immediate context: write both eye buffers, with the new image index
//   deferred context:  per eye, twice: bind another 400-byte buffer (slot 3), then the eye's three images (slots 0-2)
//   immediate context: write both eye buffers again, then execute the recording
// The bound buffers are filled from the written ones on the graphics card, so they aren't the ones in g_eyes. Which eye
// each belongs to is read back from it once: it holds the same camera matrix.

struct RecordedEye {
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11Buffer> readBack;
    ComPtr<ID3D11Texture2D> images[3];
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    DWORD ownerPid = 0;
    uint64_t seenMs = 0;
    int eye = -1;  // not known yet
};
RecordedEye g_recorded[2];
ComPtr<ID3D11Buffer> g_recordedBuffer;  // the eye-sized buffer bound last while recording; held, since images may be bound much later
bool g_readingBack = false;
uint64_t g_readBackMs = 0;
int g_readBackTries = 0;

void UseImages(int eye, ComPtr<ID3D11Texture2D> (&images)[3], DXGI_FORMAT viewFormat, DWORD owner) {
    Eye& e = g_eyes[eye];
    if (e.images[0].Get() == images[0].Get()) return;
    D3D11_TEXTURE2D_DESC d{};
    images[0]->GetDesc(&d);
    Log("eye %d now uses images %ux%u, view format %d, from process %lu", eye, d.Width, d.Height, static_cast<int>(viewFormat), owner);
    for (int i = 0; i < 3; ++i) e.images[i] = images[i];
    e.viewFormat = viewFormat;
    e.ownerPid = owner;
}

void OnBufferRecorded(UINT count, ID3D11Buffer* const* buffers) {
    for (UINT i = 0; buffers && i < count; ++i) {
        if (!buffers[i]) continue;
        D3D11_BUFFER_DESC d{};
        buffers[i]->GetDesc(&d);
        if (d.ByteWidth == kEyeBufferSize) g_recordedBuffer = buffers[i];
    }
}

void OnImagesRecorded(ComPtr<ID3D11Texture2D> (&images)[3], DXGI_FORMAT viewFormat, DWORD owner) {
    if (!g_recordedBuffer || !owner) return;
    const uint64_t now = GetTickCount64();
    RecordedEye* r = nullptr;
    for (RecordedEye& known : g_recorded)
        if (known.buffer == g_recordedBuffer) r = &known;
    if (!r) {
        for (RecordedEye& known : g_recorded)
            if (!r && (!known.buffer || now - known.seenMs > 1000)) r = &known;
        if (!r) return;
        *r = {};
        r->buffer = g_recordedBuffer;
        for (RecordedEye& known : g_recorded) known.eye = -1;  // the two are told apart together
        g_readingBack = false;
        g_readBackTries = 0;
    }
    r->seenMs = now;
    for (int i = 0; i < 3; ++i) r->images[i] = images[i];
    r->viewFormat = viewFormat;
    r->ownerPid = owner;
    if (r->eye >= 0) UseImages(r->eye, r->images, viewFormat, owner);
}

// Tells the two recorded buffers apart by the eye positions in them. Both are copied at the same moment, and read once
// the graphics card is done, without waiting for it.
void IdentifyRecorded(ID3D11DeviceContext* ctx) {
    constexpr int kTries = 40;
    if (!g_recorded[0].buffer || !g_recorded[1].buffer || (g_recorded[0].eye >= 0 && g_recorded[1].eye >= 0)) return;
    const uint64_t now = GetTickCount64();
    if (!g_readingBack) {
        if (g_readBackTries > 0 && now - g_readBackMs < 250) return;
        ComPtr<ID3D11Device> device;
        ctx->GetDevice(&device);
        for (RecordedEye& r : g_recorded) {
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = kEyeBufferSize;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (!r.readBack && FAILED(device->CreateBuffer(&d, nullptr, &r.readBack))) return;
            ctx->CopyResource(r.readBack.Get(), r.buffer.Get());
        }
        g_readingBack = true;
        g_readBackMs = now;
        ++g_readBackTries;
        return;
    }
    float eyes[2][100];
    for (int i = 0; i < 2; ++i) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = ctx->Map(g_recorded[i].readBack.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        if (FAILED(hr)) {
            g_readingBack = false;
            return;
        }
        std::memcpy(eyes[i], m.pData, sizeof(eyes[i]));
        ctx->Unmap(g_recorded[i].readBack.Get(), 0);
    }
    g_readingBack = false;
    float along = 0;
    bool readable = true;
    for (int i = 0; i < 2; ++i) readable = readable && LooksLikeEyeBuffer(eyes[i], *reinterpret_cast<const uint32_t*>(&eyes[i][kIndexOffset / 4]));
    for (int i = 0; readable && i < 3; ++i) along += (eyes[1][12 + i] - eyes[0][12 + i]) * eyes[0][i];
    if (!readable || std::fabs(along) < 0.01f) {
        if (g_readBackTries == kTries) Log("recorded drawing: can't tell the eyes apart (eye buffers: %s, %.1f mm)", readable ? "yes" : "no", along * 1000.0f);
        return;
    }
    g_recorded[0].eye = along > 0 ? 0 : 1;
    g_recorded[1].eye = g_recorded[0].eye ^ 1;
    float turn = 0;  // the angle between the two eyes' forward axes: an Index's are turned outward
    for (int i = 0; i < 3; ++i) turn += eyes[0][8 + i] * eyes[1][8 + i];
    Log("recorded drawing: eyes told apart, the %s one is drawn first, separation %.1f mm, turned %.1f degrees apart", g_recorded[0].eye == 0 ? "left" : "right",
        std::fabs(along) * 1000.0f, std::acos(std::clamp(turn, -1.0f, 1.0f)) * 57.29578f);
    for (RecordedEye& r : g_recorded) UseImages(r.eye, r.images, r.viewFormat, r.ownerPid);
}

// The game's pose for one eye: right, up, back and position, a row each. It comes from the game's view matrix at 0x80. The
// camera matrix at 0x00 is the headset's own eye, which is the same thing only if the headset's eyes look straight ahead.
// An Index's are turned outward by 5 degrees each, while SteamVR has the games draw straight ahead.
//
// Known limit: both are for the refresh being drawn. When a game misses refreshes in a headset SteamVR drives itself, some
// pictures come up one refresh later than they were drawn for, so their pose is up to one refresh too new. Which ones
// can't be told from the buffer (measured on an Index at 120 Hz, see CLAUDE.md).
void GamePose(const float* buffer, float (&pose)[16]) {
    const float* view = buffer + kViewOffset / 4;
    for (int axis = 0; axis < 3; ++axis) {
        for (int c = 0; c < 3; ++c) pose[axis * 4 + c] = view[c * 4 + axis];
        pose[axis * 4 + 3] = 0;
    }
    std::memcpy(pose + 12, buffer + 12, 4 * sizeof(float));  // the eye is in the same place in both
}

void OnEyeBufferWritten(ID3D11DeviceContext* ctx, ID3D11Resource* buffer, const void* data) {
    const auto* f = static_cast<const float*>(data);
    const uint32_t index = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(data) + kIndexOffset);
    if (!LooksLikeEyeBuffer(f, index)) {
        Seq("REJECT 400-byte write %p: index %u, f[15] %.3f, row lengths %.3f %.3f %.3f", buffer, index, f[15], f[0] * f[0] + f[1] * f[1] + f[2] * f[2],
            f[4] * f[4] + f[5] * f[5] + f[6] * f[6], f[8] * f[8] + f[9] * f[9] + f[10] * f[10]);
        return;
    }

    int eye = -1;
    for (int i = 0; i < 2; ++i) {
        if (g_eyes[i].buffer == buffer) eye = i;
    }
    if (eye < 0) {
        for (int i = 0; i < 2 && eye < 0; ++i) {
            if (!g_eyes[i].buffer) {
                g_eyes[i].buffer = buffer;
                eye = i;
            }
        }
        if (eye < 0) return;
    }
    Eye& e = g_eyes[eye];
    for (int i = 0; i < 3; ++i) {
        e.position[i] = f[12 + i];
        e.right[i] = f[i];  // the rotation is transposed, so the camera's right vector is the first row
    }
    GamePose(f, e.matrix);
    e.index = index;
    e.writeSerial = ++g_writeSerial;
    OrderEyes();
    for (int i = 0; i < 2; ++i) {
        if (g_eyes[i].buffer == buffer) eye = i;
    }
    g_lastWrittenEye = eye;
    if (!g_eyesOrdered) return;
    IdentifyRecorded(ctx);
    if (!g_traceBinds) Seq("WRITE eye %d buffer %p index %u", eye, buffer, index);
    // Each frame is rendered in two passes, each writing both eye buffers and then binding one eye's image set.
    // The first pass after the index changes is the left eye, and the second is the right.
    if (eye == 0) {
        g_nextBindEye = index != g_lastPassIndex ? 0 : 1;
        g_lastPassIndex = index;
    }
    if (!IsNewestCopy()) return;
    int mainEye = 0;
    if (g_publisher.WantsBoth(&mainEye)) return PublishPair(ctx, mainEye);
    Eye& current = g_eyes[eye];
    if (current.images[index] && index != current.lastPublishedIndex && OwnerIsRunningGame(current.ownerPid)) {  // once per image, not once per pass
        current.lastPublishedIndex = index;
        g_publisher.Publish(ctx, current.images[index].Get(), current.viewFormat, eye, current.matrix);
    }
}

// The game's three images are bound together right after their eye's buffer.
void OnViewsBound(bool recorded, UINT start, UINT count, ID3D11ShaderResourceView* const* views) {
    if (start != 0 || count < 3 || !views || !views[0] || !views[1] || !views[2] || (!g_eyesOrdered && !recorded)) return;
    ComPtr<ID3D11Texture2D> tex[3];
    D3D11_TEXTURE2D_DESC first{};
    for (int i = 0; i < 3; ++i) {
        ComPtr<ID3D11Resource> res;
        views[i]->GetResource(&res);
        if (!res || FAILED(res.As(&tex[i]))) return;
        D3D11_TEXTURE2D_DESC d{};
        tex[i]->GetDesc(&d);
        if (!(d.MiscFlags & D3D11_RESOURCE_MISC_SHARED) || d.Width < 64 || d.Height < 64) return;
        if (i == 0) first = d;
        else if (d.Width != first.Width || d.Height != first.Height || d.Format != first.Format) return;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    views[0]->GetDesc(&sd);
    Seq("BIND set %p %p %p", tex[0].Get(), tex[1].Get(), tex[2].Get());
    // A set already matched to an eye stays with it, so a lone rebind can't swap the eyes.
    for (int i = 0; !recorded && i < 2; ++i) {
        if (g_eyes[i].images[0].Get() == tex[0].Get()) return;
    }
    static const GUID kName = {0x429b8c22, 0x9188, 0x4b0c, {0x87, 0x42, 0xac, 0xb0, 0xbf, 0x85, 0xc2, 0x00}};
    char name[128] = {};
    UINT nameSize = sizeof(name) - 1;
    if (FAILED(tex[0]->GetPrivateData(kName, &nameSize, name))) name[0] = 0;
    // The compositor names these 'ColorTextureSet-Process<pid>-Image<n>', which tells us who submitted them.
    DWORD owner = 0;
    if (const char* p = strstr(name, "-Process")) owner = strtoul(p + 8, nullptr, 10);
    if (recorded) OnImagesRecorded(tex, sd.Format, strstr(name, "ColorTextureSet") ? owner : 0);
    else UseImages(g_nextBindEye, tex, sd.Format, owner);
}

HRESULT STDMETHODCALLTYPE HookMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* m) {
    const HRESULT hr = HooksFor(c).map(c, r, sub, type, flags, m);
    if (SUCCEEDED(hr) && m && type == D3D11_MAP_WRITE_DISCARD && !HooksFor(c).deferred) {
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
            D3D11_BUFFER_DESC bd{};
            static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
            if (bd.ByteWidth == kEyeBufferSize) {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_mapped[r] = m->pData;
            }
        }
    }
    return hr;
}
void STDMETHODCALLTYPE HookUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    float copy[100];
    bool have = false;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        auto it = g_mapped.find(r);
        if (it != g_mapped.end()) {
            memcpy(copy, it->second, sizeof(copy));  // the data can't be read after the unmap
            have = true;
            g_mapped.erase(it);
        }
    }
    HooksFor(c).unmap(c, r, sub);
    if (have) {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        OnEyeBufferWritten(c, r, copy);
    }
}
void NoteCb(const char* stage, UINT start, UINT count, ID3D11Buffer* const* b) {
    if (!b) return;
    for (UINT i = 0; i < count; ++i) {
        for (int e = 0; e < 2; ++e) {
            if (b[i] && g_eyes[e].buffer == b[i]) Seq("%s-CB slot %u holds eye %d buffer", stage, start + i, e);
        }
    }
}
void STDMETHODCALLTYPE HookVsCb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        NoteCb("VS", s, n, b);
    }
    HooksFor(c).vsCb(c, s, n, b);
}
void STDMETHODCALLTYPE HookPsCb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        NoteCb("PS", s, n, b);
        if (HooksFor(c).deferred) OnBufferRecorded(n, b);
    }
    HooksFor(c).psCb(c, s, n, b);
}

// With tracing on: which game images are bound where. Game images are named ColorTextureSet-Process<pid>-Image<n>.

const char* GameImageName(ID3D11Resource* r, char (&name)[128]) {
    static const GUID kName = {0x429b8c22, 0x9188, 0x4b0c, {0x87, 0x42, 0xac, 0xb0, 0xbf, 0x85, 0xc2, 0x00}};
    name[0] = 0;
    UINT size = sizeof(name) - 1;
    if (!r || FAILED(r->GetPrivateData(kName, &size, name))) name[0] = 0;
    return strstr(name, "ColorTextureSet") ? name : nullptr;
}
void TraceStage(const char* stage, UINT start, UINT count, ID3D11ShaderResourceView* const* views) {
    if (g_seqLeft <= 0 || !views) return;
    for (UINT i = 0; i < count; ++i) {
        if (!views[i]) continue;
        ComPtr<ID3D11Resource> r;
        views[i]->GetResource(&r);
        char name[128];
        if (GameImageName(r.Get(), name)) Seq("%s SRV slot %u: %p '%s'", stage, start + i, r.Get(), name);
    }
}
void STDMETHODCALLTYPE HookVsSrv(ID3D11DeviceContext* c, UINT start, UINT count, ID3D11ShaderResourceView* const* views) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        TraceStage("VS", start, count, views);
    }
    HooksFor(c).vsSrv(c, start, count, views);
}
void STDMETHODCALLTYPE HookCsSrv(ID3D11DeviceContext* c, UINT start, UINT count, ID3D11ShaderResourceView* const* views) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        TraceStage("CS", start, count, views);
    }
    HooksFor(c).csSrv(c, start, count, views);
}
void STDMETHODCALLTYPE HookCopyRes(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        char name[128];
        if (g_seqLeft > 0 && GameImageName(src, name)) Seq("COPY whole %p '%s' to %p", src, name, dst);
    }
    HooksFor(c).copyRes(c, dst, src);
}
void STDMETHODCALLTYPE HookCopyRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource* src, UINT ss,
                                      const D3D11_BOX* box) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        char name[128];
        if (g_seqLeft > 0 && GameImageName(src, name))
            Seq("COPY region %p '%s' sub %u box %d,%d-%d,%d to %p at %u,%u", src, name, ss, box ? static_cast<int>(box->left) : -1,
                box ? static_cast<int>(box->top) : -1, box ? static_cast<int>(box->right) : -1, box ? static_cast<int>(box->bottom) : -1, dst, x, y);
    }
    HooksFor(c).copyRegion(c, dst, ds, x, y, z, src, ss, box);
}
void STDMETHODCALLTYPE HookResolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, ID3D11Resource* src, UINT ss, DXGI_FORMAT f) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        char name[128];
        if (g_seqLeft > 0 && GameImageName(src, name)) Seq("RESOLVE %p '%s' to %p", src, name, dst);
    }
    HooksFor(c).resolve(c, dst, ds, src, ss, f);
}

void STDMETHODCALLTYPE HookSetSrv(ID3D11DeviceContext* c, UINT start, UINT count, ID3D11ShaderResourceView* const* views) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (g_traceBinds) TraceStage("PS", start, count, views);
        OnViewsBound(HooksFor(c).deferred, start, count, views);
    }
    HooksFor(c).setSrv(c, start, count, views);
}

template <typename T>
bool Patch(void** vtable, int index, void* hook, T* original) {
    DWORD old = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *original = reinterpret_cast<T>(vtable[index]);
    InterlockedExchangePointer(&vtable[index], hook);
    DWORD ignored = 0;
    VirtualProtect(&vtable[index], sizeof(void*), old, &ignored);
    return true;
}

// Context vtables are allocated per object, so the real one has to come from the compositor's own device. Any device
// call reaches the hooks below, since device vtables are shared; the first call from a device patches its context.
// More than one device can be patched, because the frame is found by content, not by which device draws it.
using GetCtxFn = void(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11DeviceContext**);
using CreateDeferredFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**);
using CreateBufferFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using CreateTex2DFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateSrvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
using CreateRtvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
using Open1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, HANDLE, REFIID, void**);
using OpenByNameFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, LPCWSTR, DWORD, REFIID, void**);
GetCtxFn g_getCtx = nullptr;
CreateDeferredFn g_createDeferred = nullptr;
CreateBufferFn g_createBuffer = nullptr;
CreateTex2DFn g_createTex2D = nullptr;
CreateSrvFn g_createSrv = nullptr;
CreateRtvFn g_createRtv = nullptr;
Open1Fn g_open1 = nullptr;
OpenByNameFn g_openByName = nullptr;
ID3D11Device* g_ownDevice = nullptr;  // the throwaway device made to reach the shared vtable

void PatchContextTable(void** table, bool deferred);

void PatchContextOf(ID3D11Device* dev) {
    if (!dev || dev == g_ownDevice || !g_getCtx) return;
    ID3D11DeviceContext* ctx = nullptr;
    g_getCtx(dev, &ctx);
    if (!ctx) return;
    void** table = *reinterpret_cast<void***>(ctx);
    ctx->Release();
    PatchContextTable(table, false);
}

void PatchContextTable(void** table, bool deferred) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    const LONG n = g_hookedCount;
    for (LONG i = 0; i < n; ++i)
        if (g_hooked[i].table == table) return;
    if (n >= kMaxHooked) return;
    // Record this table's originals before pointing it at the hooks, so a hook never runs without them.
    ContextHooks& h = g_hooked[n];
    h.table = table;
    h.deferred = deferred;
    h.map = reinterpret_cast<MapFn>(table[14]);
    h.unmap = reinterpret_cast<UnmapFn>(table[15]);
    h.setSrv = reinterpret_cast<SetSRVFn>(table[8]);
    h.vsCb = reinterpret_cast<SetCbFn>(table[7]);
    h.psCb = reinterpret_cast<SetCbFn>(table[16]);
    h.vsSrv = reinterpret_cast<SetSRVFn>(table[25]);
    h.copyRegion = reinterpret_cast<CopyRegionFn>(table[46]);
    h.copyRes = reinterpret_cast<CopyResFn>(table[47]);
    h.resolve = reinterpret_cast<ResolveFn>(table[57]);
    h.csSrv = reinterpret_cast<SetSRVFn>(table[67]);
    InterlockedIncrement(&g_hookedCount);
    void* ignored = nullptr;
    bool ok = Patch(table, 14, reinterpret_cast<void*>(HookMap), &ignored) && Patch(table, 15, reinterpret_cast<void*>(HookUnmap), &ignored) &&
              Patch(table, 8, reinterpret_cast<void*>(HookSetSrv), &ignored) && Patch(table, 7, reinterpret_cast<void*>(HookVsCb), &ignored) &&
              Patch(table, 16, reinterpret_cast<void*>(HookPsCb), &ignored);
    if (g_traceBinds)
        ok = ok && Patch(table, 25, reinterpret_cast<void*>(HookVsSrv), &ignored) && Patch(table, 46, reinterpret_cast<void*>(HookCopyRegion), &ignored) &&
             Patch(table, 47, reinterpret_cast<void*>(HookCopyRes), &ignored) && Patch(table, 57, reinterpret_cast<void*>(HookResolve), &ignored) &&
             Patch(table, 67, reinterpret_cast<void*>(HookCsSrv), &ignored);
    if (!g_contextTable && !deferred) g_contextTable = table;
    Log("context %ld hooked: %d%s", n + 1, ok ? 1 : 0, deferred ? " (deferred)" : "");
}

HRESULT STDMETHODCALLTYPE HookOpen(ID3D11Device* dev, HANDLE h, REFIID iid, void** out) {
    PatchContextOf(dev);
    return g_open(dev, h, iid, out);
}
void STDMETHODCALLTYPE HookGetCtx(ID3D11Device* dev, ID3D11DeviceContext** out) {
    g_getCtx(dev, out);
    PatchContextOf(dev);
}
HRESULT STDMETHODCALLTYPE HookCreateDeferred(ID3D11Device* dev, UINT flags, ID3D11DeviceContext** out) {
    PatchContextOf(dev);
    const HRESULT hr = g_createDeferred(dev, flags, out);
    if (SUCCEEDED(hr) && out && *out && dev != g_ownDevice) PatchContextTable(*reinterpret_cast<void***>(*out), true);
    return hr;
}
HRESULT STDMETHODCALLTYPE HookCreateBuffer(ID3D11Device* dev, const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* i, ID3D11Buffer** o) {
    PatchContextOf(dev);
    return g_createBuffer(dev, d, i, o);
}
HRESULT STDMETHODCALLTYPE HookCreateTex2D(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC* d, const D3D11_SUBRESOURCE_DATA* i, ID3D11Texture2D** o) {
    PatchContextOf(dev);
    return g_createTex2D(dev, d, i, o);
}
HRESULT STDMETHODCALLTYPE HookCreateSrv(ID3D11Device* dev, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* d, ID3D11ShaderResourceView** o) {
    PatchContextOf(dev);
    return g_createSrv(dev, r, d, o);
}
HRESULT STDMETHODCALLTYPE HookCreateRtv(ID3D11Device* dev, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* d, ID3D11RenderTargetView** o) {
    PatchContextOf(dev);
    return g_createRtv(dev, r, d, o);
}
HRESULT STDMETHODCALLTYPE HookOpen1(ID3D11Device* dev, HANDLE h, REFIID iid, void** out) {
    PatchContextOf(dev);
    return g_open1(dev, h, iid, out);
}
HRESULT STDMETHODCALLTYPE HookOpenByName(ID3D11Device* dev, LPCWSTR name, DWORD access, REFIID iid, void** out) {
    PatchContextOf(dev);
    return g_openByName(dev, name, access, iid, out);
}

// The context table slots any copy of this DLL may change (46 to 67 only while tracing, 41 and 58 only in copies built
// to investigate a new SteamVR). They're left out of the
// comparison, since an older copy may already have changed them, and the comparison covers all of them, so a match is
// known to be long enough to patch safely.
bool IsHookedSlot(size_t i) { return i == 7 || i == 8 || i == 14 || i == 15 || i == 16 || i == 25 || i == 46 || i == 47 || i == 57 || i == 67 || i == 41 || i == 58; }
constexpr size_t kTableCompare = 70;

// The tables looked for: this DLL's own immediate and deferred context's.
struct ReferenceTables {
    void** own[2];                    // where they are: skipped, like the copies below
    void* copy[2][kTableCompare];
    uintptr_t d3dStart, d3dEnd;       // d3d11.dll in memory
};

// Direct3D changes some entries of a context's table while it runs, to other functions of its own (draws, dispatches and
// copies: 19 of these 70 in the Index's compositor, none of the ones hooked here). So some may differ, as long as they
// still lead into d3d11.dll. An immediate and a deferred context's tables differ in 61.
constexpr int kMayDiffer = 30;
bool SameTable(void* const* p, void* const* reference, const ReferenceTables& t) {
    int differ = 0;
    for (size_t k = 1; k < kTableCompare; ++k) {
        if (IsHookedSlot(k) || p[k] == reference[k]) continue;
        const auto at = reinterpret_cast<uintptr_t>(p[k]);
        if (at < t.d3dStart || at >= t.d3dEnd || ++differ > kMayDiffer) return false;
    }
    return true;
}

struct FoundTable {
    void** table;
    bool deferred;
};

// Looks for context tables in one block of memory. No C++ objects here, so a block freed mid-scan can be caught. The
// references themselves are skipped: a copy of a table isn't one, and patching past its end would corrupt the stack.
size_t ScanRegion(const uint8_t* start, size_t size, const ReferenceTables& t, FoundTable* found, size_t maxFound) {
    size_t count = 0;
    __try {
        const auto* p = reinterpret_cast<void* const*>(start);
        const size_t n = size / sizeof(void*);
        for (size_t i = 0; i + kTableCompare <= n && count < maxFound; ++i) {
            for (int d = 0; d < 2; ++d) {
                if (!t.own[d] || p[i] != t.copy[d][0] || p + i == t.own[0] || p + i == t.own[1] || p + i == t.copy[0] || p + i == t.copy[1]) continue;
                if (!SameTable(p + i, t.copy[d], t)) continue;
                found[count++] = {const_cast<void**>(p + i), d == 1};
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}

// A game started before this DLL loaded has had its images opened already, and while it runs the compositor makes
// no device calls, only context calls. So the compositor's contexts are found by their function tables, which are
// per-object copies holding the same functions as this DLL's own contexts' tables.
int FindAndPatchContexts(void** ownTable, void** ownDeferredTable) {
    ReferenceTables t{};
    t.own[0] = ownTable;
    t.own[1] = ownDeferredTable;
    for (int d = 0; d < 2; ++d)
        if (t.own[d]) std::memcpy(t.copy[d], t.own[d], sizeof(t.copy[d]));
    const auto d3d = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"d3d11.dll"));
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(d3d + reinterpret_cast<const IMAGE_DOS_HEADER*>(d3d)->e_lfanew);
    t.d3dStart = d3d;
    t.d3dEnd = d3d + headers->OptionalHeader.SizeOfImage;
    constexpr size_t kMost = 16;
    FoundTable found[kMost] = {};
    size_t total = 0;
    MEMORY_BASIC_INFORMATION mi{};
    for (uint8_t* at = nullptr; total < kMost && VirtualQuery(at, &mi, sizeof(mi)) == sizeof(mi); at = static_cast<uint8_t*>(mi.BaseAddress) + mi.RegionSize) {
        const DWORD readable = PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_READ;
        if (mi.State != MEM_COMMIT || mi.Type != MEM_PRIVATE || !(mi.Protect & readable) || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) continue;
        total += ScanRegion(static_cast<const uint8_t*>(mi.BaseAddress), mi.RegionSize, t, found + total, kMost - total);
    }
    for (size_t i = 0; i < total; ++i) PatchContextTable(found[i].table, found[i].deferred);
    return static_cast<int>(total);
}

// The log goes in %LOCALAPPDATA%\PukeFreeSpectator with the other logs: an installed copy of this DLL sits in Program
// Files, where SteamVR can't write. Set here rather than in DllMain, where shell functions aren't safe to call. If
// that folder can't be had, the log goes beside the DLL as before.
void SetUpLog(const std::wstring& besideDll) {
    const std::wstring dir = pox::DataDir();
    g_logPath = dir.empty() ? besideDll : dir + L"\\pox_compositor.log";
    // Start over past 1 MB, keeping the previous one.
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > 1024 * 1024))
        MoveFileExW(g_logPath.c_str(), (g_logPath.substr(0, g_logPath.size() - 4) + L".old.log").c_str(), MOVEFILE_REPLACE_EXISTING);
}

DWORD WINAPI Install(void*) {
    SetUpLog(g_logPath);
    ClaimNewest();
    // A file named pox_compositor_trace.txt beside the log turns on a record of the first events, for diagnosing a game.
    const std::wstring trace = g_logPath.substr(0, g_logPath.find_last_of(L"\\/")) + L"\\pox_compositor_trace.txt";
    if (GetFileAttributesW(trace.c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_seqLeft = 400;
        // "binds" in the file traces where game images are bound instead of every buffer write.
        char text[64] = {};
        FILE* f = nullptr;
        if (_wfopen_s(&f, trace.c_str(), L"r") == 0 && f) {
            fread(text, 1, sizeof(text) - 1, f);
            fclose(f);
        }
        g_traceBinds = strstr(text, "binds") != nullptr;
    }
    ComPtr<ID3D11Device> dev;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr))) {
        Log("could not create a device");
        return 1;
    }
    ComPtr<ID3D11Device1> dev1;
    g_ownDevice = dev.Get();
    // Device vtables live in d3d11.dll and are shared, so this reaches the compositor's device. A game started before
    // this DLL loaded has already had its images opened, so frequent calls are hooked too, not just the opening ones.
    void** table = *reinterpret_cast<void***>(dev.Get());
    bool ok = Patch(table, 40, reinterpret_cast<void*>(HookGetCtx), &g_getCtx) && Patch(table, 28, reinterpret_cast<void*>(HookOpen), &g_open) &&
              Patch(table, 3, reinterpret_cast<void*>(HookCreateBuffer), &g_createBuffer) &&
              Patch(table, 27, reinterpret_cast<void*>(HookCreateDeferred), &g_createDeferred) &&
              Patch(table, 5, reinterpret_cast<void*>(HookCreateTex2D), &g_createTex2D) &&
              Patch(table, 7, reinterpret_cast<void*>(HookCreateSrv), &g_createSrv) && Patch(table, 9, reinterpret_cast<void*>(HookCreateRtv), &g_createRtv);
    if (SUCCEEDED(dev.As(&dev1)))  // same table, extended
        ok = ok && Patch(table, 48, reinterpret_cast<void*>(HookOpen1), &g_open1) && Patch(table, 49, reinterpret_cast<void*>(HookOpenByName), &g_openByName);
    Log("pox_compositor loaded in pid %lu; device hooks: %d", GetCurrentProcessId(), ok ? 1 : 0);
    dev1.Reset();
    ID3D11DeviceContext* own = nullptr;
    g_getCtx(dev.Get(), &own);
    void** ownTable = own ? *reinterpret_cast<void***>(own) : nullptr;
    if (own) own->Release();
    ID3D11DeviceContext* ownDeferred = nullptr;  // kept alive as well
    dev->CreateDeferredContext(0, &ownDeferred);
    void** ownDeferredTable = ownDeferred ? *reinterpret_cast<void***>(ownDeferred) : nullptr;
    dev.Detach();  // kept alive so its pointer, and its context's table, can't be reused by a compositor device
    // Look again a few times while nothing is hooked, for a compositor still starting up.
    for (int attempt = 0; ownTable && attempt < 6 && !g_contextTable; ++attempt) {
        if (attempt) Sleep(2000u << attempt);
        const int found = FindAndPatchContexts(ownTable, ownDeferredTable);
        Log("context search %d: %d found", attempt + 1, found);
    }
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HMODULE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(module, path, MAX_PATH);
        g_logPath = path;
        g_logPath = g_logPath.substr(0, g_logPath.find_last_of(L"\\/")) + L"\\pox_compositor.log";
        HANDLE t = CreateThread(nullptr, 0, Install, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
