// Minimal D3D11 OpenXR application that loads the RinCast runtime directly
// (no loader) and renders an animated test pattern. Used to validate
// game -> RinCast XR -> LibOVR backend -> VR bridge -> streamer.
//
//   xr-smoke <path\to\rincast-openxr.dll> [seconds]
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <d3d11.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <vector>

#include "openxr/openxr.h"
#include "openxr/openxr_loader_negotiation.h"
#include "openxr/openxr_platform.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

#define CHECK(x)                                                         \
    do {                                                                 \
        XrResult r_ = (x);                                               \
        if (XR_FAILED(r_)) {                                             \
            std::printf("%s failed: %d (line %d)\n", #x, int(r_), __LINE__); \
            return 1;                                                    \
        }                                                                \
    } while (0)

PFN_xrGetInstanceProcAddr gipa = nullptr;
template <typename T>
T Fn(XrInstance instance, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    gipa(instance, name, &f);
    return reinterpret_cast<T>(f);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: xr-smoke <rincast-openxr.dll> [seconds]\n");
        return 1;
    }
    const int seconds = argc > 2 ? std::atoi(argv[2]) : 5;
    HMODULE rt = LoadLibraryA(argv[1]);
    if (!rt) {
        std::printf("LoadLibrary failed (%lu)\n", GetLastError());
        return 1;
    }
    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
        GetProcAddress(rt, "xrNegotiateLoaderRuntimeInterface"));
    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo), 1, XR_CURRENT_LOADER_RUNTIME_VERSION,
                             XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
    XrNegotiateRuntimeRequest rr{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION,
                                 sizeof(XrNegotiateRuntimeRequest)};
    CHECK(negotiate(&li, &rr));
    gipa = rr.getInstanceProcAddr;

    auto xrCreateInstance = Fn<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");
    const char* exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ici.applicationInfo.applicationName, "RinCast XR smoke test");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 1;
    ici.enabledExtensionNames = exts;
    XrInstance instance;
    CHECK(xrCreateInstance(&ici, &instance));

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    Fn<PFN_xrGetInstanceProperties>(instance, "xrGetInstanceProperties")(instance, &ip);
    std::printf("Runtime: %s\n", ip.runtimeName);

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId system;
    CHECK(Fn<PFN_xrGetSystem>(instance, "xrGetSystem")(instance, &sgi, &system));
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    Fn<PFN_xrGetSystemProperties>(instance, "xrGetSystemProperties")(instance, system, &sp);
    std::printf("System: %s\n", sp.systemName);

    XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    CHECK(Fn<PFN_xrGetD3D11GraphicsRequirementsKHR>(instance, "xrGetD3D11GraphicsRequirementsKHR")(instance, system, &req));
    ComPtr<IDXGIFactory4> factory;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    factory->EnumAdapterByLuid(req.adapterLuid, IID_PPV_ARGS(&adapter));
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                      nullptr, &ctx);

    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = system;
    XrSession session;
    CHECK(Fn<PFN_xrCreateSession>(instance, "xrCreateSession")(instance, &sci, &session));

    XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1;
    XrSpace space;
    CHECK(Fn<PFN_xrCreateReferenceSpace>(instance, "xrCreateReferenceSpace")(session, &rsci, &space));

    uint32_t viewCount = 0;
    auto enumViews = Fn<PFN_xrEnumerateViewConfigurationViews>(instance, "xrEnumerateViewConfigurationViews");
    enumViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr);
    std::vector<XrViewConfigurationView> views(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    enumViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount, &viewCount, views.data());
    std::printf("Views: %u x %ux%u\n", viewCount, views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight);

    struct Eye {
        XrSwapchain swapchain;
        std::vector<XrSwapchainImageD3D11KHR> images;
        std::vector<ComPtr<ID3D11RenderTargetView>> rtvs;
    };
    std::vector<Eye> eyes(viewCount);
    for (uint32_t i = 0; i < viewCount; i++) {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        sc.sampleCount = 1;
        sc.width = views[i].recommendedImageRectWidth;
        sc.height = views[i].recommendedImageRectHeight;
        sc.faceCount = sc.arraySize = sc.mipCount = 1;
        CHECK(Fn<PFN_xrCreateSwapchain>(instance, "xrCreateSwapchain")(session, &sc, &eyes[i].swapchain));
        uint32_t n = 0;
        auto enumImages = Fn<PFN_xrEnumerateSwapchainImages>(instance, "xrEnumerateSwapchainImages");
        enumImages(eyes[i].swapchain, 0, &n, nullptr);
        eyes[i].images.resize(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        enumImages(eyes[i].swapchain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(eyes[i].images.data()));
        for (auto& img : eyes[i].images) {
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11RenderTargetView> rtv;
            device->CreateRenderTargetView(img.texture, &rd, &rtv);
            eyes[i].rtvs.push_back(rtv);
        }
    }

    auto pollEvent = Fn<PFN_xrPollEvent>(instance, "xrPollEvent");
    auto waitFrame = Fn<PFN_xrWaitFrame>(instance, "xrWaitFrame");
    auto beginFrame = Fn<PFN_xrBeginFrame>(instance, "xrBeginFrame");
    auto endFrame = Fn<PFN_xrEndFrame>(instance, "xrEndFrame");
    auto locateViews = Fn<PFN_xrLocateViews>(instance, "xrLocateViews");
    auto acquire = Fn<PFN_xrAcquireSwapchainImage>(instance, "xrAcquireSwapchainImage");
    auto wait = Fn<PFN_xrWaitSwapchainImage>(instance, "xrWaitSwapchainImage");
    auto release = Fn<PFN_xrReleaseSwapchainImage>(instance, "xrReleaseSwapchainImage");

    bool running = false;
    int frames = 0;
    const ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < ULONGLONG(seconds) * 1000) {
        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        while (pollEvent(instance, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
                std::printf("Session state: %d\n", int(sc->state));
                if (sc->state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    CHECK(Fn<PFN_xrBeginSession>(instance, "xrBeginSession")(session, &bi));
                    running = true;
                }
            }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (!running) {
            Sleep(10);
            continue;
        }
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        CHECK(waitFrame(session, nullptr, &fs));
        CHECK(beginFrame(session, nullptr));
        XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = fs.predictedDisplayTime;
        vli.space = space;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        std::vector<XrView> xrViews(viewCount, {XR_TYPE_VIEW});
        uint32_t located = 0;
        locateViews(session, &vli, &vs, viewCount, &located, xrViews.data());

        std::vector<XrCompositionLayerProjectionView> pv(viewCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
        const float t = (GetTickCount64() - start) / 1000.f;
        for (uint32_t i = 0; i < viewCount; i++) {
            uint32_t index;
            acquire(eyes[i].swapchain, nullptr, &index);
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wi.timeout = XR_INFINITE_DURATION;
            wait(eyes[i].swapchain, &wi);
            const float color[4] = {0.5f + 0.5f * std::sin(t * 2), i ? 0.8f : 0.2f, 0.5f + 0.5f * std::cos(t), 1};
            ctx->ClearRenderTargetView(eyes[i].rtvs[index].Get(), color);
            release(eyes[i].swapchain, nullptr);
            pv[i].pose = xrViews[i].pose;
            pv[i].fov = xrViews[i].fov;
            pv[i].subImage.swapchain = eyes[i].swapchain;
            pv[i].subImage.imageRect.extent = {int32_t(views[i].recommendedImageRectWidth),
                                               int32_t(views[i].recommendedImageRectHeight)};
        }
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = space;
        layer.viewCount = viewCount;
        layer.views = pv.data();
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
        XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
        fei.displayTime = fs.predictedDisplayTime;
        fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fei.layerCount = fs.shouldRender ? 1 : 0;
        fei.layers = layers;
        CHECK(endFrame(session, &fei));
        frames++;
    }
    std::printf("Submitted %d frames (%.1f fps)\n", frames, frames / float(seconds));
    Fn<PFN_xrDestroySession>(instance, "xrDestroySession")(session);
    Fn<PFN_xrDestroyInstance>(instance, "xrDestroyInstance")(instance);
    return frames > 0 ? 0 : 1;
}
