// The app's OpenGL ES calls carried out on Vulkan.
//
// The app draws with a small part of OpenGL ES 3 (gfx/gl_api.h lists it). Where a headset's
// OpenXR runtime takes Vulkan and not OpenGL ES (SteamVR on the Steam Frame), or Vulkan is
// asked for, the same calls arrive here instead of at the OpenGL ES library: textures become
// images, framebuffers render passes, programs and the state set between draws pipelines. The
// renderers and their shaders are the same on both, which is what keeps the two alike.
//
// Rows of an image: OpenGL's first row is the picture's bottom, Vulkan's the top. Images the
// app renders to and samples from itself keep OpenGL's order here (nothing in the shaders or
// texture coordinates changes). Images handed to someone else, an OpenXR swapchain's, are
// Vulkan's way up: drawing into those is flipped, with the viewport.
//
// One thread only, the one that draws, as with an OpenGL ES context.
#pragma once

#include <vulkan/vulkan.h>

#include <string>
#include <vector>

#include "../gl.h"

#ifdef __ANDROID__
struct AHardwareBuffer;
#endif

namespace rv::vkgl {

// What vkgl uses of a device where the device has it, for whoever creates the device (the
// OpenXR runtime has its own list to add). The structures point into each other: keep the
// DeviceRequest where it is while VkDeviceCreateInfo uses it.
struct DeviceRequest {
    std::vector<const char*> extensions;
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    uint32_t queueFamily = 0;  // one that draws
};
// False when the device can't be used (older than Vulkan 1.1, no queue that draws).
bool DescribeDevice(VkPhysicalDevice device, DeviceRequest& request);

struct DeviceInfo {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    std::vector<const char*> extensions;  // the ones the device was created with
    std::string cacheDir;                 // for the pipeline cache; empty: none kept
};

// Takes the device (which stays its creator's to destroy, after Shutdown) and sends the app's
// OpenGL ES calls here from now on.
bool Init(const DeviceInfo& info);
void Shutdown();

// Submits what was drawn since the last frame and frees what the frame before last used.
// Once per displayed frame.
void EndFrame();
// Submits everything and waits for the GPU: before an image wrapped below is destroyed.
void Finish();

// An image owned by someone else (an OpenXR swapchain's) as a texture, to attach to a
// framebuffer. Its first row is the picture's top. mutableFormat: it may be viewed as UNORM,
// which sRGB images need for GL_FRAMEBUFFER_SRGB_EXT switched off. glDeleteTextures lets go of
// it; the image itself stays.
GLuint WrapImage(VkImage image, VkFormat format, int width, int height, int levels, bool mutableFormat);
// A wrapped image just acquired from its swapchain: it is a colour attachment now.
void ImageAcquired(GLuint texture);
// Before it is released to the swapchain: made a colour attachment again, and everything drawn
// to it submitted.
void PrepareRelease(GLuint texture);

// Whether sRGB images may be written to as they are (GL_EXT_sRGB_write_control): only when
// every image drawn to with that off can be viewed as UNORM. Off until set.
void SetSrgbWriteControl(bool available);

// A decoded video picture as an external texture's contents (GL_TEXTURE_EXTERNAL_OES).
#ifdef __ANDROID__
// Imported once per buffer and kept while the decoder reuses its buffers.
bool SetExternalBuffer(GLuint texture, AHardwareBuffer* buffer);
#else
// A V4L2 decoder's NV12 picture (BT.709, narrow range), as one dmabuf with both planes.
struct Nv12Dmabuf {
    int fd = -1;
    uint32_t width = 0, height = 0;
    uint32_t stride = 0;    // of both planes
    uint32_t uvOffset = 0;  // where the second plane starts
};
// Imported once and kept until released. 0 when it can't be imported.
uint32_t ImportPicture(const Nv12Dmabuf& picture);
void ReleasePicture(uint32_t picture);
void SetExternalPicture(GLuint texture, uint32_t picture);
#endif

// For tests: an ordinary RGBA texture as an external texture's contents, and a texture's
// pixels (level 0, rows as stored).
void SetExternalTexture(GLuint external, GLuint texture);
bool ReadPixels(GLuint texture, std::vector<uint8_t>& rgba);

// Builds a program from OpenGL ES shader sources (Program::Build); 0 when it can't.
GLuint CreateProgram(const char* vertex, const char* fragment, const char* name);

}  // namespace rv::vkgl
