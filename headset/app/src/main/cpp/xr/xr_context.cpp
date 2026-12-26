#include "xr_context.h"

#ifdef __ANDROID__
#include <android_native_app_glue.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <ctime>
#include <unistd.h>

#include "rc/platform.h"
#ifdef XR_USE_GRAPHICS_API_VULKAN
#include "../gfx/vk/vkgl.h"
#endif

#define XR_CHECK(call)                                                                   \
    do {                                                                                 \
        const XrResult r_ = (call);                                                      \
        if (XR_FAILED(r_)) {                                                             \
            RC_LOGE("%s failed: %s (%s:%d)", #call, XrResultString(r_), __FILE__, __LINE__); \
            return false;                                                                \
        }                                                                                \
    } while (0)

namespace rv {

namespace {

// How hot the headset is, as Android rates it: "none", "light", "moderate", "severe"...;
// "unknown" before Android 11 or without the thermal service. Meta's first answer to heat is
// lowering a refresh rate above 72 Hz to 72.
const char* ThermalStatus() {
#ifdef __ANDROID__
    using Acquire = void* (*)();
    using Status = int (*)(void*);
    static void* lib = dlopen("libandroid.so", RTLD_NOW);
    static auto acquire = lib ? reinterpret_cast<Acquire>(dlsym(lib, "AThermal_acquireManager")) : nullptr;
    static auto status = lib ? reinterpret_cast<Status>(dlsym(lib, "AThermal_getCurrentThermalStatus")) : nullptr;
    static void* manager = acquire ? acquire() : nullptr;
    if (!manager || !status) return "unknown";
    static const char* const kNames[] = {"none", "light", "moderate", "severe", "critical", "emergency", "shutdown"};
    const int s = status(manager);
    return s >= 0 && s < int(std::size(kNames)) ? kNames[s] : "unknown";
#else
    return "unknown";
#endif
}

// A developer setting (adb, SideQuest, Meta Quest Developer Hub) that sets the display's
// rate whatever an app asks for. Empty when not set.
std::string RefreshRateOverride() {
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = {};
    __system_property_get("debug.oculus.refreshRate", value);
    return value;
#else
    return {};
#endif
}

// A switch for trying something out: "1" in a system property (adb shell setprop) on Android,
// in an environment variable on Linux.
[[maybe_unused]] bool DebugSwitch(const char* property, const char* variable) {
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = {};
    __system_property_get(property, value);
    return value[0] == '1';
#else
    const char* value = std::getenv(variable);
    return value && value[0] == '1';
#endif
}

// Vulkan's raw sRGB writes (see CreateSession).
[[maybe_unused]] bool RawSrgbAskedFor() { return DebugSwitch("debug.rincast.vulkan_raw_srgb", "RINCAST_VULKAN_RAW_SRGB"); }

}  // namespace

const char* XrResultString(XrResult r) {
    switch (r) {
        case XR_SUCCESS: return "XR_SUCCESS";
        case XR_ERROR_RUNTIME_FAILURE: return "XR_ERROR_RUNTIME_FAILURE";
        case XR_ERROR_EXTENSION_NOT_PRESENT: return "XR_ERROR_EXTENSION_NOT_PRESENT";
        case XR_ERROR_FORM_FACTOR_UNAVAILABLE: return "XR_ERROR_FORM_FACTOR_UNAVAILABLE";
        case XR_ERROR_SESSION_NOT_RUNNING: return "XR_ERROR_SESSION_NOT_RUNNING";
        case XR_ERROR_VALIDATION_FAILURE: return "XR_ERROR_VALIDATION_FAILURE";
        case XR_ERROR_GRAPHICS_DEVICE_INVALID: return "XR_ERROR_GRAPHICS_DEVICE_INVALID";
        case XR_ERROR_CALL_ORDER_INVALID: return "XR_ERROR_CALL_ORDER_INVALID";
        case XR_ERROR_INSUFFICIENT_RESOURCES_PASSTHROUGH_FB: return "XR_ERROR_INSUFFICIENT_RESOURCES_PASSTHROUGH_FB";
        case XR_ERROR_UNEXPECTED_STATE_PASSTHROUGH_FB: return "XR_ERROR_UNEXPECTED_STATE_PASSTHROUGH_FB";
        case XR_ERROR_NOT_PERMITTED_PASSTHROUGH_FB: return "XR_ERROR_NOT_PERMITTED_PASSTHROUGH_FB";
        case XR_ERROR_FEATURE_UNSUPPORTED: return "XR_ERROR_FEATURE_UNSUPPORTED";
        case XR_ERROR_LIMIT_REACHED: return "XR_ERROR_LIMIT_REACHED";
        case XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED: return "XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED";
        case XR_SESSION_LOSS_PENDING: return "XR_SESSION_LOSS_PENDING";
        default: {
            static thread_local char buf[32];
            snprintf(buf, sizeof(buf), "XrResult(%d)", int(r));
            return buf;
        }
    }
}

template <typename T>
static T GetProc(XrInstance instance, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    xrGetInstanceProcAddr(instance, name, &f);
    return reinterpret_cast<T>(f);
}

bool XrContext::HasExtension(const char* name) const {
    return std::find(m_extensions.begin(), m_extensions.end(), name) != m_extensions.end();
}

bool XrContext::InitEgl() {
    m_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(m_display, nullptr, nullptr);
    const EGLint attribs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_SAMPLES, 0,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLint count = 0;
    if (!eglChooseConfig(m_display, attribs, &m_config, 1, &count) || count == 0) {
        RC_LOGE("eglChooseConfig failed");
        return false;
    }
    const EGLint ctxAttribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
    m_context = eglCreateContext(m_display, m_config, EGL_NO_CONTEXT, ctxAttribs);
    if (m_context == EGL_NO_CONTEXT) {
        RC_LOGE("eglCreateContext failed");
        return false;
    }
    const EGLint pbAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    m_surface = eglCreatePbufferSurface(m_display, m_config, pbAttribs);
    if (!eglMakeCurrent(m_display, m_surface, m_surface, m_context)) {
        RC_LOGE("eglMakeCurrent failed");
        return false;
    }
    RC_LOGI("GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    return true;
}

bool XrContext::CreateInstance(android_app* app, const std::vector<const char*>& extra, bool vulkan) {
    if (!xrloader::Load()) return false;
    m_extensions.clear();
#ifdef __ANDROID__
    auto initLoader = GetProc<PFN_xrInitializeLoaderKHR>(XR_NULL_HANDLE, "xrInitializeLoaderKHR");
    if (initLoader) {
        XrLoaderInitInfoAndroidKHR info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
        info.applicationVM = app->activity->vm;
        info.applicationContext = app->activity->clazz;
        initLoader(reinterpret_cast<XrLoaderInitInfoBaseHeaderKHR*>(&info));
    }
#endif

    uint32_t count = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    std::vector<XrExtensionProperties> props(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, props.data());

    m_runtimeHasVulkan = false;
#ifdef XR_USE_GRAPHICS_API_VULKAN
    for (const auto& p : props)
        m_runtimeHasVulkan |= !strcmp(p.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) ||
                              !strcmp(p.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
#endif
    // One graphics API per instance: the runtime is told which by the extension that is on.
    std::vector<const char*> all;
    if (vulkan) {
#ifdef XR_USE_GRAPHICS_API_VULKAN
        all = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
#endif
    } else {
        all = {XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
#ifndef __ANDROID__
               XR_KHR_OPENGL_ENABLE_EXTENSION_NAME, XR_MNDX_EGL_ENABLE_EXTENSION_NAME,
#endif
        };
    }
    const char* wanted[] = {
#ifdef __ANDROID__
                            XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
                            XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME,
#endif
                            XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME,
                            XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME,
                            XR_FB_PASSTHROUGH_EXTENSION_NAME,
                            XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME,
                            XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME,
                            XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME,
                            XR_FB_SWAPCHAIN_UPDATE_STATE_OPENGL_ES_EXTENSION_NAME,
                            XR_FB_COMPOSITION_LAYER_ALPHA_BLEND_EXTENSION_NAME,
                            XR_EXT_HAND_TRACKING_EXTENSION_NAME,
                            XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME,
                            XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME,
                            XR_FB_TRIANGLE_MESH_EXTENSION_NAME,
                            XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME,
                            XR_META_DETACHED_CONTROLLERS_EXTENSION_NAME,
                            XR_EXT_LOCAL_FLOOR_EXTENSION_NAME,
                            XR_FB_COLOR_SPACE_EXTENSION_NAME,
                            XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME};
    all.insert(all.end(), std::begin(wanted), std::end(wanted));
    all.insert(all.end(), extra.begin(), extra.end());
    std::vector<const char*> enabled;
    for (const char* w : all) {
        if (HasExtension(w)) continue;  // named twice
        for (const auto& p : props) {
            if (strcmp(p.extensionName, w) == 0) {
                enabled.push_back(w);
                m_extensions.push_back(w);
                break;
            }
        }
    }
#ifndef __ANDROID__
    {
        std::string all;
        for (const auto& p : props) all += std::string(" ") + p.extensionName;
        RC_LOGI("Runtime extensions:%s", all.c_str());
    }
#endif
    if (vulkan) {
#ifdef XR_USE_GRAPHICS_API_VULKAN
        if (!HasExtension(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) && !HasExtension(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME)) {
            RC_LOGW("Runtime lacks XR_KHR_vulkan_enable2 and XR_KHR_vulkan_enable: no Vulkan");
            return false;
        }
        // The newer of the two only, where the runtime has both (the older one instead with
        // debug.rincast.vulkan_enable1 / RINCAST_VULKAN_ENABLE1, to try that way on a runtime
        // that has both).
        const bool both = HasExtension(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) && HasExtension(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
        if (HasExtension(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME)) {
            const char* unused = both && DebugSwitch("debug.rincast.vulkan_enable1", "RINCAST_VULKAN_ENABLE1") ? XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME
                                                                                                                 : XR_KHR_VULKAN_ENABLE_EXTENSION_NAME;
            std::erase_if(enabled, [&](const char* e) { return !strcmp(e, unused); });
            std::erase_if(m_extensions, [&](const std::string& e) { return e == unused; });
        }
        RC_LOGI("Graphics: Vulkan through %s", HasExtension(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) ? "XR_KHR_vulkan_enable2" : "XR_KHR_vulkan_enable");
#else
        return false;
#endif
    } else {
#ifdef __ANDROID__
        if (!HasExtension(XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME)) {
            RC_LOGW("Runtime lacks XR_KHR_opengl_es_enable: no OpenGL ES");
            return false;
        }
        RC_LOGI("Graphics: OpenGL ES through XR_KHR_opengl_es_enable");
#else
        // An EGL context reaches the runtime through XR_MNDX_egl_enable; if the runtime has no
        // GL ES extension, the same context goes under XR_KHR_opengl_enable.
        if (!HasExtension(XR_MNDX_EGL_ENABLE_EXTENSION_NAME)) {
            RC_LOGW("Runtime lacks XR_MNDX_egl_enable: it can't take an EGL context, so no OpenGL ES");
            return false;
        }
        m_glNotEs = !HasExtension(XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME);
        if (m_glNotEs && !HasExtension(XR_KHR_OPENGL_ENABLE_EXTENSION_NAME)) {
            RC_LOGW("Runtime has neither XR_KHR_opengl_es_enable nor XR_KHR_opengl_enable: no OpenGL ES");
            return false;
        }
        const char* unused = m_glNotEs ? XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME : XR_KHR_OPENGL_ENABLE_EXTENSION_NAME;
        std::erase_if(enabled, [&](const char* e) { return !strcmp(e, unused); });
        std::erase_if(m_extensions, [&](const std::string& e) { return e == unused; });
        RC_LOGI("Graphics: OpenGL ES context through XR_MNDX_egl_enable, as %s",
                m_glNotEs ? "XR_KHR_opengl_enable (the runtime has no GL ES extension)" : "XR_KHR_opengl_es_enable");
#endif
    }
    m_cylinder = HasExtension(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    m_layerSettings = HasExtension(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    m_handTracking = HasExtension(XR_EXT_HAND_TRACKING_EXTENSION_NAME);

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
#ifdef __ANDROID__
    XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android.applicationVM = app->activity->vm;
    android.applicationActivity = app->activity->clazz;
    ci.next = &android;
#else
    (void)app;
#endif
    strcpy(ci.applicationInfo.applicationName, "RinCast");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "RinCast");
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    ci.enabledExtensionCount = uint32_t(enabled.size());
    ci.enabledExtensionNames = enabled.data();
    XR_CHECK(xrCreateInstance(&ci, &m_instance));
    if (!xrloader::LoadInstance(m_instance)) return false;
    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(m_instance, &ip))) m_runtimeName = ip.runtimeName;
    RC_LOGI("OpenXR runtime: %s", m_runtimeName.c_str());

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(m_instance, &sgi, &m_system));

    if (HasExtension(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME)) {
        m_fromTimespec = GetProc<PFN_xrConvertTimespecTimeToTimeKHR>(m_instance, "xrConvertTimespecTimeToTimeKHR");
        m_toTimespec = GetProc<PFN_xrConvertTimeToTimespecTimeKHR>(m_instance, "xrConvertTimeToTimespecTimeKHR");
    }
    RC_LOGI("OpenXR instance created with %zu extensions", enabled.size());
    return true;
}

bool XrContext::CreateSession(bool preferStage) {
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.systemId = m_system;
#ifdef XR_USE_GRAPHICS_API_VULKAN
    XrGraphicsBindingVulkanKHR vulkanBinding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    vulkanBinding.instance = m_vkInstance;
    vulkanBinding.physicalDevice = m_vkPhysicalDevice;
    vulkanBinding.device = m_vkDevice;
    vulkanBinding.queueFamilyIndex = m_vkQueueFamily;
    vulkanBinding.queueIndex = 0;
#endif
#ifdef __ANDROID__
    XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    if (!m_vulkan) {
        auto getReqs = GetProc<PFN_xrGetOpenGLESGraphicsRequirementsKHR>(m_instance, "xrGetOpenGLESGraphicsRequirementsKHR");
        XrGraphicsRequirementsOpenGLESKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
        XR_CHECK(getReqs(m_instance, m_system, &reqs));
        binding.display = m_display;
        binding.config = m_config;
        binding.context = m_context;
    }
#else
    // The runtime insists on being asked for its graphics requirements first.
    if (m_vulkan) {
    } else if (m_glNotEs) {
        auto getReqs = GetProc<PFN_xrGetOpenGLGraphicsRequirementsKHR>(m_instance, "xrGetOpenGLGraphicsRequirementsKHR");
        XrGraphicsRequirementsOpenGLKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
        XR_CHECK(getReqs(m_instance, m_system, &reqs));
    } else {
        auto getReqs = GetProc<PFN_xrGetOpenGLESGraphicsRequirementsKHR>(m_instance, "xrGetOpenGLESGraphicsRequirementsKHR");
        XrGraphicsRequirementsOpenGLESKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
        XR_CHECK(getReqs(m_instance, m_system, &reqs));
    }
    XrGraphicsBindingEGLMNDX binding{XR_TYPE_GRAPHICS_BINDING_EGL_MNDX};
    binding.getProcAddress = reinterpret_cast<PFN_xrEglGetProcAddressMNDX>(eglGetProcAddress);
    binding.display = m_display;
    binding.config = m_config;
    binding.context = m_context;
#endif
    sci.next = &binding;
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan) sci.next = &vulkanBinding;
#endif
    XR_CHECK(xrCreateSession(m_instance, &sci, &m_session));
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan) {
        // The formats the runtime's swapchains come in (SwapchainFormat picks from them).
        auto enumerate = GetProc<PFN_xrEnumerateSwapchainFormats>(m_instance, "xrEnumerateSwapchainFormats");
        uint32_t n = 0;
        if (enumerate) enumerate(m_session, 0, &n, nullptr);
        m_swapchainFormats.assign(n, 0);
        if (n) enumerate(m_session, n, &n, m_swapchainFormats.data());
        m_swapchainFormats.resize(n);
        // Video is gamma encoded and the layer images are sRGB: written to as they are, it
        // needs no decoding in the shader for the hardware to encode right back (as
        // GL_EXT_sRGB_write_control does on OpenGL ES, see gfx/scene.cpp). On Vulkan that takes
        // swapchain images that may also be viewed as UNORM. Whether a runtime's images really
        // can be, and what asking for it costs (a Qualcomm GPU stores such images
        // uncompressed), isn't known for any headset yet: off unless asked for, with
        // debug.rincast.vulkan_raw_srgb = 1 (Android) or RINCAST_VULKAN_RAW_SRGB=1 (Linux).
        if (RawSrgbAskedFor()) {
            XrSwapchainCreateInfo probe{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            probe.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
            probe.format = SwapchainFormat(GL_SRGB8_ALPHA8);
            probe.sampleCount = probe.faceCount = probe.arraySize = probe.mipCount = 1;
            probe.width = probe.height = 64;
            XrSwapchain made = XR_NULL_HANDLE;
            m_mutableSwapchains = XR_SUCCEEDED(xrCreateSwapchain(m_session, &probe, &made));
            if (made) xrDestroySwapchain(made);
            RC_LOGI("Vulkan: sRGB layer images written to as they are: %s", m_mutableSwapchains ? "yes" : "the runtime has no such images");
        }
        vkgl::SetSrgbWriteControl(m_mutableSwapchains);
    }
#endif

    m_preferStage = preferStage;
    if (!CreateAppSpace()) return false;
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    rs.poseInReferenceSpace = {};
    rs.poseInReferenceSpace.orientation.w = 1;
    XR_CHECK(xrCreateReferenceSpace(m_session, &rs, &m_viewSpace));

    // Eye swapchains.
    uint32_t viewCount = 0;
    xrEnumerateViewConfigurationViews(m_instance, m_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount,
                                      nullptr);
    std::vector<XrViewConfigurationView> views(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(m_instance, m_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount,
                                      &viewCount, views.data());
    m_recommendedWidth = views[0].recommendedImageRectWidth;
    m_recommendedHeight = views[0].recommendedImageRectHeight;
    // Supersample the UI slightly for crisper text (within runtime limits).
    const int w = int(std::min<float>(views[0].maxImageRectWidth, m_recommendedWidth * 1.2f));
    const int h = int(std::min<float>(views[0].maxImageRectHeight, m_recommendedHeight * 1.2f));
    for (int eye = 0; eye < 2; eye++)
        if (!CreateSwapchain(w, h, GL_SRGB8_ALPHA8, 1, true, m_eyes[eye])) return false;
    RC_LOGI("Eye buffers %dx%d (recommended %ux%u)", w, h, m_recommendedWidth, m_recommendedHeight);

    if (HasExtension(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) {
        auto enumRates = GetProc<PFN_xrEnumerateDisplayRefreshRatesFB>(m_instance, "xrEnumerateDisplayRefreshRatesFB");
        uint32_t rc = 0;
        enumRates(m_session, 0, &rc, nullptr);
        m_refreshRates.resize(rc);
        enumRates(m_session, rc, &rc, m_refreshRates.data());
        m_refreshRates.resize(rc);
        std::string list;
        for (float r : m_refreshRates) list += (list.empty() ? "" : ", ") + std::to_string(int(std::lround(r)));
        if (m_refreshRates.empty()) RC_LOGW("Refresh rates: the headset listed none, so only 72 Hz is offered");
        else RC_LOGI("Refresh rates: %s Hz", list.c_str());
        if (const std::string forced = RefreshRateOverride(); !forced.empty())
            RC_LOGW("Refresh rate: the developer setting debug.oculus.refreshRate = %s sets the display's rate, "
                    "whatever this app asks for", forced.c_str());
    }
    if (m_refreshRates.empty()) m_refreshRates = {72.f};

    if (HasExtension(XR_FB_COLOR_SPACE_EXTENSION_NAME)) {
        // Content is authored in sRGB/Rec.709; let the runtime convert to the panel.
        auto setCs = GetProc<PFN_xrSetColorSpaceFB>(m_instance, "xrSetColorSpaceFB");
        if (setCs) setCs(m_session, XR_COLOR_SPACE_REC709_FB);
    }

    if (HasExtension(XR_FB_PASSTHROUGH_EXTENSION_NAME)) {
        auto create = GetProc<PFN_xrCreatePassthroughFB>(m_instance, "xrCreatePassthroughFB");
        XrPassthroughCreateInfoFB pci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
        if (create && XR_SUCCEEDED(create(m_session, &pci, &m_passthrough))) {
            auto createLayer = GetProc<PFN_xrCreatePassthroughLayerFB>(m_instance, "xrCreatePassthroughLayerFB");
            XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
            lci.passthrough = m_passthrough;
            lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
            if (!createLayer || XR_FAILED(createLayer(m_session, &lci, &m_passthroughLayer))) {
                m_passthroughLayer = XR_NULL_HANDLE;
            }
        } else {
            m_passthrough = XR_NULL_HANDLE;
        }
    }
    if (!m_passthroughLayer) {
        uint32_t n = 0;
        xrEnumerateEnvironmentBlendModes(m_instance, m_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr);
        std::vector<XrEnvironmentBlendMode> modes(n);
        if (n) xrEnumerateEnvironmentBlendModes(m_instance, m_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, n, &n, modes.data());
        m_alphaBlend = std::find(modes.begin(), modes.end(), XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) != modes.end();
        if (m_alphaBlend) RC_LOGI("Passthrough through the alpha-blend environment mode");
    }
    return true;
}

bool XrContext::Init(android_app* app, const std::vector<const char*>& extensions, GraphicsChoice graphics, const std::string& cacheDir) {
    m_cacheDir = cacheDir;
    // What to try, in order. Left to itself: OpenGL ES where the runtime takes it, which is
    // what every headset tested so far runs on; Vulkan where it doesn't, and on SteamVR (the
    // Steam Frame), which is built around Vulkan. As a program started by SteamVR itself
    // (Linux), Vulkan first: SteamVR takes no EGL context there.
    struct Attempt {
        bool vulkan;
        bool unlessSteamVr;  // an OpenGL ES attempt that gives way to Vulkan on SteamVR
    };
    std::vector<Attempt> attempts;
    if (graphics == GraphicsChoice::Vulkan) attempts = {{true, false}, {false, false}};
    else if (graphics == GraphicsChoice::OpenGLES) attempts = {{false, false}, {true, false}};
    else
#ifdef __ANDROID__
        attempts = {{false, true}, {true, false}, {false, false}};
#else
        attempts = {{true, false}, {false, false}};
#endif
    for (size_t i = 0; i < attempts.size(); i++) {
        const Attempt& a = attempts[i];
        bool ok = false;
        if (a.vulkan) {
            ok = CreateInstance(app, extensions, true) && InitVulkan();
        } else {
            ok = InitEgl() && CreateInstance(app, extensions, false);
            if (ok && a.unlessSteamVr && m_runtimeHasVulkan && m_runtimeName.find("SteamVR") != std::string::npos) {
                RC_LOGI("Graphics: the runtime is SteamVR, so Vulkan rather than OpenGL ES");
                ok = false;
            }
        }
        if (ok) {
            m_vulkan = a.vulkan;
            return true;
        }
        ShutdownVulkan();
        DestroyInstance();
        ShutdownEgl();
        if (i + 1 < attempts.size()) RC_LOGW("Graphics: %s didn't start, trying %s", a.vulkan ? "Vulkan" : "OpenGL ES", attempts[i + 1].vulkan ? "Vulkan" : "OpenGL ES");
    }
    return false;
}

void XrContext::DestroyInstance() {
    if (m_instance) xrDestroyInstance(m_instance);
    m_instance = XR_NULL_HANDLE;
    m_system = XR_NULL_SYSTEM_ID;
    m_extensions.clear();
    m_fromTimespec = nullptr;
    m_toTimespec = nullptr;
}

void XrContext::ShutdownEgl() {
    if (m_display == EGL_NO_DISPLAY) return;
    eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (m_surface != EGL_NO_SURFACE) eglDestroySurface(m_display, m_surface);
    if (m_context != EGL_NO_CONTEXT) eglDestroyContext(m_display, m_context);
    eglTerminate(m_display);
    m_display = EGL_NO_DISPLAY;
    m_context = EGL_NO_CONTEXT;
    m_surface = EGL_NO_SURFACE;
}

#ifdef XR_USE_GRAPHICS_API_VULKAN
namespace {

// "a b c" as the runtime lists Vulkan extensions (XR_KHR_vulkan_enable), kept in `storage`.
std::vector<const char*> SplitNames(std::string& storage) {
    std::vector<const char*> names;
    for (size_t i = 0; i < storage.size(); i++) {
        if (storage[i] == ' ') storage[i] = 0;
        else if (i == 0 || storage[i - 1] == 0) names.push_back(&storage[i]);
    }
    return names;
}

}  // namespace

// The Vulkan instance and device are made the way the runtime wants them: by the runtime
// itself from what the app asks for (XR_KHR_vulkan_enable2), or by the app with the extensions
// the runtime names (XR_KHR_vulkan_enable, on runtimes that have only that).
bool XrContext::InitVulkan() {
    const bool two = HasExtension(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
    XrGraphicsRequirementsVulkanKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    if (two) {
        auto get = GetProc<PFN_xrGetVulkanGraphicsRequirements2KHR>(m_instance, "xrGetVulkanGraphicsRequirements2KHR");
        XR_CHECK(get ? get(m_instance, m_system, &reqs) : XR_ERROR_FUNCTION_UNSUPPORTED);
    } else {
        auto get = GetProc<PFN_xrGetVulkanGraphicsRequirementsKHR>(m_instance, "xrGetVulkanGraphicsRequirementsKHR");
        XR_CHECK(get ? get(m_instance, m_system, &reqs) : XR_ERROR_FUNCTION_UNSUPPORTED);
    }
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "RinCast";
    application.pEngineName = "RinCast";
    // Vulkan 1.1 is what gfx/vk needs; newer where the runtime wants no less.
    application.apiVersion = VK_API_VERSION_1_1;
    if (XR_VERSION_MAJOR(reqs.minApiVersionSupported) == 1 && XR_VERSION_MINOR(reqs.minApiVersionSupported) > 1)
        application.apiVersion = VK_MAKE_VERSION(1, XR_VERSION_MINOR(reqs.minApiVersionSupported), 0);
    VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance.pApplicationInfo = &application;
    VkResult vk = VK_SUCCESS;
    std::string instanceNames, deviceNames;
    if (two) {
        auto create = GetProc<PFN_xrCreateVulkanInstanceKHR>(m_instance, "xrCreateVulkanInstanceKHR");
        XrVulkanInstanceCreateInfoKHR info{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
        info.systemId = m_system;
        info.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
        info.vulkanCreateInfo = &instance;
        XR_CHECK(create ? create(m_instance, &info, &m_vkInstance, &vk) : XR_ERROR_FUNCTION_UNSUPPORTED);
    } else {
        auto names = GetProc<PFN_xrGetVulkanInstanceExtensionsKHR>(m_instance, "xrGetVulkanInstanceExtensionsKHR");
        uint32_t n = 0;
        XR_CHECK(names ? names(m_instance, m_system, 0, &n, nullptr) : XR_ERROR_FUNCTION_UNSUPPORTED);
        instanceNames.resize(n);
        XR_CHECK(names(m_instance, m_system, n, &n, instanceNames.data()));
        instanceNames.resize(strlen(instanceNames.c_str()));
        const std::vector<const char*> list = SplitNames(instanceNames);
        instance.enabledExtensionCount = uint32_t(list.size());
        instance.ppEnabledExtensionNames = list.data();
        vk = vkCreateInstance(&instance, nullptr, &m_vkInstance);
    }
    if (vk != VK_SUCCESS || !m_vkInstance) {
        RC_LOGE("Vulkan: no instance (%d)", int(vk));
        return false;
    }
    if (two) {
        auto get = GetProc<PFN_xrGetVulkanGraphicsDevice2KHR>(m_instance, "xrGetVulkanGraphicsDevice2KHR");
        XrVulkanGraphicsDeviceGetInfoKHR info{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
        info.systemId = m_system;
        info.vulkanInstance = m_vkInstance;
        XR_CHECK(get ? get(m_instance, &info, &m_vkPhysicalDevice) : XR_ERROR_FUNCTION_UNSUPPORTED);
    } else {
        auto get = GetProc<PFN_xrGetVulkanGraphicsDeviceKHR>(m_instance, "xrGetVulkanGraphicsDeviceKHR");
        XR_CHECK(get ? get(m_instance, m_system, m_vkInstance, &m_vkPhysicalDevice) : XR_ERROR_FUNCTION_UNSUPPORTED);
    }
    vkgl::DeviceRequest request;
    if (!vkgl::DescribeDevice(m_vkPhysicalDevice, request)) return false;
    m_vkQueueFamily = request.queueFamily;
    std::vector<const char*> extensions = request.extensions;
    if (!two) {
        auto names = GetProc<PFN_xrGetVulkanDeviceExtensionsKHR>(m_instance, "xrGetVulkanDeviceExtensionsKHR");
        uint32_t n = 0;
        XR_CHECK(names ? names(m_instance, m_system, 0, &n, nullptr) : XR_ERROR_FUNCTION_UNSUPPORTED);
        deviceNames.resize(n);
        XR_CHECK(names(m_instance, m_system, n, &n, deviceNames.data()));
        deviceNames.resize(strlen(deviceNames.c_str()));
        // The ones the device has: a runtime may name some it only uses where they exist, and a
        // device can't be created with one it lacks.
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(m_vkPhysicalDevice, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> has(count);
        vkEnumerateDeviceExtensionProperties(m_vkPhysicalDevice, nullptr, &count, has.data());
        for (const char* name : SplitNames(deviceNames)) {
            if (std::none_of(has.begin(), has.end(), [&](const VkExtensionProperties& e) { return !strcmp(e.extensionName, name); })) {
                RC_LOGW("Vulkan: the runtime names %s, which the device doesn't have", name);
                continue;
            }
            if (std::none_of(extensions.begin(), extensions.end(), [&](const char* e) { return !strcmp(e, name); })) extensions.push_back(name);
        }
    }
    const float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = m_vkQueueFamily;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device.pNext = &request.features;
    device.queueCreateInfoCount = 1;
    device.pQueueCreateInfos = &queue;
    device.enabledExtensionCount = uint32_t(extensions.size());
    device.ppEnabledExtensionNames = extensions.data();
    if (two) {
        auto create = GetProc<PFN_xrCreateVulkanDeviceKHR>(m_instance, "xrCreateVulkanDeviceKHR");
        XrVulkanDeviceCreateInfoKHR info{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
        info.systemId = m_system;
        info.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
        info.vulkanPhysicalDevice = m_vkPhysicalDevice;
        info.vulkanCreateInfo = &device;
        XR_CHECK(create ? create(m_instance, &info, &m_vkDevice, &vk) : XR_ERROR_FUNCTION_UNSUPPORTED);
    } else {
        vk = vkCreateDevice(m_vkPhysicalDevice, &device, nullptr, &m_vkDevice);
    }
    if (vk != VK_SUCCESS || !m_vkDevice) {
        std::string names;
        for (const char* e : extensions) names += std::string(" ") + e;
        RC_LOGE("Vulkan: no device (%d), asked for with%s", int(vk), names.c_str());
        return false;
    }
    vkgl::DeviceInfo info;
    info.instance = m_vkInstance;
    info.physicalDevice = m_vkPhysicalDevice;
    info.device = m_vkDevice;
    info.queueFamily = m_vkQueueFamily;
    info.extensions = request.extensions;
    info.cacheDir = m_cacheDir;
    return vkgl::Init(info);
}

void XrContext::ShutdownVulkan() {
    vkgl::Shutdown();
    if (m_vkDevice) vkDestroyDevice(m_vkDevice, nullptr);
    if (m_vkInstance) vkDestroyInstance(m_vkInstance, nullptr);
    m_vkDevice = VK_NULL_HANDLE;
    m_vkInstance = VK_NULL_HANDLE;
    m_vkPhysicalDevice = VK_NULL_HANDLE;
}

// The runtime's swapchain format for an OpenGL ES one.
int64_t XrContext::SwapchainFormat(int64_t glFormat) const {
    const bool srgb = glFormat == GL_SRGB8_ALPHA8;
    const VkFormat wanted[] = {srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, srgb ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM};
    for (VkFormat f : wanted)
        if (std::find(m_swapchainFormats.begin(), m_swapchainFormats.end(), int64_t(f)) != m_swapchainFormats.end()) return f;
    return wanted[0];
}
#else
bool XrContext::InitVulkan() { return false; }
void XrContext::ShutdownVulkan() {}
int64_t XrContext::SwapchainFormat(int64_t glFormat) const { return glFormat; }
#endif

// Prefer a floor-level space so SteamVR games get correct heights. The local floor follows
// the user: recentering (or the runtime doing it) moves it, and with it everything SteamVR
// sees. The stage stays with the play area, which other tracking systems calibrated against
// the headset (Lighthouse trackers through Space Calibrator) need.
bool XrContext::CreateAppSpace() {
    uint32_t n = 0;
    xrEnumerateReferenceSpaces(m_session, 0, &n, nullptr);
    std::vector<XrReferenceSpaceType> spaces(n);
    xrEnumerateReferenceSpaces(m_session, n, &n, spaces.data());
    auto has = [&](XrReferenceSpaceType t) { return std::find(spaces.begin(), spaces.end(), t) != spaces.end(); };
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1;
    if (m_preferStage && has(XR_REFERENCE_SPACE_TYPE_STAGE))
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    else if (has(XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT))
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT;
    else if (has(XR_REFERENCE_SPACE_TYPE_STAGE))
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    else {
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        rs.poseInReferenceSpace.position.y = -1.6f;  // approximate floor
    }
    if (m_appSpace && rs.referenceSpaceType == m_appSpaceType) return true;
    XrSpace space = XR_NULL_HANDLE;
    XR_CHECK(xrCreateReferenceSpace(m_session, &rs, &space));
    std::lock_guard lock(m_spaceMutex);
    if (m_appSpace) {
        xrDestroySpace(m_appSpace);
        m_spaceGeneration++;  // like a recenter: windows are placed again
    }
    m_appSpace = space;
    m_appSpaceType = rs.referenceSpaceType;
    RC_LOGI("App space: %s", m_appSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE ? "stage" : m_appSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT ? "local floor" : "local");
    return true;
}

void XrContext::SetPreferStage(bool stage) {
    if (!m_session || stage == m_preferStage) return;
    m_preferStage = stage;
    CreateAppSpace();
}

bool XrContext::StartSession(bool preferStage, bool velocitiesFromPoses) {
    m_velocitiesFromPoses = velocitiesFromPoses;
    return CreateSession(preferStage);
}

void XrContext::Shutdown() {
    DestroyPassthroughMask();
    for (auto& e : m_eyes) DestroySwapchain(e);
    if (m_passthroughLayer) GetProc<PFN_xrDestroyPassthroughLayerFB>(m_instance, "xrDestroyPassthroughLayerFB")(m_passthroughLayer);
    if (m_passthrough) GetProc<PFN_xrDestroyPassthroughFB>(m_instance, "xrDestroyPassthroughFB")(m_passthrough);
    if (m_appSpace) xrDestroySpace(m_appSpace);
    if (m_viewSpace) xrDestroySpace(m_viewSpace);
#ifdef XR_USE_GRAPHICS_API_VULKAN
    // Everything of gfx/vk's goes before the session, whose swapchain images it has views of;
    // the device after it.
    if (m_vulkan) vkgl::Shutdown();
#endif
    if (m_session) xrDestroySession(m_session);
    m_session = XR_NULL_HANDLE;
    ShutdownVulkan();
    DestroyInstance();
    ShutdownEgl();
}

void XrContext::HandleStateChange(XrSessionState state) {
    m_state = state;
    RC_LOGI("Session state %d", int(state));
    if (state == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        if (XR_SUCCEEDED(xrBeginSession(m_session, &bi))) m_running = true;
#ifdef __ANDROID__
        if (HasExtension(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME)) {
            if (auto set = GetProc<PFN_xrSetAndroidApplicationThreadKHR>(m_instance, "xrSetAndroidApplicationThreadKHR"))
                set(m_session, XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR, gettid());
        }
#endif
        // Rate requests before the session runs may be ignored.
        if (m_requestedHz > 0) SetRefreshRate(m_requestedHz);
        SetPerformanceLevels();
    } else if (state == XR_SESSION_STATE_STOPPING) {
        xrEndSession(m_session);
        m_running = false;
    }
}

bool XrContext::PollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(m_instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                const auto* e = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
                HandleStateChange(e->state);
                if (e->state == XR_SESSION_STATE_EXITING || e->state == XR_SESSION_STATE_LOSS_PENDING) return false;
                break;
            }
            case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
                const auto* e = reinterpret_cast<XrEventDataReferenceSpaceChangePending*>(&ev);
                const XrVector3f& p = e->poseInPreviousSpace.position;
                RC_LOGI("Reference space %d moved by %.2f m (recentered)%s", int(e->referenceSpaceType),
                        std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z), e->referenceSpaceType == m_appSpaceType ? ", SteamVR's too" : "");
                m_spaceGeneration++;
                break;
            }
            case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
                const auto* e = reinterpret_cast<XrEventDataDisplayRefreshRateChangedFB*>(&ev);
                // Away from the rate asked for, without being asked: the headset's own doing.
                m_rateLoweredBySystem = m_targetHz > 0 && std::fabs(e->fromDisplayRefreshRate - m_targetHz) < 0.5f &&
                                        e->toDisplayRefreshRate < m_targetHz - 0.5f;
                if (m_rateLoweredBySystem)
                    RC_LOGW("Refresh rate: the headset lowered it from %.0f to %.0f Hz itself (heat: %s; Meta's first step "
                            "against heat is 72 Hz)", e->fromDisplayRefreshRate, e->toDisplayRefreshRate, ThermalStatus());
                else
                    RC_LOGI("Refresh rate changed from %.0f to %.0f Hz (heat: %s)", e->fromDisplayRefreshRate,
                            e->toDisplayRefreshRate, ThermalStatus());
                break;
            }
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                return false;
            default:
                // XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT would land here on newer runtimes.
                break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    return true;
}

bool XrContext::CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth,
                                XrSwapchainGl& out, int mipCount) {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = m_vulkan ? SwapchainFormat(format) : format;
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan && m_mutableSwapchains) ci.usageFlags |= XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
#endif
    ci.sampleCount = 1;
    ci.width = uint32_t(width);
    ci.height = uint32_t(height);
    ci.faceCount = 1;
    ci.arraySize = uint32_t(arraySize);
    ci.mipCount = uint32_t(mipCount);
    XR_CHECK(xrCreateSwapchain(m_session, &ci, &out.handle));
    uint32_t n = 0;
    xrEnumerateSwapchainImages(out.handle, 0, &n, nullptr);
    // The images as textures the framebuffers below are made of: OpenGL ES textures as they
    // are, Vulkan images wrapped by gfx/vk (which draws into them the other way up).
    std::vector<GLuint> textures;
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan) {
        std::vector<XrSwapchainImageVulkanKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        xrEnumerateSwapchainImages(out.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        for (const auto& img : imgs)
            textures.push_back(vkgl::WrapImage(img.image, VkFormat(ci.format), width, height, mipCount, m_mutableSwapchains));
    }
#endif
    if (!m_vulkan) {
        // OpenGL and OpenGL ES swapchain images have the same layout, only their type differs.
        std::vector<XrSwapchainImageOpenGLESKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
#ifndef __ANDROID__
        if (m_glNotEs)
            for (auto& i : imgs) i.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
#endif
        xrEnumerateSwapchainImages(out.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        for (const auto& img : imgs) textures.push_back(img.image);
    }
    out.width = width;
    out.height = height;
    if (withDepth) {
        glGenRenderbuffers(1, &out.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, out.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
    }
    for (const GLuint image : textures) {
        out.images.push_back(image);
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        if (withDepth) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, out.depth);
        out.fbos.push_back(fbo);
        if (mipCount > 1) {
            glBindTexture(GL_TEXTURE_2D, image);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool XrContext::SetCubicFilter(const XrSwapchainGl& sc) {
    constexpr EGLenum kCubic = 0x9139;  // GL_CUBIC_IMG (GL_IMG_texture_filter_cubic)
    PFN_xrUpdateSwapchainFB update = nullptr;
    if (m_vulkan || !sc.handle || !HasExtension(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME) ||
        !HasExtension(XR_FB_SWAPCHAIN_UPDATE_STATE_OPENGL_ES_EXTENSION_NAME) ||
        XR_FAILED(xrGetInstanceProcAddr(m_instance, "xrUpdateSwapchainFB", reinterpret_cast<PFN_xrVoidFunction*>(&update)))) {
        RC_LOGW("Compositor: no bicubic filter on this runtime");
        return false;
    }
    XrSwapchainStateSamplerOpenGLESFB s{XR_TYPE_SWAPCHAIN_STATE_SAMPLER_OPENGL_ES_FB};
    s.minFilter = GL_LINEAR;
    s.magFilter = kCubic;
    s.wrapModeS = s.wrapModeT = GL_CLAMP_TO_EDGE;
    s.swizzleRed = GL_RED;
    s.swizzleGreen = GL_GREEN;
    s.swizzleBlue = GL_BLUE;
    s.swizzleAlpha = GL_ALPHA;
    s.maxAnisotropy = 1;
    const XrResult r = update(sc.handle, reinterpret_cast<const XrSwapchainStateBaseHeaderFB*>(&s));
    RC_LOGI("Compositor: bicubic filter %s (%d)", XR_SUCCEEDED(r) ? "on" : "refused", int(r));
    return XR_SUCCEEDED(r);
}

void XrContext::DestroySwapchain(XrSwapchainGl& sc) {
    if (!sc.handle) return;
    if (!sc.fbos.empty()) glDeleteFramebuffers(GLsizei(sc.fbos.size()), sc.fbos.data());
    if (sc.depth) glDeleteRenderbuffers(1, &sc.depth);
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan) {
        // What gfx/vk made of the images, and the GPU done with them, before the runtime
        // destroys them.
        if (!sc.images.empty()) glDeleteTextures(GLsizei(sc.images.size()), sc.images.data());
        vkgl::Finish();
    }
#endif
    xrDestroySwapchain(sc.handle);
    sc = {};
}

GLuint XrContext::AcquireImage(XrSwapchainGl& sc) {
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    xrAcquireSwapchainImage(sc.handle, &ai, &index);
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.handle, &wi);
    sc.acquired = index;
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan) vkgl::ImageAcquired(sc.images[index]);
#endif
    return sc.fbos[index];
}

void XrContext::ReleaseImage(XrSwapchainGl& sc) {
#ifdef XR_USE_GRAPHICS_API_VULKAN
    // The runtime takes the image as it is on the queue now: what was drawn has to be there.
    if (m_vulkan) vkgl::PrepareRelease(sc.images[sc.acquired]);
#endif
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.handle, &ri);
}

bool XrContext::LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel, Vec3* angVel) {
    XrSpaceVelocity vel{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (linVel || angVel) loc.next = &vel;
    std::lock_guard lock(m_spaceMutex);
    if (!m_appSpace || XR_FAILED(xrLocateSpace(space, m_appSpace, time, &loc))) return false;
    const bool valid = (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                       (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    if (!valid) return false;
    pose = ToPose(loc.pose);
    if ((linVel || angVel) && m_velocitiesFromPoses) {
        // From where it will be a little later, in the app's space like the pose.
        constexpr XrDuration kStep = 5'000'000;
        XrSpaceLocation later{XR_TYPE_SPACE_LOCATION};
        Pose next = pose;
        if (XR_SUCCEEDED(xrLocateSpace(space, m_appSpace, time + kStep, &later)) &&
            (later.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) && (later.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
            next = ToPose(later.pose);
        const float dt = float(kStep) * 1e-9f;
        if (linVel) *linVel = (next.position - pose.position) * (1.f / dt);
        if (angVel) {
            Quat d = Normalize(next.orientation * pose.orientation.Conjugate());
            if (d.w < 0) d = {-d.x, -d.y, -d.z, -d.w};
            const float s = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            const float angle = 2.f * std::atan2(s, d.w);
            *angVel = s > 1e-6f ? Vec3{d.x, d.y, d.z} * (angle / s / dt) : Vec3{};
        }
        return true;
    }
    if (linVel) *linVel = (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)
                              ? Vec3{vel.linearVelocity.x, vel.linearVelocity.y, vel.linearVelocity.z}
                              : Vec3{};
    if (angVel) *angVel = (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT)
                              ? Vec3{vel.angularVelocity.x, vel.angularVelocity.y, vel.angularVelocity.z}
                              : Vec3{};
    return true;
}

bool XrContext::BeginFrame(FrameState& frame) {
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    XR_CHECK(xrWaitFrame(m_session, nullptr, &fs));
    XR_CHECK(xrBeginFrame(m_session, nullptr));
    frame.predictedDisplayTime = fs.predictedDisplayTime;
    frame.period = fs.predictedDisplayPeriod;
    frame.shouldRender = fs.shouldRender;

    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = fs.predictedDisplayTime;
    vli.space = m_appSpace;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t count = 0;
    xrLocateViews(m_session, &vli, &vs, 2, &count, views);
    for (int eye = 0; eye < 2; eye++) {
        EyeView& e = frame.eyes[eye];
        e.pose = ToPose(views[eye].pose);
        e.fov = views[eye].fov;
        e.projection = Mat4::Projection(std::tan(e.fov.angleLeft), std::tan(e.fov.angleRight), std::tan(e.fov.angleUp),
                                        std::tan(e.fov.angleDown), 0.05f, 500.f);
        e.view = Mat4::FromPose(e.pose.Inverse());
    }
    frame.headValid = LocateSpace(m_viewSpace, fs.predictedDisplayTime, frame.head);
    if (!frame.headValid) frame.head = {frame.eyes[0].pose.orientation, (frame.eyes[0].pose.position + frame.eyes[1].pose.position) * 0.5f};
    return true;
}

void XrContext::BindEye(int eye) {
    const GLuint fbo = AcquireImage(m_eyes[eye]);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, m_eyes[eye].width, m_eyes[eye].height);
}

void XrContext::EndFrame(const FrameState& frame, const std::vector<const XrCompositionLayerBaseHeader*>& underlays,
                         bool projectionHasAlpha, const std::vector<const XrCompositionLayerBaseHeader*>& overlays,
                         bool eyeLayer) {
    for (int eye = 0; eye < 2; eye++)
        if (frame.shouldRender && eyeLayer) ReleaseImage(m_eyes[eye]);

    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    for (int eye = 0; eye < 2; eye++) {
        pv[eye].pose = ToXr(frame.eyes[eye].pose);
        pv[eye].fov = frame.eyes[eye].fov;
        pv[eye].subImage.swapchain = m_eyes[eye].handle;
        pv[eye].subImage.imageRect.extent = {m_eyes[eye].width, m_eyes[eye].height};
    }
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    proj.space = m_appSpace;
    proj.viewCount = 2;
    proj.views = pv;
    if (projectionHasAlpha) proj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;

    std::vector<const XrCompositionLayerBaseHeader*> layers;
    XrCompositionLayerPassthroughFB mask{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    XrCompositionLayerPassthroughFB pt{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    if (m_passthroughActive && m_passthroughLayer) {
        pt.layerHandle = m_passthroughLayer;
        pt.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&pt));
    }
    if (frame.shouldRender) {
        layers.insert(layers.end(), underlays.begin(), underlays.end());
        if (eyeLayer) layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&proj));
        layers.insert(layers.end(), overlays.begin(), overlays.end());
        if (m_maskActive) {
            mask.layerHandle = m_maskLayer;
            mask.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&mask));
        }
    }
#ifdef XR_USE_GRAPHICS_API_VULKAN
    if (m_vulkan) vkgl::EndFrame();
#endif
    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = frame.predictedDisplayTime;
    fei.environmentBlendMode = m_passthroughActive && m_alphaBlend && !m_passthroughLayer ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
                                                                                         : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = uint32_t(layers.size());
    fei.layers = layers.data();
    const XrResult r = xrEndFrame(m_session, &fei);
    if (XR_FAILED(r)) RC_LOGW("xrEndFrame: %s", XrResultString(r));
}

float XrContext::RefreshRate() const {
    if (!HasExtension(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) return 72.f;
    auto get = GetProc<PFN_xrGetDisplayRefreshRateFB>(m_instance, "xrGetDisplayRefreshRateFB");
    // 0 when it can't be read: a failed read reported as 72 would send the PC to 72 for nothing.
    float hz = 0;
    if (!get || XR_FAILED(get(m_session, &hz))) return 0;
    return hz;
}

// Sustained low, always. It is a range the headset scales within, not a fixed clock: on a Quest
// CPU levels 2 to 4 and GPU 1 to 4, raised as soon as the work needs it. Sustained high pins the
// CPU at 4 and keeps the GPU at 3 or more, the same ceilings with a far higher floor, and the
// headsets ran hot with it while streaming. It is also what a Quest app gets that asks for
// nothing, so this is asked for as soon as the session runs.
void XrContext::SetPerformanceLevels() {
    if (!HasExtension(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME) || !m_running) return;
    auto set = GetProc<PFN_xrPerfSettingsSetPerformanceLevelEXT>(m_instance, "xrPerfSettingsSetPerformanceLevelEXT");
    if (!set) return;
    set(m_session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT);
    set(m_session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT);
    RC_LOGI("Performance level: sustained low");
}

void XrContext::SetRefreshRate(float hz) {
    if (!HasExtension(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) return;
    m_requestedHz = hz;
    // Pick the closest supported rate.
    float best = m_refreshRates.empty() ? hz : m_refreshRates[0];
    for (float r : m_refreshRates)
        if (std::fabs(r - hz) < std::fabs(best - hz)) best = r;
    m_targetHz = best;
    auto set = GetProc<PFN_xrRequestDisplayRefreshRateFB>(m_instance, "xrRequestDisplayRefreshRateFB");
    if (set) {
        const XrResult r = set(m_session, best);
        if (XR_FAILED(r)) RC_LOGW("Refresh rate %.0f Hz refused: %s", best, XrResultString(r));
        else RC_LOGI("Refresh rate: %.0f Hz asked for, %.0f Hz now", best, RefreshRate());
    }
}

// A request the runtime took but never applied leaves the display at its default 72 Hz while
// the PC renders at the rate asked for: 90 frames a second into 72 shows four in five, a
// stutter whenever the view moves. Look every two seconds and ask again.
void XrContext::KeepRefreshRate() {
    if (!m_running || m_targetHz <= 0) return;
    const int64_t now = rc::NowNs();
    // Lowered by the headset itself (heat): it gives the rate back when it cools down, so ask
    // rarely; asking every two seconds only fills the log.
    const int64_t interval = m_rateLoweredBySystem ? 30'000'000'000LL : 2'000'000'000LL;
    if (now - m_refreshCheckNs < interval) return;
    m_refreshCheckNs = now;
    const float hz = RefreshRate();
    if (hz <= 0 || std::fabs(hz - m_targetHz) < 0.5f) {
        if (hz > 0) m_rateLoweredBySystem = false;
        return;
    }
    auto set = GetProc<PFN_xrRequestDisplayRefreshRateFB>(m_instance, "xrRequestDisplayRefreshRateFB");
    const XrResult r = set ? set(m_session, m_targetHz) : XR_ERROR_FUNCTION_UNSUPPORTED;
    const std::string forced = RefreshRateOverride();
    RC_LOGW("Refresh rate %.0f Hz instead of %.0f, asked again: %s (heat: %s%s%s)", hz, m_targetHz, XrResultString(r),
            ThermalStatus(), forced.empty() ? "" : "; developer setting debug.oculus.refreshRate = ", forced.c_str());
}

void XrContext::SetPassthrough(bool enable) {
    if (enable == m_passthroughActive) return;
    if (!m_passthroughLayer && m_alphaBlend) {  // nothing to start: the frame's blend mode says it
        m_passthroughActive = enable;
        return;
    }
    if (!m_passthrough || !m_passthroughLayer) return;
    if (enable) {
        if (!m_maskActive) GetProc<PFN_xrPassthroughStartFB>(m_instance, "xrPassthroughStartFB")(m_passthrough);
        GetProc<PFN_xrPassthroughLayerResumeFB>(m_instance, "xrPassthroughLayerResumeFB")(m_passthroughLayer);
    } else {
        GetProc<PFN_xrPassthroughLayerPauseFB>(m_instance, "xrPassthroughLayerPauseFB")(m_passthroughLayer);
        if (!m_maskActive) GetProc<PFN_xrPassthroughPauseFB>(m_instance, "xrPassthroughPauseFB")(m_passthrough);
    }
    m_passthroughActive = enable;
}

int64_t XrContext::ToMonotonicNs(XrTime t) const {
    if (m_toTimespec) {
        timespec ts{};
        if (XR_SUCCEEDED(m_toTimespec(m_instance, t, &ts))) return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    }
    return t;
}

XrTime XrContext::FromMonotonicNs(int64_t ns) const {
    if (m_fromTimespec) {
        timespec ts{time_t(ns / 1000000000LL), long(ns % 1000000000LL)};
        XrTime t = 0;
        if (XR_SUCCEEDED(m_fromTimespec(m_instance, &ts, &t))) return t;
    }
    return ns;
}

}  // namespace rv
