// See vkgl.h. In three parts: the device's side (frames, memory, images, passes, pipelines),
// the OpenGL ES calls themselves (namespace api, in the order of gfx/gl_api.h's list where it
// helps), and what the rest of the app calls directly (vkgl.h).
#define RC_GL_DIRECT  // this file names the OpenGL ES library's functions itself
#include "vkgl.h"

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <thread>
#include <tuple>

#include "rc/platform.h"
#include "vk_shader.h"

#ifndef GL_FRAMEBUFFER_SRGB_EXT
#define GL_FRAMEBUFFER_SRGB_EXT 0x8DB9
#endif
#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif

namespace rv {

// The OpenGL ES library's own functions: what the table holds until vkgl::Init.
static const GlApi kOpenGlEs = {
#define RC_GL_ENTRY(name) &::gl##name,
    RC_GL_FUNCTIONS(RC_GL_ENTRY)
#undef RC_GL_ENTRY
};
GlApi gGl = kOpenGlEs;
static bool g_vulkan = false;
bool GraphicsIsVulkan() { return g_vulkan; }

namespace vkgl {

namespace {

constexpr int kFrames = 3;             // sets of per-frame resources: the GPU is done with one before it comes round again
constexpr VkDeviceSize kChunk = 1 << 20;  // of the per-frame buffer that vertices, uniforms and uploads go through
constexpr int kUnits = 8;
constexpr int kAttributes = 16;
constexpr int kMaxQueries = 32;

template <typename T>
struct Table {
    std::vector<std::unique_ptr<T>> items;
    std::vector<GLuint> unused;
    Table() { items.resize(1); }  // names start at 1
    GLuint Add() {
        if (!unused.empty()) {
            const GLuint id = unused.back();
            unused.pop_back();
            items[id] = std::make_unique<T>();
            return id;
        }
        items.push_back(std::make_unique<T>());
        return GLuint(items.size() - 1);
    }
    T* Get(GLuint id) { return id && id < items.size() ? items[id].get() : nullptr; }
    void Remove(GLuint id) {
        if (!Get(id)) return;
        items[id].reset();
        unused.push_back(id);
    }
};

struct Slice {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    uint8_t* data = nullptr;
};

struct Chunk {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    VkDeviceSize size = 0, used = 0;
};

struct Frame {
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> buffers;
    size_t buffersUsed = 0;
    std::vector<VkFence> fences;
    size_t fencesUsed = 0;
    std::vector<VkDescriptorPool> descriptorPools;
    size_t descriptorPool = 0;
    std::vector<Chunk> chunks;
    size_t chunk = 0;
    std::vector<std::function<void()>> deletions;
};

// How a video picture's YCbCr becomes RGB: part of the sampler, and so of a pipeline's layout.
struct Conversion {
    VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    std::array<uint64_t, 8> key{};
};

// A decoded video picture, imported once.
struct Picture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    Conversion* conversion = nullptr;
    bool ours = false;      // read by this device's queue now, not written by the decoder
    bool imported = false;  // has been ours before
    bool kept = false;      // until ReleasePicture, whether or not a texture shows it
    uint32_t handle = 0;
    uint64_t usedFrame = 0;
    int users = 0;  // textures showing it
#ifdef __ANDROID__
    AHardwareBuffer* buffer = nullptr;
#endif
};

struct Sampling {
    GLint minFilter = GL_NEAREST_MIPMAP_LINEAR, magFilter = GL_LINEAR;
    GLint wrapS = GL_REPEAT, wrapT = GL_REPEAT;
    float anisotropy = 1;
};

struct Texture {
    GLenum target = 0;
    bool owned = true;   // false: someone else's image (WrapImage)
    bool flipY = false;  // its first row is the picture's top
    bool mutableFormat = false;
    bool renderable = false;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    int width = 0, height = 0, levels = 1, layers = 1;
    VkImageView view = VK_NULL_HANDLE;  // for sampling
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    Sampling sampling;
    VkSampler sampler = VK_NULL_HANDLE;  // from `sampling`; VK_NULL_HANDLE: to be looked up
    std::map<uint32_t, VkImageView> attachmentViews;
    // GL_TEXTURE_EXTERNAL_OES
    Picture* picture = nullptr;
    GLuint stand = 0;  // tests: an ordinary texture shown in its place
};

struct Renderbuffer {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    int width = 0, height = 0;
};

struct Framebuffer {
    GLuint colour = 0;  // texture
    int layer = 0, level = 0;
    GLuint depth = 0;  // renderbuffer
    // Asked for before anything was drawn: becomes how the pass starts.
    bool clearColour = false, clearDepth = false, invalidated = false;
    float clearValue[4] = {}, clearDepthValue = 1;
    struct Made {
        VkImageView colour, depth;
        VkFormat colourFormat, depthFormat;
        VkFramebuffer framebuffer;
    };
    std::vector<Made> made;
};

struct Buffer {
    std::vector<uint8_t> data;
    uint64_t version = 1;
    // Where this frame has it.
    uint64_t stagedFrame = 0, stagedVersion = 0;
    Slice slice;
};

struct Attribute {
    bool enabled = false, integer = false;
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLsizei stride = 0;
    size_t offset = 0;
    GLuint buffer = 0;
};

struct VertexArray {
    Attribute attributes[kAttributes];
    GLuint elements = 0;
};

struct Location {
    bool sampler = false;
    int index = 0;  // into the program's uniforms or samplers
};

struct ProgramLayout {
    VkDescriptorSetLayout set = VK_NULL_HANDLE;
    VkPipelineLayout pipeline = VK_NULL_HANDLE;
};

struct Program {
    std::string name;
    TranslatedProgram shaders;
    VkShaderModule vertex = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
    std::vector<Location> locations;
    std::vector<std::string> locationNames;
    std::vector<uint8_t> block;
    bool blockChanged = true;
    std::vector<int> units;  // per sampler: the texture unit it reads
    bool external = false;   // has a video sampler
    std::map<Conversion*, ProgramLayout> layouts;
    std::map<std::string, VkPipeline> pipelines;
    // This frame's uniforms and descriptor set, reused while nothing changed.
    uint64_t blockFrame = 0;
    Slice blockSlice;
    uint64_t setFrame = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::vector<uint64_t> setKey;
};

struct Query {
    bool begun = false, ended = false;
    bool submitted = false;  // the GPU has been handed both readings
};

struct State {
    GLuint program = 0, vertexArray = 0, arrayBuffer = 0, elements = 0, renderbuffer = 0;
    GLuint drawFramebuffer = 0, readFramebuffer = 0;
    int unit = 0;
    struct Unit {
        GLuint texture2D = 0, cube = 0, external = 0;
    } units[kUnits];
    bool blend = false, depthTest = false, cull = false, scissorTest = false, depthMask = true;
    bool rawSrgb = false;  // GL_FRAMEBUFFER_SRGB_EXT switched off
    GLenum depthFunc = GL_LESS, blendSource = GL_ONE, blendDestination = GL_ZERO;
    float blendColour[4] = {}, clearColour[4] = {}, clearDepth = 1;
    GLint viewport[4] = {}, scissor[4] = {};
    GLint unpackAlignment = 4;
};

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};
    bool anisotropy = false, ycbcr = false, formatList = false, foreignQueue = false;
    bool hardwareBuffers = false, dmabufs = false, drmModifiers = false;
    bool timestamps = false;
    bool srgbWriteControl = false;
    VkFormat depthFormat = VK_FORMAT_D16_UNORM;
    std::string cacheDir;
    std::string extensions, renderer, version;

    Frame frames[kFrames];
    int frame = 0;
    uint64_t serial = 1;  // of the frame
    VkCommandBuffer commands = VK_NULL_HANDLE;
    bool recorded = false;

    Table<Texture> textures;
    Table<Renderbuffer> renderbuffers;
    Table<Framebuffer> framebuffers;
    Table<Buffer> buffers;
    Table<VertexArray> vertexArrays;
    Table<Program> programs;
    Table<Query> queries;
    State state;

    // The render pass being recorded.
    struct Pass {
        bool active = false;
        GLuint framebuffer = 0;
        VkImageView colourView = VK_NULL_HANDLE;
        bool raw = false, flip = false, depth = false;
        int width = 0, height = 0;
        VkFormat colourFormat = VK_FORMAT_UNDEFINED, depthFormat = VK_FORMAT_UNDEFINED;
    } pass;
    VkPipeline boundPipeline = VK_NULL_HANDLE;

    std::map<std::tuple<VkFormat, VkFormat, int, int>, VkRenderPass> renderPasses;
    std::map<std::array<int64_t, 6>, VkSampler> samplers;
    std::vector<std::unique_ptr<Conversion>> conversions;
    std::vector<std::unique_ptr<Picture>> pictures;  // ones still imported
    GLuint black2D = 0, blackCube = 0;  // what a sampler reads with no texture bound
    uint32_t nextPicture = 1;
    VkQueryPool queryPool = VK_NULL_HANDLE;
#ifdef __ANDROID__
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID getHardwareBufferProperties = nullptr;
#else
    PFN_vkGetMemoryFdPropertiesKHR getMemoryFdProperties = nullptr;
#endif
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    int pipelinesMade = 0, pipelinesSaved = 0;
    int64_t pipelineMadeNs = 0;
    bool warnedExternal = false, warnedRaw = false, warnedAttributes = false;
    GLuint copyProgram = 0;  // glBlitFramebuffer as a draw (see DrawCopy)
};

Context* g = nullptr;

// ---------------------------------------------------------------------------
// Frames, commands, memory
// ---------------------------------------------------------------------------

bool Check(VkResult result, const char* what) {
    if (result == VK_SUCCESS) return true;
    RC_LOGE("Vulkan: %s failed (%d)", what, int(result));
    return false;
}

uint32_t MemoryType(uint32_t allowed, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < g->memory.memoryTypeCount; i++)
        if ((allowed & (1u << i)) && (g->memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    for (uint32_t i = 0; i < g->memory.memoryTypeCount; i++)
        if (allowed & (1u << i)) return i;
    return 0;
}

void Defer(std::function<void()> destroy) { g->frames[g->frame].deletions.push_back(std::move(destroy)); }

void BeginCommands() {
    Frame& f = g->frames[g->frame];
    if (f.buffersUsed == f.buffers.size()) {
        VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        info.commandPool = f.pool;
        info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        info.commandBufferCount = 1;
        VkCommandBuffer buffer = VK_NULL_HANDLE;
        Check(vkAllocateCommandBuffers(g->device, &info, &buffer), "vkAllocateCommandBuffers");
        f.buffers.push_back(buffer);
    }
    g->commands = f.buffers[f.buffersUsed++];
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(g->commands, &begin);
    g->recorded = false;
    g->boundPipeline = VK_NULL_HANDLE;
}

VkCommandBuffer Commands() {
    g->recorded = true;
    return g->commands;
}

void EndPass() {
    if (!g->pass.active) return;
    vkCmdEndRenderPass(g->commands);
    g->pass.active = false;
}

// Hands what was recorded to the GPU.
void Submit() {
    EndPass();
    if (!g->recorded) return;
    Frame& f = g->frames[g->frame];
    vkEndCommandBuffer(g->commands);
    if (f.fencesUsed == f.fences.size()) {
        VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence = VK_NULL_HANDLE;
        Check(vkCreateFence(g->device, &info, nullptr, &fence), "vkCreateFence");
        f.fences.push_back(fence);
    }
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g->commands;
    Check(vkQueueSubmit(g->queue, 1, &submit, f.fences[f.fencesUsed++]), "vkQueueSubmit");
    for (auto& q : g->queries.items)
        if (q && q->ended) q->submitted = true;
    BeginCommands();
}

// A frame's resources, once the GPU is done with everything that used them.
void Recycle(Frame& f) {
    if (f.fencesUsed) {
        vkWaitForFences(g->device, uint32_t(f.fencesUsed), f.fences.data(), VK_TRUE, UINT64_MAX);
        vkResetFences(g->device, uint32_t(f.fencesUsed), f.fences.data());
        f.fencesUsed = 0;
    }
    vkResetCommandPool(g->device, f.pool, 0);
    f.buffersUsed = 0;
    for (VkDescriptorPool pool : f.descriptorPools) vkResetDescriptorPool(g->device, pool, 0);
    f.descriptorPool = 0;
    // Larger chunks were made for one upload (an atlas): not kept.
    for (size_t i = 0; i < f.chunks.size();) {
        Chunk& c = f.chunks[i];
        c.used = 0;
        if (c.size > kChunk) {
            vkDestroyBuffer(g->device, c.buffer, nullptr);
            vkFreeMemory(g->device, c.memory, nullptr);
            f.chunks.erase(f.chunks.begin() + i);
        } else {
            i++;
        }
    }
    f.chunk = 0;
    std::vector<std::function<void()>> deletions;
    deletions.swap(f.deletions);
    for (auto& d : deletions) d();
}

// Room in this frame's buffer, which the GPU reads vertices, uniforms and uploads from.
Slice Allocate(VkDeviceSize size, VkDeviceSize alignment) {
    Frame& f = g->frames[g->frame];
    if (alignment < 1) alignment = 1;
    for (; f.chunk < f.chunks.size(); f.chunk++) {
        Chunk& c = f.chunks[f.chunk];
        const VkDeviceSize at = (c.used + alignment - 1) / alignment * alignment;
        if (at + size <= c.size) {
            c.used = at + size;
            return {c.buffer, at, c.mapped + at};
        }
    }
    Chunk c;
    c.size = std::max(kChunk, size);
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = c.size;
    info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    Check(vkCreateBuffer(g->device, &info, nullptr, &c.buffer), "vkCreateBuffer");
    VkMemoryRequirements needs{};
    vkGetBufferMemoryRequirements(g->device, c.buffer, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex =
        MemoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    Check(vkAllocateMemory(g->device, &allocate, nullptr, &c.memory), "vkAllocateMemory");
    vkBindBufferMemory(g->device, c.buffer, c.memory, 0);
    void* mapped = nullptr;
    Check(vkMapMemory(g->device, c.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
    c.mapped = static_cast<uint8_t*>(mapped);
    c.used = size;
    f.chunks.push_back(c);
    f.chunk = f.chunks.size() - 1;
    return {c.buffer, 0, c.mapped};
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------

struct LayoutUse {
    VkAccessFlags access;
    VkPipelineStageFlags stages;
};

LayoutUse UseOf(VkImageLayout layout) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return {VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return {VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return {VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return {VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT};
        default: return {0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT};
    }
}

void Barrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, LayoutUse before, uint32_t firstLevel = 0,
             uint32_t levels = VK_REMAINING_MIP_LEVELS) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    const LayoutUse after = UseOf(to);
    barrier.srcAccessMask = before.access;
    barrier.dstAccessMask = after.access;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, firstLevel, levels, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(Commands(), before.stages, after.stages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// The whole image to `layout`. discard: what it holds isn't needed (only said to the driver when
// the image is a single picture: of a cube map or a mip chain, the other parts are).
void SetLayout(Texture& t, VkImageLayout layout, bool discard = false) {
    if (t.layout == layout || !t.image) return;
    EndPass();
    const bool forget = discard && t.levels == 1 && t.layers == 1;
    Barrier(t.image, VK_IMAGE_ASPECT_COLOR_BIT, forget ? VK_IMAGE_LAYOUT_UNDEFINED : t.layout, layout, UseOf(t.layout));
    t.layout = layout;
}

struct FormatInfo {
    VkFormat format;
    int bytes;  // per pixel, of an upload
};

bool FormatOf(GLenum internal, FormatInfo& out) {
    switch (internal) {
        case GL_R8: out = {VK_FORMAT_R8_UNORM, 1}; return true;
        case GL_RG8: out = {VK_FORMAT_R8G8_UNORM, 2}; return true;
        case GL_RG8_SNORM: out = {VK_FORMAT_R8G8_SNORM, 2}; return true;
        case GL_RGBA8: out = {VK_FORMAT_R8G8B8A8_UNORM, 4}; return true;
        case GL_SRGB8_ALPHA8: out = {VK_FORMAT_R8G8B8A8_SRGB, 4}; return true;
        case GL_RGBA16F: out = {VK_FORMAT_R16G16B16A16_SFLOAT, 8}; return true;
    }
    return false;
}

// The same bytes without the sRGB curve, or VK_FORMAT_UNDEFINED.
VkFormat UnormOf(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        default: return VK_FORMAT_UNDEFINED;
    }
}

VkImageView MakeView(VkImage image, VkImageViewType type, VkFormat format, VkImageAspectFlags aspect, uint32_t level, uint32_t levels,
                     uint32_t layer, uint32_t layers, const void* next = nullptr) {
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.pNext = next;
    info.image = image;
    info.viewType = type;
    info.format = format;
    info.subresourceRange = {aspect, level, levels, layer, layers};
    VkImageView view = VK_NULL_HANDLE;
    Check(vkCreateImageView(g->device, &info, nullptr, &view), "vkCreateImageView");
    return view;
}

// One level of one layer, to draw into. raw: without the sRGB curve.
VkImageView AttachmentView(Texture& t, int layer, int level, bool raw) {
    const uint32_t key = uint32_t(layer) << 8 | uint32_t(level) << 1 | (raw ? 1 : 0);
    const auto it = t.attachmentViews.find(key);
    if (it != t.attachmentViews.end()) return it->second;
    const VkImageView view = MakeView(t.image, VK_IMAGE_VIEW_TYPE_2D, raw ? UnormOf(t.format) : t.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                      uint32_t(level), 1, uint32_t(layer), 1);
    t.attachmentViews[key] = view;
    return view;
}

// What the device made for framebuffers from these views is of no use any more.
void ForgetFramebuffers(VkImageView view) {
    for (auto& fb : g->framebuffers.items) {
        if (!fb) continue;
        for (size_t i = 0; i < fb->made.size();) {
            if (fb->made[i].colour == view || fb->made[i].depth == view) {
                const VkFramebuffer framebuffer = fb->made[i].framebuffer;
                const VkDevice device = g->device;
                Defer([device, framebuffer] { vkDestroyFramebuffer(device, framebuffer, nullptr); });
                fb->made.erase(fb->made.begin() + i);
            } else {
                i++;
            }
        }
    }
}

void ReleasePictureUse(Picture* p);

// Lets go of everything the texture has on the device; the name stays.
void ClearTexture(Texture& t) {
    EndPass();
    const VkDevice device = g->device;
    for (auto& [key, view] : t.attachmentViews) {
        ForgetFramebuffers(view);
        const VkImageView v = view;
        Defer([device, v] { vkDestroyImageView(device, v, nullptr); });
    }
    t.attachmentViews.clear();
    if (t.view) {
        const VkImageView v = t.view;
        Defer([device, v] { vkDestroyImageView(device, v, nullptr); });
    }
    if (t.owned && t.image) {
        const VkImage image = t.image;
        const VkDeviceMemory memory = t.memory;
        Defer([device, image, memory] {
            vkDestroyImage(device, image, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
    }
    if (t.picture) ReleasePictureUse(t.picture);
    t.picture = nullptr;
    t.view = VK_NULL_HANDLE;
    t.image = VK_NULL_HANDLE;
    t.memory = VK_NULL_HANDLE;
    t.layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool CreateStorage(Texture& t, VkFormat format, int width, int height, int levels, bool cube) {
    ClearTexture(t);
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(g->gpu, format, &properties);
    t.renderable = (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    t.format = format;
    t.width = width;
    t.height = height;
    t.levels = levels;
    t.layers = cube ? 6 : 1;
    t.owned = true;
    const VkFormat unorm = UnormOf(format);
    t.mutableFormat = unorm != VK_FORMAT_UNDEFINED && t.renderable;

    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    const VkFormat formats[2] = {format, unorm};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    list.viewFormatCount = 2;
    list.pViewFormats = formats;
    if (t.mutableFormat) {
        info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (g->formatList) info.pNext = &list;
    }
    if (cube) info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {uint32_t(width), uint32_t(height), 1};
    info.mipLevels = uint32_t(levels);
    info.arrayLayers = uint32_t(t.layers);
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (t.renderable ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!Check(vkCreateImage(g->device, &info, nullptr, &t.image), "vkCreateImage")) return false;
    VkMemoryRequirements needs{};
    vkGetImageMemoryRequirements(g->device, t.image, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = MemoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!Check(vkAllocateMemory(g->device, &allocate, nullptr, &t.memory), "vkAllocateMemory (image)")) return false;
    vkBindImageMemory(g->device, t.image, t.memory, 0);
    t.view = MakeView(t.image, cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, format, VK_IMAGE_ASPECT_COLOR_BIT, 0,
                      uint32_t(levels), 0, uint32_t(t.layers));
    t.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

VkSamplerAddressMode Wrap(GLint mode) {
    switch (mode) {
        case GL_CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case GL_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

VkSampler SamplerOf(Texture& t) {
    if (t.sampler) return t.sampler;
    const Sampling& s = t.sampling;
    const bool mipmapped = s.minFilter != GL_NEAREST && s.minFilter != GL_LINEAR;
    const float anisotropy = g->anisotropy && mipmapped ? std::min(s.anisotropy, g->properties.limits.maxSamplerAnisotropy) : 1.f;
    const std::array<int64_t, 6> key = {s.minFilter, s.magFilter, s.wrapS, s.wrapT, int64_t(anisotropy * 16), t.target == GL_TEXTURE_CUBE_MAP};
    const auto it = g->samplers.find(key);
    if (it != g->samplers.end()) return t.sampler = it->second;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = s.magFilter == GL_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.minFilter = s.minFilter == GL_NEAREST || s.minFilter == GL_NEAREST_MIPMAP_NEAREST || s.minFilter == GL_NEAREST_MIPMAP_LINEAR
                         ? VK_FILTER_NEAREST
                         : VK_FILTER_LINEAR;
    info.mipmapMode = s.minFilter == GL_LINEAR_MIPMAP_LINEAR || s.minFilter == GL_NEAREST_MIPMAP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                                                         : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    // A cube map's edges are filtered across its faces whatever the wrap mode says, as on OpenGL ES 3.
    info.addressModeU = t.target == GL_TEXTURE_CUBE_MAP ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : Wrap(s.wrapS);
    info.addressModeV = t.target == GL_TEXTURE_CUBE_MAP ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : Wrap(s.wrapT);
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.anisotropyEnable = anisotropy > 1.f;
    info.maxAnisotropy = anisotropy;
    info.minLod = 0;
    info.maxLod = mipmapped ? VK_LOD_CLAMP_NONE : 0.25f;  // without mipmapping: the first level only
    VkSampler sampler = VK_NULL_HANDLE;
    Check(vkCreateSampler(g->device, &info, nullptr, &sampler), "vkCreateSampler");
    g->samplers[key] = sampler;
    return t.sampler = sampler;
}

// ---------------------------------------------------------------------------
// Video pictures
// ---------------------------------------------------------------------------

Conversion* ConversionFor(const VkSamplerYcbcrConversionCreateInfo& create, VkFormatFeatureFlags features, uint64_t externalFormat) {
    const bool linearChroma = (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0;
    const bool linear = linearChroma || (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_SEPARATE_RECONSTRUCTION_FILTER_BIT);
    const std::array<uint64_t, 8> key = {uint64_t(create.format),
                                         externalFormat,
                                         uint64_t(create.ycbcrModel),
                                         uint64_t(create.ycbcrRange),
                                         uint64_t(create.xChromaOffset) << 8 | uint64_t(create.yChromaOffset),
                                         uint64_t(create.components.r) << 24 | uint64_t(create.components.g) << 16 |
                                             uint64_t(create.components.b) << 8 | uint64_t(create.components.a),
                                         linearChroma,
                                         linear};
    for (auto& c : g->conversions)
        if (c->key == key) return c.get();
    auto c = std::make_unique<Conversion>();
    c->key = key;
    VkSamplerYcbcrConversionCreateInfo info = create;
    info.chromaFilter = linearChroma ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    if (!Check(vkCreateSamplerYcbcrConversion(g->device, &info, nullptr, &c->conversion), "vkCreateSamplerYcbcrConversion")) return nullptr;
    VkSamplerYcbcrConversionInfo use{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    use.conversion = c->conversion;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.pNext = &use;
    sampler.magFilter = sampler.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.maxAnisotropy = 1;
    if (!Check(vkCreateSampler(g->device, &sampler, nullptr, &c->sampler), "vkCreateSampler (video)")) return nullptr;
    RC_LOGI("Vulkan: video pictures as format %d%s, colour model %d, range %d, %s", int(create.format),
            externalFormat ? " (the decoder's own)" : "", int(create.ycbcrModel), int(create.ycbcrRange),
            linear ? "filtered" : "unfiltered: the device can't filter this format");
    g->conversions.push_back(std::move(c));
    return g->conversions.back().get();
}

uint32_t ForeignQueue() { return g->foreignQueue ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL; }

// The picture is the decoder's to write between showings: it is taken over for reading, and
// given back when another one is shown.
void TakePicture(Picture& p) {
    if (p.ours) return;
    EndPass();
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = p.imported ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = ForeignQueue();
    barrier.dstQueueFamilyIndex = g->family;
    barrier.image = p.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(Commands(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &barrier);
    p.ours = p.imported = true;
}

void ReturnPicture(Picture& p) {
    if (!p.ours) return;
    EndPass();
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = g->family;
    barrier.dstQueueFamilyIndex = ForeignQueue();
    barrier.image = p.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(Commands(), VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &barrier);
    p.ours = false;
}

void ReleasePictureUse(Picture* p) {
    if (--p->users <= 0) {
        p->users = 0;
        ReturnPicture(*p);
    }
}

void DestroyPicture(Picture& p) {
    const VkDevice device = g->device;
    const VkImage image = p.image;
    const VkImageView view = p.view;
    const VkDeviceMemory memory = p.memory;
#ifdef __ANDROID__
    AHardwareBuffer* buffer = p.buffer;
#endif
    Defer([=] {
        if (view) vkDestroyImageView(device, view, nullptr);
        if (image) vkDestroyImage(device, image, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
#ifdef __ANDROID__
        if (buffer) AHardwareBuffer_release(buffer);
#endif
    });
}

void ShowPicture(Texture& t, Picture* p) {
    if (t.picture == p) {
        if (p) TakePicture(*p);  // the decoder wrote it again in between
        return;
    }
    if (t.picture) ReleasePictureUse(t.picture);
    t.picture = p;
    if (!p) return;
    p->users++;
    p->usedFrame = g->serial;
    TakePicture(*p);
}

// ---------------------------------------------------------------------------
// Render passes and pipelines
// ---------------------------------------------------------------------------

enum { kLoad = 0, kClear = 1, kDontCare = 2 };

VkRenderPass RenderPass(VkFormat colour, VkFormat depth, int colourLoad, int depthLoad) {
    const auto key = std::make_tuple(colour, depth, colourLoad, depth == VK_FORMAT_UNDEFINED ? 0 : depthLoad);
    const auto it = g->renderPasses.find(key);
    if (it != g->renderPasses.end()) return it->second;
    const VkAttachmentLoadOp ops[] = {VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_DONT_CARE};
    VkAttachmentDescription attachments[2] = {};
    attachments[0].format = colour;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = ops[colourLoad];
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1] = attachments[0];
    attachments[1].format = depth;
    attachments[1].loadOp = ops[depthLoad];
    attachments[1].initialLayout = attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference colourReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference depthReference{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colourReference;
    if (depth != VK_FORMAT_UNDEFINED) subpass.pDepthStencilAttachment = &depthReference;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = depth != VK_FORMAT_UNDEFINED ? 2 : 1;
    info.pAttachments = attachments;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    VkRenderPass pass = VK_NULL_HANDLE;
    Check(vkCreateRenderPass(g->device, &info, nullptr, &pass), "vkCreateRenderPass");
    g->renderPasses[key] = pass;
    return pass;
}

Framebuffer* DrawFramebuffer() { return g->framebuffers.Get(g->state.drawFramebuffer); }

// Starts (or keeps) the pass that draws into framebuffer `id`.
bool EnsurePass(GLuint id) {
    Framebuffer* fb = g->framebuffers.Get(id);
    Texture* colour = fb ? g->textures.Get(fb->colour) : nullptr;
    if (!colour || !colour->image || !colour->renderable) return false;
    bool raw = g->state.rawSrgb && UnormOf(colour->format) != VK_FORMAT_UNDEFINED;
    if (raw && !colour->mutableFormat) {
        if (!g->warnedRaw) RC_LOGW("Vulkan: an sRGB image that can't be written to as it is; its colours will be off");
        g->warnedRaw = true;
        raw = false;
    }
    const VkImageView view = AttachmentView(*colour, fb->layer, fb->level, raw);
    if (g->pass.active && g->pass.framebuffer == id && g->pass.colourView == view) return true;
    EndPass();

    Renderbuffer* depth = g->renderbuffers.Get(fb->depth);
    if (depth && !depth->image) depth = nullptr;
    const int width = std::max(1, colour->width >> fb->level), height = std::max(1, colour->height >> fb->level);
    const int colourLoad = fb->clearColour ? kClear : fb->invalidated ? kDontCare : kLoad;
    const int depthLoad = fb->clearDepth ? kClear : kLoad;
    SetLayout(*colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colourLoad != kLoad);
    const VkFormat colourFormat = raw ? UnormOf(colour->format) : colour->format;
    const VkFormat depthFormat = depth ? depth->format : VK_FORMAT_UNDEFINED;
    const VkRenderPass renderPass = RenderPass(colourFormat, depthFormat, colourLoad, depthLoad);

    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    const VkImageView depthView = depth ? depth->view : VK_NULL_HANDLE;
    for (const auto& made : fb->made)
        if (made.colour == view && made.depth == depthView && made.colourFormat == colourFormat && made.depthFormat == depthFormat)
            framebuffer = made.framebuffer;
    if (!framebuffer) {
        const VkImageView views[2] = {view, depthView};
        VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        info.renderPass = renderPass;
        info.attachmentCount = depth ? 2 : 1;
        info.pAttachments = views;
        info.width = uint32_t(depth ? std::min(width, depth->width) : width);
        info.height = uint32_t(depth ? std::min(height, depth->height) : height);
        info.layers = 1;
        if (!Check(vkCreateFramebuffer(g->device, &info, nullptr, &framebuffer), "vkCreateFramebuffer")) return false;
        fb->made.push_back({view, depthView, colourFormat, depthFormat, framebuffer});
    }
    VkClearValue clears[2] = {};
    std::memcpy(clears[0].color.float32, fb->clearValue, sizeof(fb->clearValue));
    clears[1].depthStencil = {fb->clearDepthValue, 0};
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = renderPass;
    begin.framebuffer = framebuffer;
    begin.renderArea.extent = {uint32_t(width), uint32_t(height)};
    begin.clearValueCount = depth ? 2 : 1;
    begin.pClearValues = clears;
    vkCmdBeginRenderPass(Commands(), &begin, VK_SUBPASS_CONTENTS_INLINE);
    fb->clearColour = fb->clearDepth = fb->invalidated = false;
    g->pass = {true, id, view, raw, colour->flipY, depth != nullptr, width, height, colourFormat, depthFormat};
    return true;
}

// A clear asked for with nothing drawn after it still has to happen.
void SettleClears(GLuint id) {
    Framebuffer* fb = g->framebuffers.Get(id);
    if (!fb) return;
    if (fb->clearColour || fb->clearDepth) EnsurePass(id);
    fb->invalidated = false;
}

VkBlendFactor Factor(GLenum factor) {
    switch (factor) {
        case GL_ZERO: return VK_BLEND_FACTOR_ZERO;
        case GL_ONE: return VK_BLEND_FACTOR_ONE;
        case GL_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GL_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GL_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case GL_CONSTANT_ALPHA: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case GL_ONE_MINUS_CONSTANT_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        case GL_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case GL_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    }
    return VK_BLEND_FACTOR_ONE;
}

VkCompareOp Compare(GLenum function) {
    switch (function) {
        case GL_NEVER: return VK_COMPARE_OP_NEVER;
        case GL_LESS: return VK_COMPARE_OP_LESS;
        case GL_EQUAL: return VK_COMPARE_OP_EQUAL;
        case GL_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case GL_GREATER: return VK_COMPARE_OP_GREATER;
        case GL_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
        case GL_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    }
    return VK_COMPARE_OP_ALWAYS;
}

int TypeSize(GLenum type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE: return 1;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        default: return 4;
    }
}

VkFormat AttributeFormat(const Attribute& a) {
    const int n = std::clamp(a.size, 1, 4) - 1;
    if (a.type == GL_FLOAT) {
        const VkFormat formats[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
        return formats[n];
    }
    if (a.type == GL_SHORT && a.integer) {
        const VkFormat formats[] = {VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT};
        return formats[n];
    }
    if (a.type == GL_UNSIGNED_SHORT && a.integer) {
        const VkFormat formats[] = {VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT};
        return formats[n];
    }
    if (a.type == GL_INT && a.integer) {
        const VkFormat formats[] = {VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT};
        return formats[n];
    }
    if (a.type == GL_UNSIGNED_BYTE) {
        const VkFormat formats[] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
        return formats[n];
    }
    return VK_FORMAT_UNDEFINED;
}

// The program's bindings for a kind of video picture (none: no video sampler, or a stand-in).
ProgramLayout* LayoutFor(Program& p, Conversion* conversion) {
    const auto it = p.layouts.find(conversion);
    if (it != p.layouts.end()) return &it->second;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    if (p.shaders.blockSize) {
        VkDescriptorSetLayoutBinding b{};
        b.binding = kBlockBinding;
        b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings.push_back(b);
    }
    for (const ShaderSampler& s : p.shaders.samplers) {
        VkDescriptorSetLayoutBinding b{};
        b.binding = uint32_t(s.binding);
        b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        // A sampler that converts from YCbCr has to be part of the layout.
        if (s.kind == SamplerKind::External && conversion) b.pImmutableSamplers = &conversion->sampler;
        bindings.push_back(b);
    }
    ProgramLayout layout;
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.bindingCount = uint32_t(bindings.size());
    set.pBindings = bindings.data();
    if (!Check(vkCreateDescriptorSetLayout(g->device, &set, nullptr, &layout.set), "vkCreateDescriptorSetLayout")) return nullptr;
    VkPipelineLayoutCreateInfo pipeline{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline.setLayoutCount = 1;
    pipeline.pSetLayouts = &layout.set;
    if (!Check(vkCreatePipelineLayout(g->device, &pipeline, nullptr, &layout.pipeline), "vkCreatePipelineLayout")) return nullptr;
    return &(p.layouts[conversion] = layout);
}

template <typename T>
void Append(std::string& key, const T& value) {
    key.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

VkPipeline PipelineFor(Program& p, Conversion* conversion, ProgramLayout& layout, const VertexArray& vao, GLenum mode) {
    const State& s = g->state;
    const bool depthTest = s.depthTest && g->pass.depth;
    const bool depthWrite = depthTest && s.depthMask;
    VkVertexInputBindingDescription bindings[kAttributes];
    VkVertexInputAttributeDescription attributes[kAttributes];
    uint32_t count = 0;
    std::string key;
    Append(key, conversion);
    Append(key, g->pass.colourFormat);
    Append(key, g->pass.depthFormat);
    Append(key, mode);
    Append(key, std::array<uint8_t, 6>{s.blend, depthTest, depthWrite, s.cull, g->pass.flip, 0});
    Append(key, s.blend ? s.blendSource : 0);
    Append(key, s.blend ? s.blendDestination : 0);
    Append(key, depthTest ? s.depthFunc : 0);
    for (const ShaderAttribute& a : p.shaders.attributes) {
        if (a.location < 0 || a.location >= kAttributes || count >= kAttributes) continue;
        const Attribute& in = vao.attributes[a.location];
        const VkFormat format = AttributeFormat(in);
        if (!in.enabled || format == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
        const uint32_t stride = in.stride ? uint32_t(in.stride) : uint32_t(in.size * TypeSize(in.type));
        bindings[count] = {count, stride, VK_VERTEX_INPUT_RATE_VERTEX};
        attributes[count] = {uint32_t(a.location), count, format, 0};
        Append(key, std::array<uint32_t, 3>{uint32_t(a.location), uint32_t(format), stride});
        count++;
    }
    const auto it = p.pipelines.find(key);
    if (it != p.pipelines.end()) return it->second;

    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = p.vertex;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = p.fragment;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    input.vertexBindingDescriptionCount = count;
    input.pVertexBindingDescriptions = bindings;
    input.vertexAttributeDescriptionCount = count;
    input.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = mode == GL_TRIANGLE_STRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = s.cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    // OpenGL's front faces are counter-clockwise with y up. Rows are stored the way OpenGL has
    // them unless the image is flipped, and Vulkan's y points down them: the other way round.
    raster.frontFace = g->pass.flip ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = depthTest;
    depth.depthWriteEnable = depthWrite;
    depth.depthCompareOp = Compare(s.depthFunc);
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = s.blend;
    attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = Factor(s.blendSource);
    attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = Factor(s.blendDestination);
    attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 3;
    dynamic.pDynamicStates = dynamics;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout.pipeline;
    info.renderPass = RenderPass(g->pass.colourFormat, g->pass.depthFormat, kLoad, kLoad);
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (!Check(vkCreateGraphicsPipelines(g->device, g->pipelineCache, 1, &info, nullptr, &pipeline), "vkCreateGraphicsPipelines"))
        RC_LOGE("Vulkan: no pipeline for %s", p.name.c_str());
    p.pipelines[key] = pipeline;
    g->pipelinesMade++;
    g->pipelineMadeNs = rc::NowNs();
    return pipeline;
}

Slice Stage(Buffer& b) {
    if (b.stagedFrame != g->serial || b.stagedVersion != b.version) {
        b.slice = Allocate(std::max<size_t>(b.data.size(), 4), 16);
        std::memcpy(b.slice.data, b.data.data(), b.data.size());
        b.stagedFrame = g->serial;
        b.stagedVersion = b.version;
    }
    return b.slice;
}

VkDescriptorSet AllocateSet(VkDescriptorSetLayout layout) {
    Frame& f = g->frames[g->frame];
    for (;; f.descriptorPool++) {
        if (f.descriptorPool == f.descriptorPools.size()) {
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 256}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512}};
            VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            info.maxSets = 256;
            info.poolSizeCount = 2;
            info.pPoolSizes = sizes;
            VkDescriptorPool pool = VK_NULL_HANDLE;
            if (!Check(vkCreateDescriptorPool(g->device, &info, nullptr, &pool), "vkCreateDescriptorPool")) return VK_NULL_HANDLE;
            f.descriptorPools.push_back(pool);
        }
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = f.descriptorPools[f.descriptorPool];
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(g->device, &allocate, &set) == VK_SUCCESS) return set;
    }
}

VkRect2D ScissorRect() {
    const State& s = g->state;
    const int width = g->pass.width, height = g->pass.height;
    if (!s.scissorTest) return {{0, 0}, {uint32_t(width), uint32_t(height)}};
    const int x0 = std::clamp(s.scissor[0], 0, width), x1 = std::clamp(s.scissor[0] + s.scissor[2], 0, width);
    int y0 = std::clamp(s.scissor[1], 0, height), y1 = std::clamp(s.scissor[1] + s.scissor[3], 0, height);
    if (g->pass.flip) {
        const int top = height - y1;
        y1 = height - y0;
        y0 = top;
    }
    return {{x0, y0}, {uint32_t(std::max(0, x1 - x0)), uint32_t(std::max(0, y1 - y0))}};
}

// What a sampler of the program reads now.
struct Sampled {
    Texture* texture = nullptr;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    Conversion* conversion = nullptr;
};

bool Resolve(const Program& p, size_t index, Sampled& out) {
    const ShaderSampler& s = p.shaders.samplers[index];
    const int unit = std::clamp(p.units[index], 0, kUnits - 1);
    const State::Unit& u = g->state.units[unit];
    if (s.kind == SamplerKind::External) {
        Texture* t = g->textures.Get(u.external);
        if (t && t->picture && t->picture->view) {
            out = {nullptr, t->picture->view, t->picture->conversion->sampler, t->picture->conversion};
            t->picture->usedFrame = g->serial;
            return true;
        }
        Texture* stand = t ? g->textures.Get(t->stand) : nullptr;
        if (stand && stand->view) {
            stand->sampling = t->sampling;
            stand->sampler = VK_NULL_HANDLE;
            out = {stand, stand->view, SamplerOf(*stand), nullptr};
            return true;
        }
        return false;  // no picture yet
    }
    Texture* t = g->textures.Get(s.kind == SamplerKind::Cube ? u.cube : u.texture2D);
    if (!t || !t->view) t = g->textures.Get(s.kind == SamplerKind::Cube ? g->blackCube : g->black2D);
    if (!t || !t->view) return false;
    out = {t, t->view, SamplerOf(*t), nullptr};
    return true;
}

// Everything a draw needs bound. False: nothing can be drawn.
bool PrepareDraw(GLenum mode, const Buffer** elements) {
    State& s = g->state;
    Program* p = g->programs.Get(s.program);
    Framebuffer* fb = DrawFramebuffer();
    static const VertexArray kNoArrays;
    const VertexArray* vao = g->vertexArrays.Get(s.vertexArray);
    if (!vao) vao = &kNoArrays;
    if (!p || !p->vertex || !fb) return false;
    if (s.viewport[2] <= 0 || s.viewport[3] <= 0) return false;

    Sampled sampled[kUnits];
    const size_t samplers = std::min<size_t>(p->shaders.samplers.size(), kUnits);
    Conversion* conversion = nullptr;
    for (size_t i = 0; i < samplers; i++) {
        if (!Resolve(*p, i, sampled[i])) {
            if (!g->warnedExternal) RC_LOGW("Vulkan: %s drawn before its video picture arrived; skipped", p->name.c_str());
            g->warnedExternal = true;
            return false;
        }
        if (sampled[i].conversion) conversion = sampled[i].conversion;
        // Read from: not while it is being drawn into (a pass in between ends here).
        if (sampled[i].texture) SetLayout(*sampled[i].texture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (!EnsurePass(s.drawFramebuffer)) return false;
    ProgramLayout* layout = LayoutFor(*p, conversion);
    if (!layout) return false;
    const VkPipeline pipeline = PipelineFor(*p, conversion, *layout, *vao, mode);
    if (!pipeline) {
        if (!g->warnedAttributes) RC_LOGW("Vulkan: %s can't be drawn (a vertex attribute it reads isn't set up, or its pipeline failed)", p->name.c_str());
        g->warnedAttributes = true;
        return false;
    }
    const VkCommandBuffer cmd = Commands();
    if (pipeline != g->boundPipeline) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        g->boundPipeline = pipeline;
    }
    const float height = float(g->pass.height);
    const VkViewport viewport = {float(s.viewport[0]),
                                 g->pass.flip ? height - float(s.viewport[1]) : float(s.viewport[1]),
                                 float(s.viewport[2]),
                                 g->pass.flip ? -float(s.viewport[3]) : float(s.viewport[3]),
                                 0,
                                 1};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    const VkRect2D scissor = ScissorRect();
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdSetBlendConstants(cmd, s.blendColour);

    // Uniforms.
    uint32_t dynamicOffset = 0;
    if (p->shaders.blockSize) {
        if (p->shaders.fragCoordOffset >= 0) {
            const float fragY[2] = {g->pass.flip ? height : 0.f, g->pass.flip ? -1.f : 1.f};
            if (std::memcmp(p->block.data() + p->shaders.fragCoordOffset, fragY, sizeof(fragY)) != 0) {
                std::memcpy(p->block.data() + p->shaders.fragCoordOffset, fragY, sizeof(fragY));
                p->blockChanged = true;
            }
        }
        if (p->blockChanged || p->blockFrame != g->serial) {
            p->blockSlice = Allocate(p->block.size(), std::max<VkDeviceSize>(g->properties.limits.minUniformBufferOffsetAlignment, 16));
            std::memcpy(p->blockSlice.data, p->block.data(), p->block.size());
            p->blockFrame = g->serial;
            p->blockChanged = false;
        }
        dynamicOffset = uint32_t(p->blockSlice.offset);
    }
    std::vector<uint64_t> key;
    key.push_back(uint64_t(reinterpret_cast<uintptr_t>(layout)));
    key.push_back(uint64_t(p->blockSlice.buffer));
    for (size_t i = 0; i < samplers; i++) {
        key.push_back(uint64_t(sampled[i].view));
        key.push_back(uint64_t(sampled[i].sampler));
    }
    if (p->setFrame != g->serial || key != p->setKey) {
        p->set = AllocateSet(layout->set);
        if (!p->set) return false;
        VkWriteDescriptorSet writes[kUnits + 1];
        VkDescriptorImageInfo images[kUnits];
        VkDescriptorBufferInfo block{p->blockSlice.buffer, 0, VkDeviceSize(p->shaders.blockSize)};
        uint32_t count = 0;
        if (p->shaders.blockSize) {
            writes[count] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[count].dstSet = p->set;
            writes[count].dstBinding = kBlockBinding;
            writes[count].descriptorCount = 1;
            writes[count].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            writes[count].pBufferInfo = &block;
            count++;
        }
        for (size_t i = 0; i < samplers; i++) {
            images[i] = {sampled[i].sampler, sampled[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[count] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[count].dstSet = p->set;
            writes[count].dstBinding = uint32_t(p->shaders.samplers[i].binding);
            writes[count].descriptorCount = 1;
            writes[count].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[count].pImageInfo = &images[i];
            count++;
        }
        if (count) vkUpdateDescriptorSets(g->device, count, writes, 0, nullptr);
        p->setFrame = g->serial;
        p->setKey = key;
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout->pipeline, 0, 1, &p->set, p->shaders.blockSize ? 1 : 0, &dynamicOffset);

    // Vertices.
    uint32_t binding = 0;
    for (const ShaderAttribute& a : p->shaders.attributes) {
        if (a.location < 0 || a.location >= kAttributes) continue;
        const Attribute& in = vao->attributes[a.location];
        Buffer* buffer = g->buffers.Get(in.buffer);
        if (!buffer || buffer->data.empty()) return false;
        const Slice slice = Stage(*buffer);
        const VkDeviceSize offset = slice.offset + in.offset;
        vkCmdBindVertexBuffers(cmd, binding++, 1, &slice.buffer, &offset);
    }
    if (elements) {
        Buffer* buffer = g->buffers.Get(g->vertexArrays.Get(s.vertexArray) ? vao->elements : s.elements);
        if (!buffer || buffer->data.empty()) return false;
        *elements = buffer;
    }
    return true;
}

void DeleteProgramNow(Program& p) {
    const VkDevice device = g->device;
    const VkShaderModule vertex = p.vertex, fragment = p.fragment;
    std::vector<VkPipeline> pipelines;
    for (auto& [key, pipeline] : p.pipelines) pipelines.push_back(pipeline);
    std::vector<ProgramLayout> layouts;
    for (auto& [conversion, layout] : p.layouts) layouts.push_back(layout);
    Defer([=] {
        for (VkPipeline pipeline : pipelines)
            if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
        for (const ProgramLayout& layout : layouts) {
            vkDestroyPipelineLayout(device, layout.pipeline, nullptr);
            vkDestroyDescriptorSetLayout(device, layout.set, nullptr);
        }
        if (vertex) vkDestroyShaderModule(device, vertex, nullptr);
        if (fragment) vkDestroyShaderModule(device, fragment, nullptr);
    });
}

// ---------------------------------------------------------------------------
// The pipeline cache: what the driver compiled, kept for the next start
// ---------------------------------------------------------------------------

std::string PipelineCachePath() { return g->cacheDir.empty() ? std::string() : g->cacheDir + "/vulkan-pipelines.bin"; }

void LoadPipelineCache() {
    std::vector<uint8_t> data;
    if (const std::string path = PipelineCachePath(); !path.empty()) {
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (size > 0 && size < (64 << 20)) {
                data.resize(size_t(size));
                if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
            }
            std::fclose(f);
        }
    }
    // Only this device's and this driver's own data: the header says whose it is (its length,
    // its version, the vendor, the device, the driver's identifier).
    uint32_t header[4] = {};
    if (data.size() >= 16 + VK_UUID_SIZE) std::memcpy(header, data.data(), sizeof(header));
    if (data.size() < 16 + VK_UUID_SIZE || header[1] != uint32_t(VK_PIPELINE_CACHE_HEADER_VERSION_ONE) ||
        header[2] != g->properties.vendorID || header[3] != g->properties.deviceID ||
        std::memcmp(data.data() + 16, g->properties.pipelineCacheUUID, VK_UUID_SIZE) != 0)
        data.clear();
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = data.size();
    info.pInitialData = data.data();
    if (vkCreatePipelineCache(g->device, &info, nullptr, &g->pipelineCache) != VK_SUCCESS) g->pipelineCache = VK_NULL_HANDLE;
}

void SavePipelineCache(bool wait) {
    g->pipelinesSaved = g->pipelinesMade;
    const std::string path = PipelineCachePath();
    if (path.empty() || !g->pipelineCache) return;
    size_t size = 0;
    if (vkGetPipelineCacheData(g->device, g->pipelineCache, &size, nullptr) != VK_SUCCESS || !size) return;
    std::vector<uint8_t> data(size);
    if (vkGetPipelineCacheData(g->device, g->pipelineCache, &size, data.data()) != VK_SUCCESS) return;
    data.resize(size);
    std::thread writer([path, data = std::move(data)] {
        const std::string part = path + ".part";
        if (FILE* f = std::fopen(part.c_str(), "wb")) {
            const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
            std::fclose(f);
            if (ok) std::rename(part.c_str(), path.c_str());
        }
    });
    if (wait) writer.join();
    else writer.detach();
}

}  // namespace

// ---------------------------------------------------------------------------
// The OpenGL ES calls
// ---------------------------------------------------------------------------

namespace api {

Texture* Bound(GLenum target) {
    const State::Unit& u = g->state.units[g->state.unit];
    if (target == GL_TEXTURE_2D) return g->textures.Get(u.texture2D);
    if (target == GL_TEXTURE_EXTERNAL_OES) return g->textures.Get(u.external);
    if (target == GL_TEXTURE_CUBE_MAP || (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target < GL_TEXTURE_CUBE_MAP_POSITIVE_X + 6))
        return g->textures.Get(u.cube);
    return nullptr;
}

void ActiveTexture(GLenum texture) { g->state.unit = std::clamp(int(texture) - int(GL_TEXTURE0), 0, kUnits - 1); }

void GenTextures(GLsizei n, GLuint* textures) {
    for (GLsizei i = 0; i < n; i++) textures[i] = g->textures.Add();
}

void BindTexture(GLenum target, GLuint texture) {
    State::Unit& u = g->state.units[g->state.unit];
    if (target == GL_TEXTURE_2D) u.texture2D = texture;
    else if (target == GL_TEXTURE_CUBE_MAP) u.cube = texture;
    else if (target == GL_TEXTURE_EXTERNAL_OES) u.external = texture;
    if (Texture* t = g->textures.Get(texture); t && !t->target) t->target = target;
}

void DeleteTextures(GLsizei n, const GLuint* textures) {
    for (GLsizei i = 0; i < n; i++) {
        Texture* t = g->textures.Get(textures[i]);
        if (!t) continue;
        ClearTexture(*t);
        for (auto& fb : g->framebuffers.items)
            if (fb && fb->colour == textures[i]) fb->colour = 0;
        for (auto& u : g->state.units) {
            if (u.texture2D == textures[i]) u.texture2D = 0;
            if (u.cube == textures[i]) u.cube = 0;
            if (u.external == textures[i]) u.external = 0;
        }
        for (auto& other : g->textures.items)
            if (other && other->stand == textures[i]) other->stand = 0;
        g->textures.Remove(textures[i]);
    }
}

void TexParameteri(GLenum target, GLenum name, GLint value) {
    Texture* t = Bound(target);
    if (!t) return;
    switch (name) {
        case GL_TEXTURE_MIN_FILTER: t->sampling.minFilter = value; break;
        case GL_TEXTURE_MAG_FILTER: t->sampling.magFilter = value; break;
        case GL_TEXTURE_WRAP_S: t->sampling.wrapS = value; break;
        case GL_TEXTURE_WRAP_T: t->sampling.wrapT = value; break;
        default: return;
    }
    t->sampler = VK_NULL_HANDLE;
}

void TexParameterf(GLenum target, GLenum name, GLfloat value) {
    Texture* t = Bound(target);
    if (!t) return;
    if (name == GL_TEXTURE_MAX_ANISOTROPY_EXT) {
        t->sampling.anisotropy = value;
        t->sampler = VK_NULL_HANDLE;
    } else {
        TexParameteri(target, name, GLint(value));
    }
}

void TexStorage2D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height) {
    Texture* t = Bound(target);
    FormatInfo format;
    if (!t || !FormatOf(internalformat, format)) {
        RC_LOGE("Vulkan: no texture format for 0x%x", internalformat);
        return;
    }
    CreateStorage(*t, format.format, width, height, levels, target == GL_TEXTURE_CUBE_MAP);
}

void PixelStorei(GLenum name, GLint value) {
    if (name == GL_UNPACK_ALIGNMENT) g->state.unpackAlignment = value;
}

void TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, const void* pixels) {
    Texture* t = Bound(target);
    if (!t || !t->image || !pixels || width <= 0 || height <= 0) return;
    const int channels = format == GL_RED ? 1 : format == GL_RG ? 2 : format == GL_RGB ? 3 : 4;
    const int bytes = channels * (type == GL_HALF_FLOAT ? 2 : type == GL_FLOAT ? 4 : 1);
    const size_t row = size_t(width) * bytes;
    const size_t stride = (row + g->state.unpackAlignment - 1) / g->state.unpackAlignment * g->state.unpackAlignment;
    const Slice slice = Allocate(row * height, 16);
    for (GLsizei r = 0; r < height; r++) std::memcpy(slice.data + row * r, static_cast<const uint8_t*>(pixels) + stride * r, row);
    SetLayout(*t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.bufferOffset = slice.offset;
    const uint32_t layer = target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target < GL_TEXTURE_CUBE_MAP_POSITIVE_X + 6
                               ? uint32_t(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X)
                               : 0;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(level), layer, 1};
    copy.imageOffset = {x, y, 0};
    copy.imageExtent = {uint32_t(width), uint32_t(height), 1};
    vkCmdCopyBufferToImage(Commands(), slice.buffer, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    // Without smaller levels still to be made, it is sampled next (see GenerateMipmap).
    if (t->levels == 1 && t->layers == 1) SetLayout(*t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void GenerateMipmap(GLenum target) {
    Texture* t = Bound(target);
    // (Not someone else's image: it would have to be one made to be copied from and to.)
    if (!t || !t->image || t->levels < 2 || !t->owned) return;
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(g->gpu, t->format, &properties);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((properties.optimalTilingFeatures & needed) != needed) return;
    // A clear that nothing was drawn after is part of what the smaller levels are made from.
    for (size_t id = 1; id < g->framebuffers.items.size(); id++)
        if (g->framebuffers.items[id] && g->textures.Get(g->framebuffers.items[id]->colour) == t) SettleClears(GLuint(id));
    SetLayout(*t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkCommandBuffer cmd = Commands();
    for (int level = 1; level < t->levels; level++) {
        Barrier(t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                UseOf(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL), uint32_t(level - 1), 1);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(level - 1), 0, uint32_t(t->layers)};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(level), 0, uint32_t(t->layers)};
        blit.srcOffsets[1] = {std::max(1, t->width >> (level - 1)), std::max(1, t->height >> (level - 1)), 1};
        blit.dstOffsets[1] = {std::max(1, t->width >> level), std::max(1, t->height >> level), 1};
        vkCmdBlitImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    Barrier(t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            UseOf(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL), uint32_t(t->levels - 1), 1);
    t->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    // Ready to be sampled, which is what comes next: left for the draw that samples it to
    // do, it would interrupt the pass that draw is in, and on a tiled GPU a pass interrupted
    // is its whole image stored and loaded again.
    SetLayout(*t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// --- Buffers and vertex arrays ---

void GenBuffers(GLsizei n, GLuint* buffers) {
    for (GLsizei i = 0; i < n; i++) buffers[i] = g->buffers.Add();
}

VertexArray* BoundArrays() { return g->vertexArrays.Get(g->state.vertexArray); }

void BindBuffer(GLenum target, GLuint buffer) {
    if (target == GL_ARRAY_BUFFER) g->state.arrayBuffer = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) (BoundArrays() ? BoundArrays()->elements : g->state.elements) = buffer;
}

void BufferData(GLenum target, GLsizeiptr size, const void* data, GLenum) {
    Buffer* b = g->buffers.Get(target == GL_ARRAY_BUFFER ? g->state.arrayBuffer : BoundArrays() ? BoundArrays()->elements : g->state.elements);
    if (!b) return;
    b->data.resize(size_t(size));
    if (data && size) std::memcpy(b->data.data(), data, size_t(size));
    b->version++;
}

void DeleteBuffers(GLsizei n, const GLuint* buffers) {
    for (GLsizei i = 0; i < n; i++) {
        if (g->state.arrayBuffer == buffers[i]) g->state.arrayBuffer = 0;
        g->buffers.Remove(buffers[i]);
    }
}

void GenVertexArrays(GLsizei n, GLuint* arrays) {
    for (GLsizei i = 0; i < n; i++) arrays[i] = g->vertexArrays.Add();
}

void BindVertexArray(GLuint array) { g->state.vertexArray = array; }

void DeleteVertexArrays(GLsizei n, const GLuint* arrays) {
    for (GLsizei i = 0; i < n; i++) {
        if (g->state.vertexArray == arrays[i]) g->state.vertexArray = 0;
        g->vertexArrays.Remove(arrays[i]);
    }
}

void EnableVertexAttribArray(GLuint index) {
    if (VertexArray* vao = BoundArrays(); vao && index < kAttributes) vao->attributes[index].enabled = true;
}

void SetAttribute(GLuint index, GLint size, GLenum type, bool integer, GLsizei stride, const void* pointer) {
    VertexArray* vao = BoundArrays();
    if (!vao || index >= kAttributes) return;
    Attribute& a = vao->attributes[index];
    a.size = size;
    a.type = type;
    a.integer = integer;
    a.stride = stride;
    a.offset = reinterpret_cast<size_t>(pointer);
    a.buffer = g->state.arrayBuffer;
}

void VertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean, GLsizei stride, const void* pointer) {
    SetAttribute(index, size, type, false, stride, pointer);
}

void VertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const void* pointer) {
    SetAttribute(index, size, type, true, stride, pointer);
}

// --- Framebuffers ---

void GenFramebuffers(GLsizei n, GLuint* framebuffers) {
    for (GLsizei i = 0; i < n; i++) framebuffers[i] = g->framebuffers.Add();
}

void BindFramebuffer(GLenum target, GLuint framebuffer) {
    if (target == GL_READ_FRAMEBUFFER || target == GL_FRAMEBUFFER) g->state.readFramebuffer = framebuffer;
    if (target == GL_READ_FRAMEBUFFER || g->state.drawFramebuffer == framebuffer) return;
    SettleClears(g->state.drawFramebuffer);
    EndPass();
    g->state.drawFramebuffer = framebuffer;
}

void ForgetMade(Framebuffer& fb) {
    const VkDevice device = g->device;
    for (const auto& made : fb.made) {
        const VkFramebuffer framebuffer = made.framebuffer;
        Defer([device, framebuffer] { vkDestroyFramebuffer(device, framebuffer, nullptr); });
    }
    fb.made.clear();
}

void DeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
    for (GLsizei i = 0; i < n; i++) {
        Framebuffer* fb = g->framebuffers.Get(framebuffers[i]);
        if (!fb) continue;
        if (g->pass.active && g->pass.framebuffer == framebuffers[i]) EndPass();
        if (g->state.drawFramebuffer == framebuffers[i]) g->state.drawFramebuffer = 0;
        if (g->state.readFramebuffer == framebuffers[i]) g->state.readFramebuffer = 0;
        ForgetMade(*fb);
        g->framebuffers.Remove(framebuffers[i]);
    }
}

void FramebufferTexture2D(GLenum, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    Framebuffer* fb = DrawFramebuffer();
    if (!fb || attachment != GL_COLOR_ATTACHMENT0) return;
    const int layer = textarget >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && textarget < GL_TEXTURE_CUBE_MAP_POSITIVE_X + 6
                          ? int(textarget - GL_TEXTURE_CUBE_MAP_POSITIVE_X)
                          : 0;
    if (fb->colour == texture && fb->layer == layer && fb->level == level) return;
    SettleClears(g->state.drawFramebuffer);
    EndPass();
    fb->colour = texture;
    fb->layer = layer;
    fb->level = level;
}

void FramebufferRenderbuffer(GLenum, GLenum attachment, GLenum, GLuint renderbuffer) {
    Framebuffer* fb = DrawFramebuffer();
    if (!fb || attachment != GL_DEPTH_ATTACHMENT || fb->depth == renderbuffer) return;
    SettleClears(g->state.drawFramebuffer);
    EndPass();
    fb->depth = renderbuffer;
}

GLenum CheckFramebufferStatus(GLenum) {
    Framebuffer* fb = DrawFramebuffer();
    Texture* t = fb ? g->textures.Get(fb->colour) : nullptr;
    return t && t->image && t->renderable ? GL_FRAMEBUFFER_COMPLETE : GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
}

void GenRenderbuffers(GLsizei n, GLuint* renderbuffers) {
    for (GLsizei i = 0; i < n; i++) renderbuffers[i] = g->renderbuffers.Add();
}

void BindRenderbuffer(GLenum, GLuint renderbuffer) { g->state.renderbuffer = renderbuffer; }

void ClearRenderbuffer(Renderbuffer& r) {
    if (!r.image) return;
    EndPass();
    ForgetFramebuffers(r.view);
    const VkDevice device = g->device;
    const VkImage image = r.image;
    const VkImageView view = r.view;
    const VkDeviceMemory memory = r.memory;
    Defer([=] {
        vkDestroyImageView(device, view, nullptr);
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, memory, nullptr);
    });
    r = {};
}

void RenderbufferStorage(GLenum, GLenum, GLsizei width, GLsizei height) {
    Renderbuffer* r = g->renderbuffers.Get(g->state.renderbuffer);
    if (!r) return;
    ClearRenderbuffer(*r);
    r->format = g->depthFormat;
    r->width = width;
    r->height = height;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = r->format;
    info.extent = {uint32_t(width), uint32_t(height), 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!Check(vkCreateImage(g->device, &info, nullptr, &r->image), "vkCreateImage (depth)")) return;
    VkMemoryRequirements needs{};
    vkGetImageMemoryRequirements(g->device, r->image, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = MemoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!Check(vkAllocateMemory(g->device, &allocate, nullptr, &r->memory), "vkAllocateMemory (depth)")) return;
    vkBindImageMemory(g->device, r->image, r->memory, 0);
    r->view = MakeView(r->image, VK_IMAGE_VIEW_TYPE_2D, r->format, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1);
    EndPass();
    Barrier(r->image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            UseOf(VK_IMAGE_LAYOUT_UNDEFINED));
}

void DeleteRenderbuffers(GLsizei n, const GLuint* renderbuffers) {
    for (GLsizei i = 0; i < n; i++) {
        Renderbuffer* r = g->renderbuffers.Get(renderbuffers[i]);
        if (!r) continue;
        ClearRenderbuffer(*r);
        for (auto& fb : g->framebuffers.items)
            if (fb && fb->depth == renderbuffers[i]) fb->depth = 0;
        g->renderbuffers.Remove(renderbuffers[i]);
    }
}

void ClearColor(GLfloat r, GLfloat green, GLfloat b, GLfloat a) {
    const float c[4] = {r, green, b, a};
    std::memcpy(g->state.clearColour, c, sizeof(c));
}

void ClearDepthf(GLfloat depth) { g->state.clearDepth = depth; }

void Clear(GLbitfield mask) {
    State& s = g->state;
    Framebuffer* fb = DrawFramebuffer();
    Texture* target = fb ? g->textures.Get(fb->colour) : nullptr;
    if (!target) return;
    const bool colour = mask & GL_COLOR_BUFFER_BIT;
    const bool depth = (mask & GL_DEPTH_BUFFER_BIT) && fb->depth && s.depthMask;
    const int width = std::max(1, target->width >> fb->level), height = std::max(1, target->height >> fb->level);
    const bool whole = !s.scissorTest || (s.scissor[0] <= 0 && s.scissor[1] <= 0 && s.scissor[0] + s.scissor[2] >= width &&
                                          s.scissor[1] + s.scissor[3] >= height);
    const bool drawing = g->pass.active && g->pass.framebuffer == s.drawFramebuffer;
    if (!drawing && whole) {
        // Nothing drawn yet: the pass starts cleared, which costs a tiled GPU nothing.
        if (colour) {
            fb->clearColour = true;
            std::memcpy(fb->clearValue, s.clearColour, sizeof(fb->clearValue));
        }
        if (depth) {
            fb->clearDepth = true;
            fb->clearDepthValue = s.clearDepth;
        }
        return;
    }
    if (!EnsurePass(s.drawFramebuffer)) return;
    VkClearAttachment attachments[2] = {};
    uint32_t count = 0;
    if (colour) {
        attachments[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        std::memcpy(attachments[count].clearValue.color.float32, s.clearColour, sizeof(s.clearColour));
        count++;
    }
    if (depth && g->pass.depth) {
        attachments[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        attachments[count].clearValue.depthStencil = {s.clearDepth, 0};
        count++;
    }
    VkClearRect rect{ScissorRect(), 0, 1};
    if (count && rect.rect.extent.width && rect.rect.extent.height) vkCmdClearAttachments(Commands(), count, attachments, 1, &rect);
}

void InvalidateFramebuffer(GLenum, GLsizei n, const GLenum* attachments) {
    Framebuffer* fb = DrawFramebuffer();
    if (!fb || (g->pass.active && g->pass.framebuffer == g->state.drawFramebuffer)) return;
    for (GLsizei i = 0; i < n; i++)
        if (attachments[i] == GL_COLOR_ATTACHMENT0 && !fb->clearColour) fb->invalidated = true;
}

void Uniform1i(GLint location, GLint v);
void Uniform4f(GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
GLint GetUniformLocation(GLuint program, const GLchar* name);
void DrawArrays(GLenum mode, GLint first, GLsizei count);

// A copy from one framebuffer's image to another's as a draw. Copying needs images made to be
// copied from and to, and an OpenXR swapchain's are only promised to be drawn to and sampled.
void DrawCopy(Framebuffer& from, Texture& source, Texture& target, const GLint s[4], const GLint d[4], GLenum filter, bool whole) {
    static const char* kVs = R"(
uniform vec4 uRect;
out vec2 vUv;
void main() {
    vec2 c = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vUv = mix(uRect.xy, uRect.zw, c);
    gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static const char* kFs = R"(
uniform sampler2D uTex;
in vec2 vUv;
out vec4 oColor;
void main() { oColor = texture(uTex, vUv); }
)";
    if (!g->copyProgram) g->copyProgram = CreateProgram(kVs, kFs, "copy");
    if (!g->copyProgram) return;
    const State saved = g->state;
    const Sampling sampling = source.sampling;
    State& state = g->state;
    Framebuffer* to = DrawFramebuffer();
    if (whole) to->invalidated = true;  // all of it is drawn over
    // Where the source is in its texture: rows as OpenGL counts them, unless it stores them
    // the other way round.
    const float w = float(std::max(1, source.width >> from.level)), h = float(std::max(1, source.height >> from.level));
    float v0 = float(s[1]) / h, v1 = float(s[3]) / h;
    if (source.flipY) v0 = 1 - v0, v1 = 1 - v1;
    // The destination is the viewport, mirrored where its corners come the other way round.
    float u0 = float(s[0]) / w, u1 = float(s[2]) / w;
    if (d[0] > d[2]) std::swap(u0, u1);
    if (d[1] > d[3]) std::swap(v0, v1);
    state.viewport[0] = std::min(d[0], d[2]);
    state.viewport[1] = std::min(d[1], d[3]);
    state.viewport[2] = std::abs(d[2] - d[0]);
    state.viewport[3] = std::abs(d[3] - d[1]);
    state.blend = state.depthTest = state.cull = state.scissorTest = state.rawSrgb = false;
    state.program = g->copyProgram;
    state.vertexArray = 0;
    state.unit = 0;
    state.units[0].texture2D = from.colour;
    source.sampling.minFilter = source.sampling.magFilter = filter == GL_LINEAR ? GL_LINEAR : GL_NEAREST;
    source.sampling.wrapS = source.sampling.wrapT = GL_CLAMP_TO_EDGE;
    source.sampler = VK_NULL_HANDLE;
    Uniform4f(GetUniformLocation(g->copyProgram, "uRect"), u0, v0, u1, v1);
    Uniform1i(GetUniformLocation(g->copyProgram, "uTex"), 0);
    DrawArrays(GL_TRIANGLES, 0, 3);
    source.sampling = sampling;
    source.sampler = VK_NULL_HANDLE;
    g->state = saved;
}

void BlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter) {
    Framebuffer* from = g->framebuffers.Get(g->state.readFramebuffer);
    Framebuffer* to = DrawFramebuffer();
    Texture* source = from ? g->textures.Get(from->colour) : nullptr;
    Texture* target = to ? g->textures.Get(to->colour) : nullptr;
    if (!(mask & GL_COLOR_BUFFER_BIT) || !source || !target || !source->image || !target->image || source == target) return;
    SettleClears(g->state.readFramebuffer);
    const int width = std::max(1, target->width >> to->level), height = std::max(1, target->height >> to->level);
    const bool whole = std::min(dx0, dx1) <= 0 && std::min(dy0, dy1) <= 0 && std::max(dx0, dx1) >= width && std::max(dy0, dy1) >= height;
    if (whole) to->clearColour = to->invalidated = false;
    else SettleClears(g->state.drawFramebuffer);
    if (!source->owned || !target->owned) {
        const GLint s[4] = {sx0, sy0, sx1, sy1}, d[4] = {dx0, dy0, dx1, dy1};
        DrawCopy(*from, *source, *target, s, d, filter, whole);
        return;
    }
    EndPass();
    SetLayout(*source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    SetLayout(*target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, whole);
    // Rows as each image stores them: a flipped image's count from the other end.
    const int sourceHeight = std::max(1, source->height >> from->level);
    if (source->flipY) sy0 = sourceHeight - sy0, sy1 = sourceHeight - sy1;
    if (target->flipY) dy0 = height - dy0, dy1 = height - dy1;
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(from->level), uint32_t(from->layer), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(to->level), uint32_t(to->layer), 1};
    blit.srcOffsets[0] = {sx0, sy0, 0};
    blit.srcOffsets[1] = {sx1, sy1, 1};
    blit.dstOffsets[0] = {dx0, dy0, 0};
    blit.dstOffsets[1] = {dx1, dy1, 1};
    vkCmdBlitImage(Commands(), source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &blit, filter == GL_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// --- State ---

bool* Capability(GLenum cap) {
    State& s = g->state;
    switch (cap) {
        case GL_BLEND: return &s.blend;
        case GL_DEPTH_TEST: return &s.depthTest;
        case GL_CULL_FACE: return &s.cull;
        case GL_SCISSOR_TEST: return &s.scissorTest;
    }
    return nullptr;
}

void Enable(GLenum cap) {
    if (cap == GL_FRAMEBUFFER_SRGB_EXT) g->state.rawSrgb = false;
    else if (bool* value = Capability(cap)) *value = true;
}

void Disable(GLenum cap) {
    if (cap == GL_FRAMEBUFFER_SRGB_EXT) g->state.rawSrgb = true;
    else if (bool* value = Capability(cap)) *value = false;
}

GLboolean IsEnabled(GLenum cap) {
    if (cap == GL_FRAMEBUFFER_SRGB_EXT) return !g->state.rawSrgb;
    const bool* value = Capability(cap);
    return value && *value;
}

void BlendFunc(GLenum source, GLenum destination) {
    g->state.blendSource = source;
    g->state.blendDestination = destination;
}

void BlendColor(GLfloat r, GLfloat green, GLfloat b, GLfloat a) {
    const float c[4] = {r, green, b, a};
    std::memcpy(g->state.blendColour, c, sizeof(c));
}

void DepthFunc(GLenum function) { g->state.depthFunc = function; }
void DepthMask(GLboolean flag) { g->state.depthMask = flag != GL_FALSE; }

void Viewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    const GLint v[4] = {x, y, width, height};
    std::memcpy(g->state.viewport, v, sizeof(v));
}

void Scissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    const GLint v[4] = {x, y, width, height};
    std::memcpy(g->state.scissor, v, sizeof(v));
}

void GetBooleanv(GLenum name, GLboolean* data) {
    if (name == GL_DEPTH_WRITEMASK) *data = g->state.depthMask;
    else *data = GL_FALSE;
}

void GetIntegerv(GLenum name, GLint* data) {
    if (name == GL_DEPTH_FUNC) *data = GLint(g->state.depthFunc);
    else *data = 0;  // GL_GPU_DISJOINT_EXT: timestamps here are never disjoint
}

GLenum GetError() { return GL_NO_ERROR; }

const GLubyte* GetString(GLenum name) {
    const std::string& s = name == GL_EXTENSIONS ? g->extensions : name == GL_RENDERER ? g->renderer : g->version;
    return reinterpret_cast<const GLubyte*>(s.c_str());
}

void Flush() { Submit(); }

// --- Programs and uniforms ---

void UseProgram(GLuint program) { g->state.program = program; }

void DeleteProgram(GLuint program) {
    Program* p = g->programs.Get(program);
    if (!p) return;
    DeleteProgramNow(*p);
    if (g->state.program == program) g->state.program = 0;
    g->programs.Remove(program);
}

GLint GetUniformLocation(GLuint program, const GLchar* name) {
    Program* p = g->programs.Get(program);
    if (!p || !name) return -1;
    std::string plain = name;
    if (plain.size() > 3 && plain.compare(plain.size() - 3, 3, "[0]") == 0) plain.resize(plain.size() - 3);
    for (size_t i = 0; i < p->locationNames.size(); i++)
        if (p->locationNames[i] == plain) return GLint(i);
    return -1;
}

// Where a uniform's value goes in the current program's block; `elements` of an array are
// `stride` apart. Null when there is no such uniform (as OpenGL ignores location -1).
uint8_t* UniformAt(GLint location, int element, int bytes) {
    Program* p = g->programs.Get(g->state.program);
    if (!p || location < 0 || size_t(location) >= p->locations.size() || p->locations[location].sampler) return nullptr;
    const ShaderUniform& u = p->shaders.uniforms[p->locations[location].index];
    if (element >= u.count) return nullptr;
    const size_t at = size_t(u.offset) + size_t(element) * u.stride;
    if (at + bytes > p->block.size()) return nullptr;
    p->blockChanged = true;
    return p->block.data() + at;
}

void SetFloats(GLint location, const float* values, int n) {
    if (uint8_t* at = UniformAt(location, 0, n * 4)) std::memcpy(at, values, size_t(n) * 4);
}

void Uniform1i(GLint location, GLint v) {
    Program* p = g->programs.Get(g->state.program);
    if (!p || location < 0 || size_t(location) >= p->locations.size()) return;
    if (p->locations[location].sampler) p->units[p->locations[location].index] = v;
    else if (uint8_t* at = UniformAt(location, 0, 4)) std::memcpy(at, &v, 4);
}

void Uniform1f(GLint location, GLfloat x) { SetFloats(location, &x, 1); }
void Uniform2f(GLint location, GLfloat x, GLfloat y) {
    const float v[2] = {x, y};
    SetFloats(location, v, 2);
}
void Uniform3f(GLint location, GLfloat x, GLfloat y, GLfloat z) {
    const float v[3] = {x, y, z};
    SetFloats(location, v, 3);
}
void Uniform4f(GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    const float v[4] = {x, y, z, w};
    SetFloats(location, v, 4);
}
void Uniform4fv(GLint location, GLsizei count, const GLfloat* value) {
    for (GLsizei i = 0; i < count; i++)
        if (uint8_t* at = UniformAt(location, i, 16)) std::memcpy(at, value + 4 * i, 16);
}
void UniformMatrix3fv(GLint location, GLsizei count, GLboolean, const GLfloat* value) {
    // Each column in a vec4's room.
    for (GLsizei i = 0; i < count; i++)
        if (uint8_t* at = UniformAt(location, i, 44))
            for (int column = 0; column < 3; column++) std::memcpy(at + 16 * column, value + 9 * i + 3 * column, 12);
}
void UniformMatrix4fv(GLint location, GLsizei count, GLboolean, const GLfloat* value) {
    for (GLsizei i = 0; i < count; i++)
        if (uint8_t* at = UniformAt(location, i, 64)) std::memcpy(at, value + 16 * i, 64);
}

// --- Drawing ---

void DrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instances) {
    if (count <= 0 || instances <= 0 || !PrepareDraw(mode, nullptr)) return;
    vkCmdDraw(Commands(), uint32_t(count), uint32_t(instances), uint32_t(first), 0);
}

void DrawArrays(GLenum mode, GLint first, GLsizei count) { DrawArraysInstanced(mode, first, count, 1); }

void DrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    const Buffer* elements = nullptr;
    if (count <= 0 || (type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT) || !PrepareDraw(mode, &elements)) return;
    const Slice slice = Stage(*const_cast<Buffer*>(elements));
    vkCmdBindIndexBuffer(Commands(), slice.buffer, slice.offset + reinterpret_cast<size_t>(indices),
                         type == GL_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(Commands(), uint32_t(count), 1, 0, 0, 0);
}

// --- Timer queries: the GPU's clock read before and after ---

void GenQueries(GLsizei n, GLuint* ids) {
    for (GLsizei i = 0; i < n; i++) {
        ids[i] = g->timestamps && g->queries.items.size() <= kMaxQueries ? g->queries.Add() : 0;
    }
}

void BeginQuery(GLenum target, GLuint id) {
    Query* q = g->queries.Get(id);
    if (!q || target != GL_TIME_ELAPSED_EXT) return;
    EndPass();
    vkCmdResetQueryPool(Commands(), g->queryPool, id * 2, 2);
    vkCmdWriteTimestamp(Commands(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g->queryPool, id * 2);
    q->begun = true;
    q->ended = q->submitted = false;
}

void EndQuery(GLenum target) {
    if (target != GL_TIME_ELAPSED_EXT) return;
    for (size_t id = 1; id < g->queries.items.size(); id++) {
        Query* q = g->queries.items[id].get();
        if (!q || !q->begun || q->ended) continue;
        // The pass ends here: a tiled GPU draws when it does, and that is what is timed.
        EndPass();
        vkCmdWriteTimestamp(Commands(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g->queryPool, uint32_t(id) * 2 + 1);
        q->ended = true;
    }
}

void GetQueryObjectuiv(GLuint id, GLenum name, GLuint* params) {
    *params = 0;
    Query* q = g->queries.Get(id);
    if (!q || !q->ended || !q->submitted) return;
    uint64_t data[4] = {};
    const VkResult result = vkGetQueryPoolResults(g->device, g->queryPool, id * 2, 2, sizeof(data), data, sizeof(uint64_t) * 2,
                                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    const bool available = (result == VK_SUCCESS || result == VK_NOT_READY) && data[1] && data[3];
    if (name == GL_QUERY_RESULT_AVAILABLE) {
        *params = available;
    } else if (name == GL_QUERY_RESULT && available) {
        const double ns = double(data[2] - data[0]) * double(g->properties.limits.timestampPeriod);
        *params = GLuint(std::clamp(ns, 0.0, 4294967295.0));
    }
}

}  // namespace api

// ---------------------------------------------------------------------------
// What the app calls directly
// ---------------------------------------------------------------------------

bool DescribeDevice(VkPhysicalDevice device, DeviceRequest& request) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_1) {
        RC_LOGW("Vulkan: %s has Vulkan %u.%u, and 1.1 is needed", properties.deviceName, VK_VERSION_MAJOR(properties.apiVersion),
                VK_VERSION_MINOR(properties.apiVersion));
        return false;
    }
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &families, nullptr);
    std::vector<VkQueueFamilyProperties> family(families);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &families, family.data());
    request.queueFamily = UINT32_MAX;
    for (uint32_t i = 0; i < families && request.queueFamily == UINT32_MAX; i++)
        if (family[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) request.queueFamily = i;
    if (request.queueFamily == UINT32_MAX) return false;

    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, available.data());
    static const char* const kWanted[] = {
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
#ifdef __ANDROID__
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
#else
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
#endif
    };
    request.extensions.clear();
    for (const char* wanted : kWanted)
        for (const auto& e : available)
            if (!std::strcmp(e.extensionName, wanted)) request.extensions.push_back(wanted);

    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    VkPhysicalDeviceFeatures2 has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    has.pNext = &ycbcr;
    vkGetPhysicalDeviceFeatures2(device, &has);
    request.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    request.features.features.samplerAnisotropy = has.features.samplerAnisotropy;
    request.ycbcr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    request.ycbcr.samplerYcbcrConversion = ycbcr.samplerYcbcrConversion;
    request.features.pNext = &request.ycbcr;
    return true;
}

static void CreateBlack(GLuint& id, bool cube) {
    api::GenTextures(1, &id);
    Texture& t = *g->textures.Get(id);
    t.target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    t.sampling.minFilter = GL_NEAREST;
    CreateStorage(t, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, cube);
    SetLayout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkClearColorValue black = {{0, 0, 0, 1}};
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdClearColorImage(Commands(), t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
}

bool Init(const DeviceInfo& info) {
    if (g) return true;
    g = new Context;
    g->instance = info.instance;
    g->gpu = info.physicalDevice;
    g->device = info.device;
    g->family = info.queueFamily;
    g->cacheDir = info.cacheDir;
    vkGetDeviceQueue(g->device, g->family, 0, &g->queue);
    vkGetPhysicalDeviceProperties(g->gpu, &g->properties);
    vkGetPhysicalDeviceMemoryProperties(g->gpu, &g->memory);
    const auto has = [&](const char* name) {
        for (const char* e : info.extensions)
            if (!std::strcmp(e, name)) return true;
        return false;
    };
    g->formatList = has(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
    g->foreignQueue = has(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
#ifdef __ANDROID__
    g->hardwareBuffers = has(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
#else
    g->dmabufs = has(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) && has(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    g->drmModifiers = has(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
#endif
    DeviceRequest request;
    if (DescribeDevice(g->gpu, request)) {
        g->anisotropy = request.features.features.samplerAnisotropy;
        g->ycbcr = request.ycbcr.samplerYcbcrConversion;
    }
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g->gpu, &families, nullptr);
    std::vector<VkQueueFamilyProperties> family(families);
    vkGetPhysicalDeviceQueueFamilyProperties(g->gpu, &families, family.data());
    g->timestamps = g->family < families && family[g->family].timestampValidBits >= 36 && g->properties.limits.timestampPeriod > 0;

    for (VkFormat format : {VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(g->gpu, format, &properties);
        if (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            g->depthFormat = format;
            break;
        }
    }
    for (Frame& f : g->frames) {
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool.queueFamilyIndex = g->family;
        if (!Check(vkCreateCommandPool(g->device, &pool, nullptr, &f.pool), "vkCreateCommandPool")) {
            delete g;
            g = nullptr;
            return false;
        }
    }
    const uint32_t queryCount = (kMaxQueries + 2) * 2;
    if (g->timestamps) {
        VkQueryPoolCreateInfo pool{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        pool.queryType = VK_QUERY_TYPE_TIMESTAMP;
        pool.queryCount = queryCount;
        if (vkCreateQueryPool(g->device, &pool, nullptr, &g->queryPool) != VK_SUCCESS) g->timestamps = false;
    }
#ifdef __ANDROID__
    g->getHardwareBufferProperties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(g->device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    g->hardwareBuffers = g->hardwareBuffers && g->getHardwareBufferProperties;
#else
    g->getMemoryFdProperties =
        reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(g->device, "vkGetMemoryFdPropertiesKHR"));
#endif
    LoadPipelineCache();
    BeginCommands();
    if (g->timestamps) vkCmdResetQueryPool(Commands(), g->queryPool, 0, queryCount);
    CreateBlack(g->black2D, false);
    CreateBlack(g->blackCube, true);

    g->renderer = g->properties.deviceName;
    char version[64];
    std::snprintf(version, sizeof(version), "Vulkan %u.%u.%u", VK_VERSION_MAJOR(g->properties.apiVersion),
                  VK_VERSION_MINOR(g->properties.apiVersion), VK_VERSION_PATCH(g->properties.apiVersion));
    g->version = version;
    SetSrgbWriteControl(false);

    gGl = {
#define RC_GL_ENTRY(name) &api::name,
        RC_GL_FUNCTIONS(RC_GL_ENTRY)
#undef RC_GL_ENTRY
    };
    g_vulkan = true;
    RC_LOGI("Vulkan: %s / %s%s%s", g->renderer.c_str(), g->version.c_str(), g->ycbcr ? "" : ", no YCbCr conversion: no video",
            g->timestamps ? "" : ", no GPU timing");
    return true;
}

void SetSrgbWriteControl(bool available) {
    if (!g) return;
    g->srgbWriteControl = available;
    g->extensions = std::string(g->timestamps ? "GL_EXT_disjoint_timer_query " : "") + (available ? "GL_EXT_sRGB_write_control " : "");
}

void Shutdown() {
    if (!g) return;
    Submit();
    vkDeviceWaitIdle(g->device);
    if (g->pipelinesSaved != g->pipelinesMade) SavePipelineCache(true);
    const VkDevice device = g->device;
    for (auto& p : g->pictures) p->ours = false;  // nothing is recorded from here on
    for (auto& p : g->programs.items)
        if (p) DeleteProgramNow(*p);
    for (auto& t : g->textures.items)
        if (t) ClearTexture(*t);
    for (auto& r : g->renderbuffers.items)
        if (r) api::ClearRenderbuffer(*r);
    for (auto& fb : g->framebuffers.items)
        if (fb) api::ForgetMade(*fb);
    for (auto& p : g->pictures) DestroyPicture(*p);
    // Each frame's deletions, which the lines above added to; they may add more.
    for (int round = 0; round < 3; round++)
        for (Frame& f : g->frames) {
            std::vector<std::function<void()>> deletions;
            deletions.swap(f.deletions);
            for (auto& d : deletions) d();
        }
    for (Frame& f : g->frames) {
        for (VkFence fence : f.fences) vkDestroyFence(device, fence, nullptr);
        for (VkDescriptorPool pool : f.descriptorPools) vkDestroyDescriptorPool(device, pool, nullptr);
        for (Chunk& c : f.chunks) {
            vkDestroyBuffer(device, c.buffer, nullptr);
            vkFreeMemory(device, c.memory, nullptr);
        }
        vkDestroyCommandPool(device, f.pool, nullptr);
    }
    for (auto& [key, pass] : g->renderPasses) vkDestroyRenderPass(device, pass, nullptr);
    for (auto& [key, sampler] : g->samplers) vkDestroySampler(device, sampler, nullptr);
    for (auto& c : g->conversions) {
        vkDestroySampler(device, c->sampler, nullptr);
        vkDestroySamplerYcbcrConversion(device, c->conversion, nullptr);
    }
    if (g->queryPool) vkDestroyQueryPool(device, g->queryPool, nullptr);
    if (g->pipelineCache) vkDestroyPipelineCache(device, g->pipelineCache, nullptr);
    delete g;
    g = nullptr;
    gGl = kOpenGlEs;
    g_vulkan = false;
}

void EndFrame() {
    if (!g) return;
    Submit();
    // Video pictures no texture has shown for a while: their decoder is gone, or cycles through others.
    for (size_t i = 0; i < g->pictures.size();) {
        Picture& p = *g->pictures[i];
        if (!p.kept && p.users == 0 && g->serial - p.usedFrame > 300) {
            DestroyPicture(p);
            g->pictures.erase(g->pictures.begin() + i);
        } else {
            i++;
        }
    }
    // The command buffer just begun was begun in the frame that ends: it is taken back with the
    // rest of that frame when its turn comes again.
    vkEndCommandBuffer(g->commands);
    g->frame = (g->frame + 1) % kFrames;
    g->serial++;
    Recycle(g->frames[g->frame]);
    BeginCommands();
    if (g->pipelinesSaved != g->pipelinesMade && rc::NowNs() - g->pipelineMadeNs > 5'000'000'000LL) SavePipelineCache(false);
}

void Finish() {
    if (!g) return;
    Submit();
    vkQueueWaitIdle(g->queue);
}

GLuint WrapImage(VkImage image, VkFormat format, int width, int height, int levels, bool mutableFormat) {
    GLuint id = 0;
    api::GenTextures(1, &id);
    Texture& t = *g->textures.Get(id);
    t.target = GL_TEXTURE_2D;
    t.owned = false;
    t.flipY = true;
    t.renderable = true;
    t.mutableFormat = mutableFormat && UnormOf(format) != VK_FORMAT_UNDEFINED;
    t.image = image;
    t.format = format;
    t.width = width;
    t.height = height;
    t.levels = levels;
    t.sampling.minFilter = levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR;
    t.sampling.wrapS = t.sampling.wrapT = GL_CLAMP_TO_EDGE;
    t.view = MakeView(image, VK_IMAGE_VIEW_TYPE_2D, format, VK_IMAGE_ASPECT_COLOR_BIT, 0, uint32_t(levels), 0, 1);
    return id;
}

void ImageAcquired(GLuint texture) {
    if (Texture* t = g ? g->textures.Get(texture) : nullptr) t->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

void PrepareRelease(GLuint texture) {
    Texture* t = g ? g->textures.Get(texture) : nullptr;
    if (!t) return;
    for (size_t id = 1; id < g->framebuffers.items.size(); id++)
        if (g->framebuffers.items[id] && g->framebuffers.items[id]->colour == texture) SettleClears(GLuint(id));
    EndPass();
    SetLayout(*t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    Submit();
}

#ifdef __ANDROID__
bool SetExternalBuffer(GLuint texture, AHardwareBuffer* buffer) {
    Texture* t = g ? g->textures.Get(texture) : nullptr;
    if (!t || !buffer || !g->hardwareBuffers || !g->ycbcr) return false;
    for (auto& p : g->pictures) {
        if (p->buffer != buffer) continue;
        ShowPicture(*t, p.get());
        return true;
    }
    VkAndroidHardwareBufferFormatPropertiesANDROID format{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID properties{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    properties.pNext = &format;
    if (!Check(g->getHardwareBufferProperties(g->device, buffer, &properties), "vkGetAndroidHardwareBufferPropertiesANDROID"))
        return false;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);

    auto p = std::make_unique<Picture>();
    // A format Vulkan has no name for (the decoder's own) goes by its external number.
    VkExternalFormatANDROID external{VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID};
    external.externalFormat = format.format == VK_FORMAT_UNDEFINED ? format.externalFormat : 0;
    VkExternalMemoryImageCreateInfo memory{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    memory.pNext = &external;
    memory.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.pNext = &memory;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format.format;
    image.extent = {desc.width, desc.height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!Check(vkCreateImage(g->device, &image, nullptr, &p->image), "vkCreateImage (video)")) return false;
    VkImportAndroidHardwareBufferInfoANDROID import{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import.buffer = buffer;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &import;
    dedicated.image = p->image;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.pNext = &dedicated;
    allocate.allocationSize = properties.allocationSize;
    allocate.memoryTypeIndex = MemoryType(properties.memoryTypeBits, 0);
    if (!Check(vkAllocateMemory(g->device, &allocate, nullptr, &p->memory), "vkAllocateMemory (video)") ||
        !Check(vkBindImageMemory(g->device, p->image, p->memory, 0), "vkBindImageMemory (video)")) {
        vkDestroyImage(g->device, p->image, nullptr);
        if (p->memory) vkFreeMemory(g->device, p->memory, nullptr);
        return false;
    }
    // The colour model and range are the ones the driver names for this buffer, as OpenGL ES
    // uses for an external texture.
    VkSamplerYcbcrConversionCreateInfo conversion{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
    conversion.pNext = external.externalFormat ? &external : nullptr;
    conversion.format = format.format;
    conversion.ycbcrModel = format.suggestedYcbcrModel;
    conversion.ycbcrRange = format.suggestedYcbcrRange;
    conversion.components = format.samplerYcbcrConversionComponents;
    conversion.xChromaOffset = format.suggestedXChromaOffset;
    conversion.yChromaOffset = format.suggestedYChromaOffset;
    p->conversion = ConversionFor(conversion, format.formatFeatures, external.externalFormat);
    if (p->conversion) {
        VkSamplerYcbcrConversionInfo use{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
        use.conversion = p->conversion->conversion;
        p->view = MakeView(p->image, VK_IMAGE_VIEW_TYPE_2D, format.format, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1, &use);
    }
    if (!p->view) {
        vkDestroyImage(g->device, p->image, nullptr);
        vkFreeMemory(g->device, p->memory, nullptr);
        return false;
    }
    AHardwareBuffer_acquire(buffer);  // kept while the picture is: the pointer names it
    p->buffer = buffer;
    g->pictures.push_back(std::move(p));
    ShowPicture(*t, g->pictures.back().get());
    return true;
}
#else
// DRM_FORMAT_MOD_LINEAR
constexpr uint64_t kLinearModifier = 0;

uint32_t ImportPicture(const Nv12Dmabuf& in) {
    if (!g || !g->dmabufs || !g->ycbcr || in.fd < 0) return 0;
    const VkFormat format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    auto p = std::make_unique<Picture>();
    const VkSubresourceLayout planes[2] = {{0, 0, in.stride, 0, 0}, {in.uvOffset, 0, in.stride, 0, 0}};
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifier{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    modifier.drmFormatModifier = kLinearModifier;
    modifier.drmFormatModifierPlaneCount = 2;
    modifier.pPlaneLayouts = planes;
    // Where the planes are in the buffer is said with the image (as a linear DRM format
    // modifier's layout). A device without that extension has a layout of its own for a linear
    // image, which is checked against the buffer's below.
    VkExternalMemoryImageCreateInfo memory{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    memory.pNext = g->drmModifiers ? &modifier : nullptr;
    memory.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.pNext = &memory;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {in.width, in.height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = g->drmModifiers ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR;
    image.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!Check(vkCreateImage(g->device, &image, nullptr, &p->image), "vkCreateImage (video dmabuf)")) return 0;
    if (!g->drmModifiers) {
        VkSubresourceLayout luma{}, chroma{};
        const VkImageSubresource first{VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0}, second{VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0};
        vkGetImageSubresourceLayout(g->device, p->image, &first, &luma);
        vkGetImageSubresourceLayout(g->device, p->image, &second, &chroma);
        // (Some devices count the second plane's place from that plane's own start: then the
        // first plane's size says where it is.)
        const VkDeviceSize chromaAt = chroma.offset ? chroma.offset : luma.size;
        if (luma.offset != 0 || luma.rowPitch != in.stride || chromaAt != in.uvOffset || chroma.rowPitch != in.stride) {
            RC_LOGE("Vulkan: the decoder's pictures have rows of %u bytes and the second plane at %u; the device has no "
                    "VK_EXT_image_drm_format_modifier to be told so, and its own layout is rows of %llu and %llu bytes, the second plane at %llu",
                    in.stride, in.uvOffset, static_cast<unsigned long long>(luma.rowPitch), static_cast<unsigned long long>(chroma.rowPitch),
                    static_cast<unsigned long long>(chromaAt));
            vkDestroyImage(g->device, p->image, nullptr);
            return 0;
        }
    }
    VkMemoryRequirements needs{};
    vkGetImageMemoryRequirements(g->device, p->image, &needs);
    VkMemoryFdPropertiesKHR fdProperties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    uint32_t types = needs.memoryTypeBits;
    if (g->getMemoryFdProperties &&
        g->getMemoryFdProperties(g->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, in.fd, &fdProperties) == VK_SUCCESS &&
        (fdProperties.memoryTypeBits & types))
        types &= fdProperties.memoryTypeBits;
    // Vulkan keeps the descriptor it is given: it gets one of its own.
    const int fd = dup(in.fd);
    const off_t size = lseek(fd, 0, SEEK_END);
    VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import.fd = fd;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &import;
    dedicated.image = p->image;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.pNext = &dedicated;
    allocate.allocationSize = size > 0 ? VkDeviceSize(size) : needs.size;
    allocate.memoryTypeIndex = MemoryType(types, 0);
    if (!Check(vkAllocateMemory(g->device, &allocate, nullptr, &p->memory), "vkAllocateMemory (video dmabuf)")) {
        close(fd);
        vkDestroyImage(g->device, p->image, nullptr);
        return 0;
    }
    if (!Check(vkBindImageMemory(g->device, p->image, p->memory, 0), "vkBindImageMemory (video dmabuf)")) {
        vkDestroyImage(g->device, p->image, nullptr);
        vkFreeMemory(g->device, p->memory, nullptr);
        return 0;
    }
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(g->gpu, format, &properties);
    const VkFormatFeatureFlags features = g->drmModifiers ? properties.optimalTilingFeatures | properties.linearTilingFeatures : properties.linearTilingFeatures;
    VkSamplerYcbcrConversionCreateInfo conversion{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
    conversion.format = format;
    conversion.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    conversion.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    conversion.xChromaOffset = conversion.yChromaOffset =
        features & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT ? VK_CHROMA_LOCATION_MIDPOINT : VK_CHROMA_LOCATION_COSITED_EVEN;
    p->conversion = ConversionFor(conversion, features, 0);
    if (p->conversion) {
        VkSamplerYcbcrConversionInfo use{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
        use.conversion = p->conversion->conversion;
        p->view = MakeView(p->image, VK_IMAGE_VIEW_TYPE_2D, format, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1, &use);
    }
    if (!p->view) {
        vkDestroyImage(g->device, p->image, nullptr);
        vkFreeMemory(g->device, p->memory, nullptr);
        return 0;
    }
    p->kept = true;
    p->handle = g->nextPicture++;
    g->pictures.push_back(std::move(p));
    return g->pictures.back()->handle;
}

static Picture* PictureOf(uint32_t handle) {
    if (!g || !handle) return nullptr;
    for (auto& p : g->pictures)
        if (p->handle == handle) return p.get();
    return nullptr;
}

void ReleasePicture(uint32_t handle) {
    Picture* p = PictureOf(handle);
    if (!p) return;
    for (auto& t : g->textures.items)
        if (t && t->picture == p) t->picture = nullptr;
    ReturnPicture(*p);
    DestroyPicture(*p);
    for (size_t i = 0; i < g->pictures.size(); i++)
        if (g->pictures[i].get() == p) {
            g->pictures.erase(g->pictures.begin() + i);
            break;
        }
}

void SetExternalPicture(GLuint texture, uint32_t handle) {
    Texture* t = g ? g->textures.Get(texture) : nullptr;
    Picture* p = PictureOf(handle);
    if (t && p) ShowPicture(*t, p);
}
#endif

void SetExternalTexture(GLuint external, GLuint texture) {
    if (Texture* t = g ? g->textures.Get(external) : nullptr) t->stand = texture;
}

bool ReadPixels(GLuint texture, std::vector<uint8_t>& rgba) {
    Texture* t = g ? g->textures.Get(texture) : nullptr;
    if (!t || !t->image) return false;
    for (size_t id = 1; id < g->framebuffers.items.size(); id++)
        if (g->framebuffers.items[id] && g->framebuffers.items[id]->colour == texture) SettleClears(GLuint(id));
    SetLayout(*t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const size_t size = size_t(t->width) * t->height * 4;
    const Slice slice = Allocate(size, 16);
    VkBufferImageCopy copy{};
    copy.bufferOffset = slice.offset;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {uint32_t(t->width), uint32_t(t->height), 1};
    vkCmdCopyImageToBuffer(Commands(), t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slice.buffer, 1, &copy);
    Finish();
    rgba.assign(slice.data, slice.data + size);
    return true;
}

GLuint CreateProgram(const char* vertex, const char* fragment, const char* name) {
    if (!g) return 0;
    TranslatedProgram shaders;
    std::string error;
    std::vector<uint32_t> vs, fs;
    if (!Translate(vertex, fragment, shaders, error) || !Compile(shaders, vs, fs, error)) {
        RC_LOGE("Shader %s failed on Vulkan: %s", name, error.c_str());
        return 0;
    }
    const GLuint id = g->programs.Add();
    Program& p = *g->programs.Get(id);
    p.name = name;
    for (const auto& [code, made] : {std::pair{&vs, &p.vertex}, std::pair{&fs, &p.fragment}}) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = code->size() * sizeof(uint32_t);
        info.pCode = code->data();
        if (!Check(vkCreateShaderModule(g->device, &info, nullptr, made), "vkCreateShaderModule")) {
            DeleteProgramNow(p);
            g->programs.Remove(id);
            return 0;
        }
    }
    for (size_t i = 0; i < shaders.uniforms.size(); i++) {
        p.locations.push_back({false, int(i)});
        p.locationNames.push_back(shaders.uniforms[i].name);
    }
    for (size_t i = 0; i < shaders.samplers.size(); i++) {
        p.locations.push_back({true, int(i)});
        p.locationNames.push_back(shaders.samplers[i].name);
        p.external |= shaders.samplers[i].kind == SamplerKind::External;
    }
    p.units.assign(shaders.samplers.size(), 0);
    p.block.assign(size_t(shaders.blockSize), 0);
    p.shaders = std::move(shaders);
    return id;
}

}  // namespace vkgl
}  // namespace rv
