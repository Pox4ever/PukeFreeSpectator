// Layout of the shared memory between the layer (inside the game) and the viewer app.
// x64 only: both sides must agree on this struct.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>

namespace pox {

inline constexpr uint32_t kMagic = 0x31584F50;  // "POX1"
// Version 2 added the second eye. Each version has its own names, so an older layer and a newer viewer simply don't
// see each other instead of misreading the memory.
inline constexpr uint32_t kVersion = 2;
inline constexpr uint32_t kSlots = 4;
inline constexpr uint64_t kViewerTimeoutMs = 2000;
// What a shared fence reads, for good, once a program that had it open was killed rather than closed (Windows sets it so
// nothing waits forever). Every wait on it then returns at once, so the viewer would read each slot before the new
// picture is in it: the picture of kSlots frames ago under the new pose, which looks like no stabilizing at all. The
// producer makes new textures and a new fence when it sees this; until then CaptureReader reads older slots.
inline constexpr uint64_t kFenceStuck = UINT64_MAX;
inline constexpr uint64_t kRemakeIntervalMs = 1000;  // so a fence that gets stuck again at once isn't remade every frame
inline constexpr wchar_t kMappingName[] = L"Local\\PoxVrTools.Capture.v2";
inline constexpr wchar_t kFrameEventName[] = L"Local\\PoxVrTools.Frame.v2";

// One eye's view: the pose the game rendered it with, its FOV and the used part of its texture.
struct EyeView {
    float orientation[4];  // x, y, z, w
    float position[3];
    float tanLeft, tanRight, tanUp, tanDown;  // signed
    float uMax, vMax;
};

struct FrameInfo {
    // The requested eye. These fields match EyeView.
    float orientation[4];  // x, y, z, w of the pose the game rendered this eye with
    float position[3];
    float tanLeft, tanRight, tanUp, tanDown;  // signed
    float uMax, vMax;                         // used area of the texture
    int32_t generation;
    int64_t displayTimeNs;
    uint64_t fenceValue;  // signalled once both eyes' copies are done
    // The other eye, copied in the same frame when the viewer asks for both.
    int32_t hasOther;
    EyeView other;
};

struct SharedHeader {
    uint32_t magic;
    uint32_t version;
    // Written by the viewer.
    volatile LONG requestedEye;       // 0 = left, 1 = right; the main eye
    volatile LONG requestBothEyes;    // nonzero: also copy the other eye
    volatile LONG64 viewerTickMs;     // GetTickCount64; the layer copies nothing while this is stale
    volatile LONG viewerReadingSlot;  // slot + 1 while the viewer copies it, else 0; the layer skips that slot
    // Written by the layer.
    volatile LONG generation;         // changes whenever the shared textures are recreated
    DWORD producerPid;
    LUID adapterLuid;
    uint32_t textureWidth;
    uint32_t textureHeight;
    uint32_t viewDxgiFormat;          // the game's swapchain format, used to read the texture
    volatile LONG64 latestSeq;        // newest published frame; its slot is seq % kSlots
    FrameInfo frames[kSlots];
};

// Says who is publishing: the viewer opens the textures named by this pid and the frame's generation. A producer calls
// this when it creates its textures, and also whenever it publishes after another producer has (several can take turns:
// the capture driver while a game runs, the compositor DLL in between), so the header always matches the newest frame.
// Written before the frame itself.
inline void ClaimHeader(SharedHeader* h, DWORD pid, LUID adapter, uint32_t width, uint32_t height, uint32_t viewFormat, int generation) {
    h->producerPid = pid;
    h->adapterLuid = adapter;
    h->textureWidth = width;
    h->textureHeight = height;
    h->viewDxgiFormat = viewFormat;
    InterlockedExchange(&h->generation, generation);
}
inline bool HeaderIsMine(const SharedHeader* h, DWORD pid, int generation) { return h->producerPid == pid && h->generation == generation; }

// The capture driver holds this event open while it's hooked into SteamVR's oculus driver, so the viewer knows it
// needn't load the compositor DLL. Tests get their own name through POX_CAPTURE_TEST_SUFFIX, like the mapping.
inline std::wstring CaptureDriverActiveName() {
    wchar_t suffix[32] = {};
    GetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", suffix, 32);
    return std::wstring(L"Local\\PoxVrTools.CaptureDriverActive.v2") + suffix;
}
// Tests run the viewer and the sources under their own names (POX_CAPTURE_TEST_SUFFIX); such a viewer stays away from
// the real SteamVR, which may be running a game at the time.
inline bool UnderTest() {
    wchar_t suffix[32] = {};
    return GetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", suffix, 32) > 0;
}
inline bool CaptureDriverActive() {
    HANDLE e = OpenEventW(SYNCHRONIZE, FALSE, CaptureDriverActiveName().c_str());
    if (!e) return false;
    CloseHandle(e);
    return true;
}

inline std::wstring SharedObjectName(DWORD pid, int generation, const wchar_t* suffix) {
    return L"Local\\PoxVrTools." + std::to_wstring(pid) + L"." + std::to_wstring(generation) + L"." + suffix;
}
inline std::wstring SlotName(int slot) { return L"t" + std::to_wstring(slot); }
inline std::wstring OtherSlotName(int slot) { return L"o" + std::to_wstring(slot); }  // the other eye's texture

inline EyeView MainView(const FrameInfo& f) {
    EyeView v{};
    for (int i = 0; i < 4; ++i) v.orientation[i] = f.orientation[i];
    for (int i = 0; i < 3; ++i) v.position[i] = f.position[i];
    v.tanLeft = f.tanLeft;
    v.tanRight = f.tanRight;
    v.tanUp = f.tanUp;
    v.tanDown = f.tanDown;
    v.uMax = f.uMax;
    v.vMax = f.vMax;
    return v;
}

class SharedMapping {
public:
    ~SharedMapping() {
        if (header_) UnmapViewOfFile(const_cast<SharedHeader*>(header_));
        if (mapping_) CloseHandle(mapping_);
        if (event_) CloseHandle(event_);
    }
    // Creates the mapping or attaches to one the other side already made.
    bool Open() {
        // Tests set this so they can't touch a real game's or viewer's memory.
        wchar_t suffix[32] = {};
        GetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", suffix, 32);
        const std::wstring mappingName = std::wstring(kMappingName) + suffix;
        const std::wstring eventName = std::wstring(kFrameEventName) + suffix;
        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedHeader), mappingName.c_str());
        if (!mapping_) return false;
        header_ = static_cast<SharedHeader*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedHeader)));
        if (!header_) return false;
        event_ = CreateEventW(nullptr, FALSE, FALSE, eventName.c_str());
        if (!event_) return false;
        if (header_->magic == 0) {
            header_->version = kVersion;
            header_->magic = kMagic;
        }
        return header_->magic == kMagic && header_->version == kVersion;
    }
    SharedHeader* header() const { return header_; }
    HANDLE event() const { return event_; }

private:
    HANDLE mapping_ = nullptr;
    HANDLE event_ = nullptr;
    SharedHeader* header_ = nullptr;
};

}  // namespace pox
