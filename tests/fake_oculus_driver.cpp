// Stands in for SteamVR's oculus driver (built as driver_oculus.dll): keeps its pointers to LibOVR's ovr_EndFrame and
// ovr_SubmitFrame2 in writable data, as the real one does, and submits a game layer (layer 0) and an overlay layer
// (layer 1) through them, both ovrLayerEyeFov in the current layout (136-byte header, then chains, viewports, FOV,
// poses). For test_capture_driver.
#include <windows.h>
#include <cmath>
#include <cstring>
#include <initializer_list>
using EndFrameFn = int(__cdecl*)(void*, long long, const void*, const void* const*, unsigned);
static EndFrameFn g_endFrame = nullptr;
static EndFrameFn g_submitFrame2 = nullptr;
static void* g_chains = nullptr;
static int g_overlayChain[2];  // stand-in handles for the overlay layer; never looked up

static HMODULE Ovr() { return GetModuleHandleW(L"VirtualDesktop.LibOVRRT64_1.dll"); }

extern "C" {
__declspec(dllexport) void SetUp() {
    g_endFrame = reinterpret_cast<EndFrameFn>(GetProcAddress(Ovr(), "ovr_EndFrame"));
    g_submitFrame2 = reinterpret_cast<EndFrameFn>(GetProcAddress(Ovr(), "ovr_SubmitFrame2"));
    g_chains = reinterpret_cast<void* (*)()>(GetProcAddress(Ovr(), "FakeCreateChains"))();
}
// Looks the functions up again, as a new LibOVR session would: the pointers no longer lead to the capture driver.
__declspec(dllexport) void RewritePointers() {
    g_endFrame = reinterpret_cast<EndFrameFn>(GetProcAddress(Ovr(), "ovr_EndFrame"));
    g_submitFrame2 = reinterpret_cast<EndFrameFn>(GetProcAddress(Ovr(), "ovr_SubmitFrame2"));
}
// Whether the pointers lead straight to LibOVR (nothing in between).
__declspec(dllexport) bool PointersAreLibOvrs() {
    return g_endFrame == reinterpret_cast<EndFrameFn>(GetProcAddress(Ovr(), "ovr_EndFrame")) &&
           g_submitFrame2 == reinterpret_cast<EndFrameFn>(GetProcAddress(Ovr(), "ovr_SubmitFrame2"));
}
// Commits, then submits a frame with the head turned by `yaw`. `layers`: 2 for a game frame, 1 for SteamVR's own.
// `useSubmit2`: through ovr_SubmitFrame2 instead of ovr_EndFrame.
__declspec(dllexport) int SubmitTestFrame(long long index, float yaw, unsigned layers, bool useSubmit2) {
    reinterpret_cast<void (*)()>(GetProcAddress(Ovr(), "FakeCommit"))();
    static unsigned char game[288], overlay[288];
    std::memset(game, 0, sizeof(game));
    std::memset(overlay, 0, sizeof(overlay));
    for (unsigned char* l : {game, overlay}) *reinterpret_cast<int*>(l) = 1;
    // The fake LibOVR's two chains are adjacent Chain objects of 32 bytes (3 images + index).
    void* chains[2] = {g_chains, static_cast<char*>(g_chains) + 32};
    std::memcpy(game + 136, chains, sizeof(chains));
    void* overlayChains[2] = {&g_overlayChain[0], &g_overlayChain[1]};
    std::memcpy(overlay + 136, overlayChains, sizeof(overlayChains));
    const int vp[8] = {0, 0, 400, 300, 0, 0, 400, 300};
    std::memcpy(game + 152, vp, sizeof(vp));
    const float fov[8] = {1.0f, 0.9f, 1.2f, 0.8f, 1.0f, 0.9f, 0.8f, 1.2f};  // up, down, left, right per eye
    std::memcpy(game + 184, fov, sizeof(fov));
    const float s = sinf(yaw * 0.5f), c = cosf(yaw * 0.5f);
    const float pose[14] = {0, s, 0, c, -0.032f, 1.6f, 0, 0, s, 0, c, 0.032f, 1.6f, 0};
    std::memcpy(game + 216, pose, sizeof(pose));
    const void* list[2] = {layers >= 2 ? game : overlay, overlay};
    return (useSubmit2 ? g_submitFrame2 : g_endFrame)(nullptr, index, nullptr, list, layers);
}
}
