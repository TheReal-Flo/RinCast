// The app's shaders are written once, as OpenGL ES shaders (gfx/*.cpp). For Vulkan they are
// rewritten when a program is built and compiled to SPIR-V with glslang:
//
//   - uniforms outside a block go into one std140 block, shared by both stages, whose layout is
//     worked out here: glUniform*() then writes into a copy of it by name, as on OpenGL ES;
//   - samplers get bindings, and a video picture's samplerExternalOES becomes a sampler2D (the
//     conversion from YCbCr is in the sampler it is bound with);
//   - attributes, varyings and the colour output get locations;
//   - gl_VertexID and gl_InstanceID get their Vulkan names;
//   - depth goes from OpenGL's -1..1 to Vulkan's 0..1;
//   - gl_FragCoord.y counts from the bottom, as on OpenGL, whichever way up the image is.
//
// A shader has to keep to what this understands: declarations of uniforms, attributes and
// varyings at the top level, one per statement or separated by commas, no uniform blocks or
// structs as uniforms of its own. Anything else is reported when the program is built.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rv::vkgl {

enum class UniformType { Float, Int, Vec2, Vec3, Vec4, IVec2, IVec3, IVec4, Mat2, Mat3, Mat4 };

struct ShaderUniform {
    std::string name;
    UniformType type = UniformType::Float;
    int count = 1;   // elements, for an array
    bool array = false;
    int offset = 0;  // in the block
    int stride = 0;  // from one element of an array to the next
};

enum class SamplerKind { Texture2D, Cube, External };

struct ShaderSampler {
    std::string name;
    SamplerKind kind = SamplerKind::Texture2D;
    int binding = 0;
};

struct ShaderAttribute {
    std::string name;
    int location = 0;
    bool integer = false;  // ivec4 and the like: the vertex data goes in as integers
};

struct TranslatedProgram {
    std::string vertex, fragment;  // as Vulkan GLSL
    std::vector<ShaderUniform> uniforms;
    int blockSize = 0;  // 0: no block
    std::vector<ShaderSampler> samplers;
    std::vector<ShaderAttribute> attributes;
    int fragCoordOffset = -1;  // where the block has the two numbers gl_FragCoord.y is made from, or -1
};

// The uniform block's binding; samplers follow from kFirstSamplerBinding.
constexpr int kBlockBinding = 0;
constexpr int kFirstSamplerBinding = 1;

// vertex, fragment: as given to Program::Build (no #version line). False with `error` set when
// a shader has something this doesn't understand.
bool Translate(const char* vertex, const char* fragment, TranslatedProgram& out, std::string& error);

// Both stages to SPIR-V. Checks the block's layout worked out by Translate against glslang's.
bool Compile(const TranslatedProgram& program, std::vector<uint32_t>& vertex, std::vector<uint32_t>& fragment,
             std::string& error);

}  // namespace rv::vkgl
