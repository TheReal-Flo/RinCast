// gfx-parity: the headset app's renderers drawn with OpenGL ES and with Vulkan, compared.
//
// The app draws with OpenGL ES calls on both (gfx/gl_api.h); on Vulkan gfx/vk carries them out.
// This runs the renderers themselves (UiRenderer, SceneRenderer, SkyRenderer, HandRenderer) on
// each and compares the pictures, so that a difference between the two shows here and not on a
// headset. Built for a Linux PC (headset/tests/gfx-parity/CMakeLists.txt); Mesa's software
// renderers will do, and with Khronos' validation layer installed every Vulkan call is checked.
//
//   gfx-parity gl <folder>        the pictures as OpenGL ES draws them, as PNG files
//   gfx-parity vulkan <folder>    as Vulkan does
//   gfx-parity compare <a> <b>    how far apart the two sets are; fails when a picture differs
//   gfx-parity sources            the app's sources checked for OpenGL ES calls gl_api.h doesn't list
//
// Environment: PARITY_RAW_SRGB=1 makes Vulkan write video into sRGB images as it is (what
// OpenGL ES does with GL_EXT_sRGB_write_control); PARITY_SKY=0 leaves the skies out, which take
// a software renderer a while; PARITY_DEVICE=<part of a name> picks the Vulkan device.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "gfx/gl.h"
#include "gfx/vk/vkgl.h"
#include "platform/assets.h"
#include "rc/platform.h"

// The renderers' insides are looked into here (whether a sky is baked, a hand's state).
#define private public
#include "gfx/hand_renderer.h"
#include "gfx/scene.h"
#include "gfx/sky.h"
#include "gfx/ui_renderer.h"
#undef private

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image.h"
#include "stb/stb_image_write.h"

// ---------------------------------------------------------------------------
// A hand for HandRenderer: what an OpenXR runtime would supply
// ---------------------------------------------------------------------------

namespace rv {

// An octahedron around each joint, each vertex moved by two joints.
bool XrInput::GetHandMesh(int, XrHandTrackingMeshFB& mesh) const {
    const uint32_t joints = XR_HAND_JOINT_COUNT_EXT, vertices = joints * 6, indices = joints * 24;
    mesh.jointCountOutput = joints;
    mesh.vertexCountOutput = vertices;
    mesh.indexCountOutput = indices;
    if (mesh.jointCapacityInput < joints || mesh.vertexCapacityInput < vertices || mesh.indexCapacityInput < indices) return true;
    static const float kAxes[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    static const int16_t kFaces[24] = {0, 2, 4, 2, 1, 4, 1, 3, 4, 3, 0, 4, 2, 0, 5, 1, 2, 5, 3, 1, 5, 0, 3, 5};
    for (uint32_t j = 0; j < joints; j++) {
        mesh.jointBindPoses[j] = {{0, 0, 0, 1}, {0.012f * float(j), 0, 0}};
        mesh.jointRadii[j] = 0.008f;
        mesh.jointParents[j] = XrHandJointEXT(j ? j - 1 : 0);
        for (int v = 0; v < 6; v++) {
            const uint32_t at = j * 6 + uint32_t(v);
            mesh.vertexPositions[at] = {0.012f * float(j) + kAxes[v][0] * 0.008f, kAxes[v][1] * 0.008f, kAxes[v][2] * 0.008f};
            mesh.vertexNormals[at] = {kAxes[v][0], kAxes[v][1], kAxes[v][2]};
            mesh.vertexUVs[at] = {0, 0};
            mesh.vertexBlendIndices[at] = {int16_t(j), int16_t((j + 1) % joints), 0, 0};
            mesh.vertexBlendWeights[at] = {0.75f, 0.25f, 0, 0};
        }
        for (int i = 0; i < 24; i++) mesh.indices[j * 24 + uint32_t(i)] = int16_t(j * 6 + uint32_t(kFaces[i]));
    }
    return true;
}

bool XrInput::LocateHandJoints(int hand, XrTime, rc::Pose joints[rc::kHandJointCount], float* scale) const {
    for (int j = 0; j < rc::kHandJointCount; j++) {
        const float a = 0.2f * float(j) + (hand ? 1.f : 0.f);
        const Quat q = Quat::AxisAngle({0.3f, 0.2f, 1}, a);
        const float x = (hand ? 0.05f : -0.33f) + 0.011f * float(j);
        joints[j] = {};
        joints[j].orientation[0] = q.x, joints[j].orientation[1] = q.y, joints[j].orientation[2] = q.z, joints[j].orientation[3] = q.w;
        joints[j].position[0] = x, joints[j].position[1] = -0.28f + 0.03f * std::sin(0.5f * float(j)), joints[j].position[2] = -0.6f;
    }
    if (scale) *scale = 1.2f;
    return true;
}

}  // namespace rv

using namespace rv;

namespace {

int g_problems = 0;

[[noreturn]] void Fail(const char* what) {
    std::fprintf(stderr, "gfx-parity: %s\n", what);
    std::exit(2);
}

// ---------------------------------------------------------------------------
// The two graphics APIs
// ---------------------------------------------------------------------------

struct Graphics {
    bool vulkan = false;
    bool rawSrgb = false;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    std::vector<std::pair<VkImage, VkDeviceMemory>> images;
} gfx;

void InitGl() {
    gfx.display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (gfx.display == EGL_NO_DISPLAY) gfx.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (gfx.display == EGL_NO_DISPLAY || !eglInitialize(gfx.display, nullptr, nullptr)) Fail("no EGL display");
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint attribs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0;
    if (!eglChooseConfig(gfx.display, attribs, &config, 1, &count) || !count) Fail("no EGL config");
    const EGLint contextAttribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
    gfx.context = eglCreateContext(gfx.display, config, EGL_NO_CONTEXT, contextAttribs);
    if (gfx.context == EGL_NO_CONTEXT) Fail("no OpenGL ES 3.1 context");
    const EGLint surfaceAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const EGLSurface surface = eglCreatePbufferSurface(gfx.display, config, surfaceAttribs);
    if (!eglMakeCurrent(gfx.display, surface, surface, gfx.context)) Fail("eglMakeCurrent failed");
    std::printf("OpenGL ES: %s / %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
}

VKAPI_ATTR VkBool32 VKAPI_CALL OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                         const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        g_problems++;
        std::fprintf(stderr, "VALIDATION %s: %s\n\n", severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "ERROR" : "warning", data->pMessage);
    }
    return VK_FALSE;
}

void InitVulkan() {
    uint32_t count = 0;
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    const char* validation = "VK_LAYER_KHRONOS_validation";
    const bool validate = std::any_of(layers.begin(), layers.end(), [&](const VkLayerProperties& l) { return !std::strcmp(l.layerName, validation); });
    std::printf("Vulkan validation layer: %s\n", validate ? "on" : "NOT FOUND (calls aren't checked)");
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.apiVersion = VK_API_VERSION_1_1;
    const char* debugUtils = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance.pApplicationInfo = &application;
    if (validate) {
        instance.enabledLayerCount = 1;
        instance.ppEnabledLayerNames = &validation;
        instance.enabledExtensionCount = 1;
        instance.ppEnabledExtensionNames = &debugUtils;
    }
    if (vkCreateInstance(&instance, nullptr, &gfx.instance) != VK_SUCCESS) Fail("no Vulkan instance");
    if (validate) {
        VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        info.pfnUserCallback = OnMessage;
        auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(gfx.instance, "vkCreateDebugUtilsMessengerEXT"));
        if (create) create(gfx.instance, &info, nullptr, &gfx.messenger);
    }
    vkEnumeratePhysicalDevices(gfx.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(gfx.instance, &count, devices.data());
    if (devices.empty()) Fail("no Vulkan device");
    // The software renderer by default: it rasterizes like the OpenGL ES one it is compared with.
    const char* wanted = std::getenv("PARITY_DEVICE") ? std::getenv("PARITY_DEVICE") : "llvmpipe";
    gfx.gpu = devices[0];
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(d, &p);
        if (std::strstr(p.deviceName, wanted)) gfx.gpu = d;
    }
    vkgl::DeviceRequest request;
    if (!vkgl::DescribeDevice(gfx.gpu, request)) Fail("the Vulkan device can't be used");
    gfx.family = request.queueFamily;
    const float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = gfx.family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device.pNext = &request.features;
    device.queueCreateInfoCount = 1;
    device.pQueueCreateInfos = &queue;
    device.enabledExtensionCount = uint32_t(request.extensions.size());
    device.ppEnabledExtensionNames = request.extensions.data();
    if (vkCreateDevice(gfx.gpu, &device, nullptr, &gfx.device) != VK_SUCCESS) Fail("no Vulkan device could be created");
    vkGetDeviceQueue(gfx.device, gfx.family, 0, &gfx.queue);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = gfx.family;
    vkCreateCommandPool(gfx.device, &pool, nullptr, &gfx.pool);
    vkgl::DeviceInfo info;
    info.instance = gfx.instance;
    info.physicalDevice = gfx.gpu;
    info.device = gfx.device;
    info.queueFamily = gfx.family;
    info.extensions = request.extensions;
    if (const char* cache = std::getenv("PARITY_CACHE")) info.cacheDir = cache;
    if (!vkgl::Init(info)) Fail("gfx/vk didn't start");
    gfx.rawSrgb = std::getenv("PARITY_RAW_SRGB") && std::getenv("PARITY_RAW_SRGB")[0] == '1';
    vkgl::SetSrgbWriteControl(gfx.rawSrgb);
}

void EndFrame() {
    if (gfx.vulkan) vkgl::EndFrame();
    else ::glFinish();
}

// An image as an OpenXR swapchain would hand one out, with a framebuffer on it: on Vulkan its
// first row is the picture's top.
struct Target {
    GLuint texture = 0, fbo = 0, depth = 0;
    int width = 0, height = 0;
    bool topFirst = false;
};

Target MakeLayer(int width, int height, bool withDepth) {
    Target t;
    t.width = width;
    t.height = height;
    if (gfx.vulkan) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.flags = gfx.rawSrgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_SRGB;
        info.extent = {uint32_t(width), uint32_t(height), 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        // What a swapchain's image is promised to be, and readable for this test.
        info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(gfx.device, &info, nullptr, &image) != VK_SUCCESS) Fail("vkCreateImage");
        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(gfx.device, image, &needs);
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(gfx.gpu, &memory);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = needs.size;
        for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
            if (needs.memoryTypeBits & (1u << i)) {
                allocate.memoryTypeIndex = i;
                break;
            }
        VkDeviceMemory bound = VK_NULL_HANDLE;
        vkAllocateMemory(gfx.device, &allocate, nullptr, &bound);
        vkBindImageMemory(gfx.device, image, bound, 0);
        gfx.images.push_back({image, bound});
        // A swapchain's image is a colour attachment when it is acquired.
        VkCommandBufferAllocateInfo buffer{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        buffer.commandPool = gfx.pool;
        buffer.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        buffer.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        vkAllocateCommandBuffers(gfx.device, &buffer, &cmd);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &begin);
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        vkQueueSubmit(gfx.queue, 1, &submit, VK_NULL_HANDLE);
        vkQueueWaitIdle(gfx.queue);
        t.texture = vkgl::WrapImage(image, info.format, width, height, 1, gfx.rawSrgb);
        vkgl::ImageAcquired(t.texture);
        t.topFirst = true;
    } else {
        glGenTextures(1, &t.texture);
        glBindTexture(GL_TEXTURE_2D, t.texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_SRGB8_ALPHA8, width, height);
    }
    if (withDepth) {
        glGenRenderbuffers(1, &t.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, t.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
    }
    glGenFramebuffers(1, &t.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.texture, 0);
    if (withDepth) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, t.depth);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return t;
}

// The picture's pixels, top row first, whichever way up the image stores them.
std::vector<uint8_t> Read(GLuint fbo, GLuint texture, int width, int height, bool topFirst) {
    std::vector<uint8_t> pixels(size_t(width) * height * 4);
    if (gfx.vulkan) {
        if (!vkgl::ReadPixels(texture, pixels)) Fail("couldn't read a picture back");
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        ::glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    if (!topFirst) {
        const size_t row = size_t(width) * 4;
        for (int y = 0; y < height / 2; y++) std::swap_ranges(pixels.begin() + row * y, pixels.begin() + row * (y + 1), pixels.end() - row * (y + 1));
    }
    return pixels;
}

std::string g_out;

void Save(const char* name, const std::vector<uint8_t>& pixels, int width, int height) {
    const std::string path = g_out + "/" + name + ".png";
    if (!stbi_write_png(path.c_str(), width, height, 4, pixels.data(), width * 4)) Fail("couldn't write a picture");
    std::printf("  %s\n", name);
    std::fflush(stdout);
}

void Save(const char* name, Target& t) {
    // As the app does before it hands a swapchain image back.
    if (gfx.vulkan && t.topFirst) vkgl::PrepareRelease(t.texture);
    Save(name, Read(t.fbo, t.texture, t.width, t.height, t.topFirst), t.width, t.height);
    EndFrame();
}

// ---------------------------------------------------------------------------
// The pictures
// ---------------------------------------------------------------------------

uint32_t Hash(uint32_t x) {
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}

// Gradients, a checkerboard, single-pixel lines and noise: what shows a filter's or a
// coordinate's error. Rows below `pictureHeight` are a decoder's padding, in a colour that
// must never show.
std::vector<uint8_t> Pattern(int width, int height, int pictureHeight) {
    std::vector<uint8_t> p(size_t(width) * height * 4);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            uint8_t* o = &p[(size_t(y) * width + x) * 4];
            if (y >= pictureHeight) {
                o[0] = 255, o[1] = 0, o[2] = 255, o[3] = 255;
                continue;
            }
            const int cell = ((x / 16) + (y / 16)) & 1;
            const uint32_t noise = Hash(uint32_t(x) * 7919u + uint32_t(y) * 104729u);
            o[0] = uint8_t(x * 255 / std::max(1, width - 1));
            o[1] = uint8_t(y * 255 / std::max(1, pictureHeight - 1));
            o[2] = uint8_t(cell ? 220 : 40);
            if (x % 32 == 5 || y % 24 == 7) o[0] = o[1] = o[2] = 255;
            if (x > width / 2 && y > pictureHeight / 2) o[0] = o[1] = o[2] = uint8_t(noise & 255);
            o[3] = 255;
        }
    return p;
}

void DrawUi(UiRenderer& ui, RenderTarget& rt, GLuint image) {
    const int w = rt.color.width, h = rt.color.height;
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glClearColor(0, 0, 0, 0);
    glViewport(0, 0, w, h);
    glClear(GL_COLOR_BUFFER_BIT);
    ui.Begin(w, h, 1.f);
    ui.RectFill({16, 16, 200, 80}, Color::Hex(0x2D6CDF), 14);
    ui.RectBorder({232, 16, 200, 80}, Color(0.1f, 0.1f, 0.12f, 0.9f), 18, Color(1, 1, 1, 0.5f), 3);
    ui.Shadow({40, 130, 160, 60}, 12, 24, Color(0, 0, 0, 0.6f));
    ui.RectFill({40, 130, 160, 60}, Color::Hex(0xE8E8EE), 12);
    ui.Gradient({232, 120, 200, 90}, Color::Hex(0xFF7A59), Color::Hex(0x7A2BFF), 10);
    ui.Text("RinCast \xC3\xA4\xC3\xB6\xC3\xBC 1.3", 24, 250, 34, Color(1, 1, 1, 1), Face::SemiBold);
    ui.TextIn("Vulkan and OpenGL ES", {232, 225, 260, 40}, 22, Color(0.8f, 0.9f, 1, 1), Face::Medium, Align::Center);
    ui.Text("QWERTY keys", 24, 290, 22, Color(1, 0.9f, 0.6f, 1), Face::Keys);
    ui.Icon("push_pin", 470, 60, 48, Color(1, 0.8f, 0.2f, 1));
    ui.Arc(450, 330, 30, 6, 0.5f, 4.0f, Color(0.4f, 0.8f, 1, 1));
    ui.Circle(60, 340, 24, Color(0.9f, 0.2f, 0.3f, 0.8f));
    ui.PushClip({100, 310, 120, 50});
    ui.RectFill({80, 300, 200, 80}, Color(0.2f, 0.8f, 0.4f, 1), 20);
    ui.Text("clipped text here", 90, 345, 28, Color(0, 0, 0, 1));
    ui.PopClip();
    ui.Image(image, {300, 290, 96, 64}, 10);
    ui.ImageRegion(image, {410, 250, 40, 30}, 0.25f, 0.25f, 0.75f, 0.75f, Color(1, 0.6f, 0.6f, 1));
    ui.End();
    glBindTexture(GL_TEXTURE_2D, rt.color.id);
    glGenerateMipmap(GL_TEXTURE_2D);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

struct View {
    Mat4 projection, viewProjection;
    Quat rotation;
    Vec3 eye;
};

View MakeView() {
    View v;
    v.rotation = Quat::AxisAngle({0, 1, 0}, 0.12f) * Quat::AxisAngle({1, 0, 0}, -0.08f);
    v.eye = {0.02f, 0.03f, 0.1f};
    v.projection = Mat4::Projection(-1.1f, 0.9f, 0.95f, -1.05f, 0.05f, 500.f);
    v.viewProjection = v.projection * Mat4::FromPose(Pose{v.rotation, v.eye}.Inverse());
    return v;
}

void BeginEye(const Target& eye) {
    glBindFramebuffer(GL_FRAMEBUFFER, eye.fbo);
    glViewport(0, 0, eye.width, eye.height);
    glClearColor(0, 0, 0, 0);
    glClearDepthf(1.f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void BakeSky(SkyRenderer& sky, Environment env) {
    float time = 1;
    for (int i = 0; i < 100000; i++) {
        sky.Prepare(env, time += 0.011f);
        EndFrame();
        if (!sky.m_bake.active && sky.m_fade >= 1) return;
    }
    Fail("a sky never finished baking");
}

void External(GLuint external, GLuint texture) {
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, external);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (gfx.vulkan) {
        vkgl::SetExternalTexture(external, texture);
        return;
    }
    // On OpenGL ES an external texture shows an EGL image, here one of an ordinary texture.
    const auto createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    const auto target = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!createImage || !target) Fail("EGL images aren't available");
    const EGLint attribs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    const EGLImageKHR image = createImage(gfx.display, gfx.context, EGL_GL_TEXTURE_2D_KHR,
                                          reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(texture)), attribs);
    if (image == EGL_NO_IMAGE_KHR) Fail("no EGL image of a texture");
    target(GL_TEXTURE_EXTERNAL_OES, image);
}

int Draw(bool vulkan, const std::string& out) {
    gfx.vulkan = vulkan;
    g_out = out;
    std::filesystem::create_directories(out);
    if (vulkan) InitVulkan();
    else InitGl();

    Assets assets;
    UiRenderer ui;
    SceneRenderer scene;
    SkyRenderer sky;
    HandRenderer hands;
    XrInput input;
    const int64_t startedNs = rc::NowNs();
    if (!ui.Init(assets)) Fail("the UI renderer didn't start");
    if (!scene.Init() || !scene.UpscalerReady()) Fail("the scene renderer didn't start");
    if (!sky.Init(assets)) Fail("the sky renderer didn't start");
    if (!hands.Init()) Fail("the hand renderer didn't start");
    std::printf("Renderers ready (shaders built, atlases loaded) in %.0f ms\n", double(rc::NowNs() - startedNs) / 1e6);
    const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    std::printf("sRGB images written as they are: %s; GPU timing: %s\n", scene.m_rawSrgbWrites ? "yes" : "no",
                extensions && std::strstr(extensions, "GL_EXT_disjoint_timer_query") ? "yes" : "no");

    // --- A menu canvas, as WindowManager::RenderCanvases draws one ---
    Texture pattern;
    const std::vector<uint8_t> patternPixels = Pattern(128, 96, 96);
    UploadImageTexture(patternPixels.data(), 128, 96, 4, true, true, pattern);
    RenderTarget canvas;
    canvas.Create(512, 384, GL_SRGB8_ALPHA8, false, true);
    DrawUi(ui, canvas, pattern.id);
    Save("ui-canvas", Read(canvas.fbo, canvas.color.id, 512, 384, false), 512, 384);
    EndFrame();
    // Drawn over what is there, without clearing (the canvas is kept between passes).
    glBindFramebuffer(GL_FRAMEBUFFER, canvas.fbo);
    glViewport(0, 0, 512, 384);
    ui.Begin(512, 384, 2.f);
    ui.RectFill({8, 8, 60, 30}, Color(1, 1, 0, 0.5f), 6);
    ui.Text("2x", 14, 30, 16, Color(0, 0, 0, 1));
    ui.End();
    glBindTexture(GL_TEXTURE_2D, canvas.color.id);
    glGenerateMipmap(GL_TEXTURE_2D);
    Save("ui-canvas-again", Read(canvas.fbo, canvas.color.id, 512, 384, false), 512, 384);
    EndFrame();

    // --- The eyes' picture: sky, windows, lasers, hands ---
    const View view = MakeView();
    Target eye = MakeLayer(640, 640, true);
    const auto drawWindows = [&] {
        scene.SetViewProjection(view.viewProjection, view.eye);
        PanelDraw p;
        p.texture = canvas.color.id;
        p.pose = {Quat::Yaw(0.25f), {-0.45f, 0.15f, -1.4f}};
        p.width = 0.8f, p.height = 0.6f, p.cornerRadius = 0.03f;
        scene.Panel(p);
        p.pose = {Quat::Yaw(-0.3f), {0.5f, -0.05f, -1.2f}};
        p.radiusM = 1.2f, p.opacity = 0.7f, p.brightness = 0.8f;
        scene.Panel(p);
        p = {};
        p.texture = canvas.color.id;  // far away: its smaller levels are what shows
        p.pose = {Quat(), {-0.4f, 2.4f, -7.f}};
        p.width = 1.6f, p.height = 1.2f;
        scene.Panel(p);
        p.pose = {Quat(), {0.1f, -0.5f, -1.0f}};  // a hole for a layer behind
        p.width = 0.3f, p.height = 0.2f, p.cornerRadius = 0.04f, p.holePunch = true;
        scene.Panel(p);
        p.pose = {Quat(), {-0.35f, -0.55f, -1.0f}};
        p.holeFromAlpha = true;
        scene.Panel(p);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        scene.Beam({0.15f, -0.25f, -0.2f}, {-0.3f, 0.1f, -1.35f}, 0.008f, Color(0.3f, 0.7f, 1, 0.9f), Color(0.3f, 0.7f, 1, 0.1f));
        scene.Dot({-0.3f, 0.1f, -1.35f}, {0.2f, 0, 1}, 0.03f, Color(1, 1, 1, 0.9f));
        scene.ControllerOrb({Quat(), {0.15f, -0.25f, -0.4f}}, Color(0.2f, 1, 0.6f, 1));
        for (int side = 0; side < 2; side++) input.m_hands[side].active = input.m_hands[side].isHand = true;
        hands.Update(input, 0, true);
        hands.Draw(view.viewProjection, view.eye);
    };
    BeginEye(eye);
    sky.Prepare(Environment::Void, 1);
    BeginEye(eye);
    sky.Draw(view.projection, view.rotation, Environment::Void, 1, 0.9f, 0.7f, 2.5f, Quat::Yaw(0.4f));
    drawWindows();
    Save("eye-void", eye);

    if (!std::getenv("PARITY_SKY") || std::getenv("PARITY_SKY")[0] != '0') {
        for (const auto& [env, name] : {std::pair{Environment::SpaceViolet, "eye-space"}, std::pair{Environment::DayClouds, "eye-clouds"}}) {
            BakeSky(sky, env);
            BeginEye(eye);
            sky.Draw(view.projection, view.rotation, env, 9, 1, 0, 0, Quat());
            drawWindows();
            Save(name, eye);
        }
        // Halfway from one sky to the next.
        sky.Prepare(Environment::SpaceViolet, 100);
        sky.Prepare(Environment::SpaceViolet, 100.2f);
        BeginEye(eye);
        sky.Draw(view.projection, view.rotation, Environment::SpaceViolet, 100.2f, 1, 0, 0, Quat());
        Save("eye-sky-fading", eye);
    }

    // --- Video: a decoder's picture, with padding below it ---
    const int videoW = 256, videoH = 144, bufferH = 160;
    GLuint video = 0, external = 0;
    glGenTextures(1, &video);
    glBindTexture(GL_TEXTURE_2D, video);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, videoW, bufferH);
    const std::vector<uint8_t> videoPixels = Pattern(videoW, bufferH, videoH);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, videoW, bufferH, GL_RGBA, GL_UNSIGNED_BYTE, videoPixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenTextures(1, &external);
    External(external, video);
    VideoCrop crop;
    crop.Set(float(videoW), float(bufferH), 0, 0, float(videoW), float(videoH));
    VideoFoveation foveation;
    foveation.start[0][0] = 0.22f, foveation.start[0][1] = 0.18f, foveation.start[1][0] = 0.14f, foveation.start[1][1] = 0.18f;
    foveation.size = 0.6f;
    foveation.density[0] = foveation.density[1] = 0.5f;

    Target layer = MakeLayer(512, 288, false), large = MakeLayer(768, 432, false);
    glBindFramebuffer(GL_FRAMEBUFFER, layer.fbo);
    scene.BlitExternal(external, layer.width, layer.height, &crop);
    Save("video-plain", layer);
    glBindFramebuffer(GL_FRAMEBUFFER, layer.fbo);
    scene.BlitExternal(external, layer.width, layer.height, &crop, 0, 0, 1, 1, nullptr, 0.6f);
    Save("video-sharpened", layer);
    glBindFramebuffer(GL_FRAMEBUFFER, layer.fbo);
    scene.BlitExternal(external, layer.width, layer.height, &crop, 0, 0, 1, 1, &foveation, 0.4f);
    Save("video-foveated", layer);
    glBindFramebuffer(GL_FRAMEBUFFER, layer.fbo);
    scene.BlitExternal(external, layer.width, layer.height, &crop, 0.25f, 0.2f, 0.75f, 0.9f);
    Save("video-part", layer);
    scene.KeepVideo(external, &crop, videoW, videoH, &foveation, 0.4f, false);
    scene.DrawKept(layer.fbo, layer.width, layer.height);
    Save("video-kept", layer);
    scene.KeepVideo(external, &crop, videoW, videoH, &foveation, 0.4f, true);
    scene.DrawKeptUpscaled(large.fbo, large.width, large.height);
    Save("video-upscaled", large);
    std::vector<int8_t> motion(16 * 9 * 2);
    for (size_t i = 0; i < motion.size(); i++) motion[i] = int8_t(int(Hash(uint32_t(i)) % 160) - 80);
    scene.UploadMotion(motion.data(), 16, 9);
    scene.DrawKeptMoved(layer.fbo, layer.width, layer.height, 0.04f, 0.05f, 1, 1);
    Save("video-moved", layer);
    // A monitor's picture as a panel among the windows.
    BeginEye(eye);
    scene.SetViewProjection(view.viewProjection, view.eye);
    PanelDraw screen;
    screen.source = PanelSource::External;
    screen.texture = external;
    screen.crop = crop;
    screen.pose = {Quat::Yaw(0.1f), {0, 0, -1.1f}};
    screen.width = 1.2f, screen.height = 0.675f, screen.radiusM = 1.5f, screen.cornerRadius = 0.02f;
    scene.Panel(screen);
    glDisable(GL_DEPTH_TEST);
    Save("video-panel", eye);

    // --- A window as a compositor layer of its own ---
    // Without anisotropic filtering from here on: Mesa's software renderers approximate it,
    // differently for OpenGL ES and for Vulkan, even where a picture is copied pixel for pixel
    // (a GPU's is exact there). The windows above were drawn with it.
    glBindTexture(GL_TEXTURE_2D, canvas.color.id);
    glTexParameterf(GL_TEXTURE_2D, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */, 1.f);
    Target window = MakeLayer(512, 384, false);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, canvas.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, window.fbo);
    glBlitFramebuffer(0, 0, 512, 384, 0, 0, 512, 384, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    Save("layer-copied", window);
    glBindFramebuffer(GL_FRAMEBUFFER, window.fbo);
    scene.Blit2DAlpha(canvas.color.id, 512, 384, 0.45f);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    Save("layer-fading", window);
    glBindFramebuffer(GL_FRAMEBUFFER, window.fbo);
    glViewport(0, 0, 512, 384);
    scene.Blit2D(canvas.color.id, 512, 384, 0.2f, 0.1f, 0.9f, 0.8f);
    Save("layer-part", window);
    // The same into an image of the app's own, which is the same way up on both.
    RenderTarget copy;
    copy.Create(512, 384, GL_SRGB8_ALPHA8, false, false);
    glBindFramebuffer(GL_FRAMEBUFFER, copy.fbo);
    glViewport(0, 0, 512, 384);
    scene.Blit2D(canvas.color.id, 512, 384, 0.2f, 0.1f, 0.9f, 0.8f);
    Save("offscreen-part", Read(copy.fbo, copy.color.id, 512, 384, false), 512, 384);
    glBindFramebuffer(GL_FRAMEBUFFER, copy.fbo);
    scene.Blit2DAlpha(canvas.color.id, 512, 384, 0.45f);
    Save("offscreen-fading", Read(copy.fbo, copy.color.id, 512, 384, false), 512, 384);

    // --- Vulkan only: a decoder's NV12 picture as the Steam Frame's decoder hands it over (a
    // dmabuf), checked against what BT.709 says its colours are ---
    if (vulkan) {
        const uint32_t w = 256, h = 144, stride = 256;
        const int fd = memfd_create("nv12", 0);
        const size_t size = size_t(stride) * h * 3 / 2;
        if (fd < 0 || ftruncate(fd, off_t(size)) != 0) Fail("no memory file for a picture");
        uint8_t* data = static_cast<uint8_t*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        // Blocks of one colour each, 16 pixels wide: inside a block, filtering changes nothing.
        const auto colour = [](uint32_t bx, uint32_t by, uint8_t yuv[3]) {
            const uint32_t n = Hash(bx * 131u + by * 7u + 5u);
            yuv[0] = uint8_t(16 + n % 220), yuv[1] = uint8_t(16 + (n >> 8) % 225), yuv[2] = uint8_t(16 + (n >> 16) % 225);
        };
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint8_t yuv[3];
                colour(x / 16, y / 16, yuv);
                data[y * stride + x] = yuv[0];
                data[stride * h + (y / 2) * stride + (x / 2) * 2] = yuv[1];
                data[stride * h + (y / 2) * stride + (x / 2) * 2 + 1] = yuv[2];
            }
        vkgl::Nv12Dmabuf buffer;
        buffer.fd = fd;
        buffer.width = w, buffer.height = h, buffer.stride = stride, buffer.uvOffset = stride * h;
        const uint32_t picture = vkgl::ImportPicture(buffer);
        if (!picture) {
            std::printf("NV12 picture: the device can't import it (not checked)\n");
        } else {
            GLuint shown = 0;
            glGenTextures(1, &shown);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, shown);
            vkgl::SetExternalPicture(shown, picture);
            Target same = MakeLayer(int(w), int(h), false);
            glBindFramebuffer(GL_FRAMEBUFFER, same.fbo);
            scene.BlitExternal(shown, same.width, same.height);
            vkgl::PrepareRelease(same.texture);
            const std::vector<uint8_t> got = Read(same.fbo, same.texture, same.width, same.height, true);
            Save("video-nv12", got, same.width, same.height);
            int worst = 0;
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    if (x % 16 < 3 || x % 16 > 12 || y % 16 < 3 || y % 16 > 12) continue;
                    uint8_t yuv[3];
                    colour(x / 16, y / 16, yuv);
                    // BT.709, narrow range.
                    const double Y = (yuv[0] - 16) / 219.0, Cb = (yuv[1] - 128) / 224.0, Cr = (yuv[2] - 128) / 224.0;
                    const double rgb[3] = {Y + 1.5748 * Cr, Y - 0.1873 * Cb - 0.4681 * Cr, Y + 1.8556 * Cb};
                    for (int c = 0; c < 3; c++) {
                        const int expected = int(std::lround(std::clamp(rgb[c], 0.0, 1.0) * 255.0));
                        worst = std::max(worst, std::abs(expected - int(got[(size_t(y) * w + x) * 4 + c])));
                    }
                }
            std::printf("NV12 picture: colours within %d/255 of BT.709's\n", worst);
            if (worst > 3) g_problems++;
            glDeleteTextures(1, &shown);
            vkgl::ReleasePicture(picture);
            EndFrame();
        }
        munmap(data, size);
        close(fd);
    }

    // --- GPU timing, as the sky's bake and the stream's statistics use it ---
    GLuint timer = 0;
    if (extensions && std::strstr(extensions, "GL_EXT_disjoint_timer_query")) glGenQueries(1, &timer);
    if (timer) {
        glBeginQuery(0x88BF, timer);  // GL_TIME_ELAPSED_EXT
        glBindFramebuffer(GL_FRAMEBUFFER, large.fbo);
        scene.BlitExternal(external, large.width, large.height, &crop, 0, 0, 1, 1, &foveation, 0.5f);
        glEndQuery(0x88BF);
        GLuint available = 0, ns = 0;
        for (int i = 0; i < 200 && !available; i++) {
            EndFrame();
            glGetQueryObjectuiv(timer, GL_QUERY_RESULT_AVAILABLE, &available);
        }
        if (available) glGetQueryObjectuiv(timer, GL_QUERY_RESULT, &ns);
        std::printf("GPU timing: a %dx%d video picture took %.3f ms%s\n", large.width, large.height, ns / 1e6, available ? "" : " (never came back)");
        if (!available || !ns) g_problems++;
    }

    hands.Destroy();
    if (vulkan) {
        vkgl::Shutdown();
        for (auto& [image, memory] : gfx.images) {
            vkDestroyImage(gfx.device, image, nullptr);
            vkFreeMemory(gfx.device, memory, nullptr);
        }
        vkDestroyCommandPool(gfx.device, gfx.pool, nullptr);
        vkDestroyDevice(gfx.device, nullptr);
        if (gfx.messenger) {
            auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(gfx.instance, "vkDestroyDebugUtilsMessengerEXT"));
            if (destroy) destroy(gfx.instance, gfx.messenger, nullptr);
        }
        vkDestroyInstance(gfx.instance, nullptr);
    }
    if (g_problems) std::fprintf(stderr, "gfx-parity: %d problem(s) reported above\n", g_problems);
    // The renderers' destructors would call into a graphics API that is gone.
    std::fflush(nullptr);
    std::_Exit(g_problems ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Comparing two sets of pictures
// ---------------------------------------------------------------------------

int Compare(const std::string& a, const std::string& b) {
    int failed = 0, compared = 0;
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(a))
        if (entry.path().extension() == ".png" && entry.path().filename().string().rfind("differs-", 0) != 0)
            names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    std::printf("%-22s %9s %9s %12s %12s\n", "picture", "largest", "mean", "over 2/255", "over 8/255");
    for (const std::string& name : names) {
        int wa = 0, ha = 0, wb = 0, hb = 0, n = 0;
        stbi_uc* pa = stbi_load((a + "/" + name).c_str(), &wa, &ha, &n, 4);
        stbi_uc* pb = stbi_load((b + "/" + name).c_str(), &wb, &hb, &n, 4);
        if (!pa || !pb || wa != wb || ha != hb) {
            std::printf("%-22s missing or of another size\n", name.c_str());
            failed++;
            continue;
        }
        const size_t pixels = size_t(wa) * ha;
        int largest = 0;
        double sum = 0;
        size_t over2 = 0, over8 = 0;
        for (size_t i = 0; i < pixels; i++) {
            int worst = 0;
            for (int c = 0; c < 4; c++) {
                const int d = std::abs(int(pa[i * 4 + c]) - int(pb[i * 4 + c]));
                worst = std::max(worst, d);
                sum += d;
            }
            largest = std::max(largest, worst);
            over2 += worst > 2;
            over8 += worst > 8;
        }
        const double mean = sum / double(pixels * 4);
        const double share2 = 100.0 * double(over2) / double(pixels), share8 = 100.0 * double(over8) / double(pixels);
        // Alike but for rounding: a level or two in a few pixels (the two APIs' shaders are
        // compiled by different compilers), and nothing visibly off anywhere.
        const bool ok = mean < 0.25 && share2 < 1.0 && share8 < 0.05;
        std::printf("%-22s %9d %9.4f %11.3f%% %11.3f%%  %s\n", name.c_str(), largest, mean, share2, share8, ok ? "" : "DIFFERENT");
        if (!ok || std::getenv("PARITY_DIFFS")) {
            // Where they differ, twenty times as bright.
            std::vector<uint8_t> diff(pixels * 4);
            for (size_t i = 0; i < pixels * 4; i++)
                diff[i] = i % 4 == 3 ? 255 : uint8_t(std::min(255, 20 * std::abs(int(pa[i]) - int(pb[i]))));
            stbi_write_png((b + "/differs-" + name).c_str(), wa, ha, 4, diff.data(), wa * 4);
        }
        failed += !ok;
        compared++;
        stbi_image_free(pa);
        stbi_image_free(pb);
    }
    std::printf("%d pictures compared, %d differ\n", compared, failed);
    return failed || !compared ? 1 : 0;
}

// ---------------------------------------------------------------------------
// The sources: every OpenGL ES call has to be one gl_api.h lists
// ---------------------------------------------------------------------------

int CheckSources() {
    std::set<std::string> listed = {
#define RC_GL_NAME(name) "gl" #name,
        RC_GL_FUNCTIONS(RC_GL_NAME)
#undef RC_GL_NAME
    };
    // Building a program from OpenGL ES sources is gl.cpp's own business, done only on OpenGL ES.
    const std::set<std::string> glOnly = {"glCreateShader", "glShaderSource", "glCompileShader", "glGetShaderiv", "glGetShaderInfoLog", "glDeleteShader",
                                          "glCreateProgram", "glAttachShader", "glLinkProgram", "glGetProgramiv", "glGetProgramInfoLog"};
    const std::regex call(R"(\bgl[A-Z][A-Za-z0-9]*(?=\s*\())");
    int unlisted = 0, files = 0;
    const std::filesystem::path root = RC_APP_SOURCES;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        const std::string path = entry.path().generic_string();
        const std::string extension = entry.path().extension().string();
        if ((extension != ".cpp" && extension != ".h") || path.find("/gfx/vk/") != std::string::npos || path.find("gl_api.h") != std::string::npos) continue;
        std::ifstream in(entry.path());
        std::stringstream text;
        text << in.rdbuf();
        const std::string source = text.str();
        files++;
        std::set<std::string> seen;
        for (std::sregex_iterator it(source.begin(), source.end(), call), end; it != end; ++it) seen.insert(it->str());
        const bool isGlCpp = path.size() >= 10 && path.compare(path.size() - 10, 10, "gfx/gl.cpp") == 0;
        for (const std::string& name : seen) {
            if (listed.count(name) || (isGlCpp && glOnly.count(name))) continue;
            std::printf("%s calls %s, which gfx/gl_api.h doesn't list: on Vulkan it would go nowhere\n", path.c_str(), name.c_str());
            unlisted++;
        }
    }
    std::printf("%d files checked, %d calls not listed\n", files, unlisted);
    return unlisted || !files ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "gl" && argc > 2) return Draw(false, argv[2]);
    if (mode == "vulkan" && argc > 2) return Draw(true, argv[2]);
    if (mode == "compare" && argc > 3) return Compare(argv[2], argv[3]);
    if (mode == "sources") return CheckSources();
    std::fprintf(stderr, "usage: gfx-parity gl|vulkan <folder> | compare <a> <b> | sources\n");
    return 2;
}
