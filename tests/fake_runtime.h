// A minimal stand-in for an OpenXR runtime, so the real layer DLL can run without a headset.
// It hands out caller-made textures as swapchain images and records what the layer forwards.
#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <cstring>
#include <string>
#include <vector>

namespace fake {

struct Runtime {
    std::vector<void*> images;
    bool d3d12 = false;
    uint32_t nextImage = 0;
    int endFrames = 0;
    const XrFrameEndInfo* lastEndInfo = nullptr;
    XrSwapchainUsageFlags lastUsage = 0;
};
inline Runtime rt;

inline const XrInstance kInstance = reinterpret_cast<XrInstance>(uintptr_t{0x1000});
inline const XrSession kSession = reinterpret_cast<XrSession>(uintptr_t{0x2000});
inline const XrSwapchain kSwapchain = reinterpret_cast<XrSwapchain>(uintptr_t{0x3000});

inline XrResult XRAPI_CALL DestroyInstance(XrInstance) { return XR_SUCCESS; }
inline XrResult XRAPI_CALL CreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) { *s = kSession; return XR_SUCCESS; }
inline XrResult XRAPI_CALL DestroySession(XrSession) { return XR_SUCCESS; }
inline XrResult XRAPI_CALL CreateSwapchain(XrSession, const XrSwapchainCreateInfo* i, XrSwapchain* s) {
    rt.lastUsage = i->usageFlags;
    *s = kSwapchain;
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL DestroySwapchain(XrSwapchain) { return XR_SUCCESS; }
inline XrResult XRAPI_CALL EnumerateSwapchainImages(XrSwapchain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images) {
    *count = static_cast<uint32_t>(rt.images.size());
    if (capacity == 0) return XR_SUCCESS;
    for (uint32_t i = 0; i < *count; ++i) {
        if (rt.d3d12) reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture = static_cast<ID3D12Resource*>(rt.images[i]);
        else reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture = static_cast<ID3D11Texture2D*>(rt.images[i]);
    }
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL AcquireSwapchainImage(XrSwapchain, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
    *index = rt.nextImage;
    rt.nextImage = (rt.nextImage + 1) % static_cast<uint32_t>(rt.images.size());
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL ReleaseSwapchainImage(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }
inline XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* info) {
    ++rt.endFrames;
    rt.lastEndInfo = info;
    return XR_SUCCESS;
}

inline XrResult XRAPI_CALL GetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
#define FAKE_FN(n)                                               \
    if (std::strcmp(name, "xr" #n) == 0) {                       \
        *fn = reinterpret_cast<PFN_xrVoidFunction>(n);           \
        return XR_SUCCESS;                                       \
    }
    FAKE_FN(DestroyInstance) FAKE_FN(CreateSession) FAKE_FN(DestroySession) FAKE_FN(CreateSwapchain) FAKE_FN(DestroySwapchain)
    FAKE_FN(EnumerateSwapchainImages) FAKE_FN(AcquireSwapchainImage) FAKE_FN(ReleaseSwapchainImage) FAKE_FN(EndFrame)
#undef FAKE_FN
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}
inline XrResult XRAPI_CALL CreateApiLayerInstance(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*, XrInstance* instance) {
    *instance = kInstance;
    return XR_SUCCESS;
}

// The layer's entry points, resolved the way the OpenXR loader does it.
struct Layer {
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    PFN_xrDestroyInstance destroyInstance = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrDestroySession destroySession = nullptr;
    PFN_xrCreateSwapchain createSwapchain = nullptr;
    PFN_xrDestroySwapchain destroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages enumerate = nullptr;
    PFN_xrAcquireSwapchainImage acquire = nullptr;
    PFN_xrReleaseSwapchainImage release = nullptr;
    PFN_xrEndFrame endFrame = nullptr;
    PFN_xrCreateApiLayerInstance createInstance = nullptr;
};

inline bool LoadLayer(const wchar_t* dllPath, Layer* out) {
    HMODULE dll = LoadLibraryW(dllPath);
    if (!dll) return false;
    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(GetProcAddress(dll, "xrNegotiateLoaderApiLayerInterface"));
    if (!negotiate) return false;
    XrNegotiateLoaderInfo info{};
    info.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    info.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    info.structSize = sizeof(info);
    info.minInterfaceVersion = 1;
    info.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    info.minApiVersion = XR_API_VERSION_1_0;
    info.maxApiVersion = XR_CURRENT_API_VERSION;
    XrNegotiateApiLayerRequest req{};
    req.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST;
    req.structVersion = XR_API_LAYER_INFO_STRUCT_VERSION;
    req.structSize = sizeof(req);
    if (XR_FAILED(negotiate(&info, "XR_APILAYER_POX_stabilizer", &req))) return false;
    out->gipa = req.getInstanceProcAddr;
    out->createInstance = req.createApiLayerInstance;
    return true;
}

inline bool CreateLayerInstance(Layer& l) {
    XrApiLayerNextInfo next{};
    next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
    next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
    next.structSize = sizeof(next);
    strcpy_s(next.layerName, "XR_APILAYER_POX_stabilizer");
    next.nextGetInstanceProcAddr = GetInstanceProcAddr;
    next.nextCreateApiLayerInstance = CreateApiLayerInstance;
    XrApiLayerCreateInfo create{};
    create.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
    create.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
    create.structSize = sizeof(create);
    create.nextInfo = &next;
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(info.applicationInfo.applicationName, "pox test");
    XrInstance instance = XR_NULL_HANDLE;
    if (XR_FAILED(l.createInstance(&info, &create, &instance))) return false;
    auto get = [&](const char* n, auto& fn) {
        PFN_xrVoidFunction f = nullptr;
        l.gipa(instance, n, &f);
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(f);
    };
    get("xrDestroyInstance", l.destroyInstance);
    get("xrCreateSession", l.createSession);
    get("xrDestroySession", l.destroySession);
    get("xrCreateSwapchain", l.createSwapchain);
    get("xrDestroySwapchain", l.destroySwapchain);
    get("xrEnumerateSwapchainImages", l.enumerate);
    get("xrAcquireSwapchainImage", l.acquire);
    get("xrReleaseSwapchainImage", l.release);
    get("xrEndFrame", l.endFrame);
    return true;
}

}  // namespace fake
