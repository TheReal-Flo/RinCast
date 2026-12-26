#include "vk_shader.h"

#include <cctype>
#include <cstdlib>
#include <map>
#include <mutex>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

namespace rv::vkgl {

namespace {

bool IsWordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }
bool IsSpace(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

// Comments become a space each, so that nothing below has to know about them.
std::string StripComments(const char* source) {
    std::string out;
    for (const char* p = source; *p;) {
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                if (*p == '\n') out += '\n';
                p++;
            }
            if (*p) p += 2;
            out += ' ';
        } else {
            out += *p++;
        }
    }
    return out;
}

// Where `word` stands as a whole word at or after `from`, or npos.
size_t FindWord(const std::string& s, const std::string& word, size_t from = 0) {
    for (size_t at = s.find(word, from); at != std::string::npos; at = s.find(word, at + 1)) {
        const bool before = at == 0 || !IsWordChar(s[at - 1]);
        const bool after = at + word.size() >= s.size() || !IsWordChar(s[at + word.size()]);
        if (before && after) return at;
    }
    return std::string::npos;
}

void ReplaceWord(std::string& s, const std::string& word, const std::string& with) {
    for (size_t at = FindWord(s, word); at != std::string::npos; at = FindWord(s, word, at + with.size()))
        s.replace(at, word.size(), with);
}

struct Cursor {
    const std::string& s;
    size_t i = 0;
    void Skip() {
        while (i < s.size() && IsSpace(s[i])) i++;
    }
    std::string Word() {
        Skip();
        const size_t begin = i;
        while (i < s.size() && IsWordChar(s[i])) i++;
        return s.substr(begin, i - begin);
    }
    bool Eat(char c) {
        Skip();
        if (i < s.size() && s[i] == c) {
            i++;
            return true;
        }
        return false;
    }
    bool AtEnd() {
        Skip();
        return i >= s.size();
    }
};

struct Declaration {
    std::string layout;         // what layout(...) holds
    std::string interpolation;  // flat, smooth, centroid
    std::string storage;        // uniform, in, out
    std::string precision;
    std::string type;
    struct Variable {
        std::string name;
        int count = 1;
        bool array = false;
    };
    std::vector<Variable> variables;
};

enum class Parsed { NotADeclaration, Ok, Malformed };

// A top-level statement without its ';': a uniform, attribute or varying, or something else.
Parsed ParseDeclaration(const std::string& text, Declaration& d) {
    Cursor c{text};
    for (;;) {
        const size_t before = c.i;
        const std::string word = c.Word();
        if (word == "layout") {
            if (!c.Eat('(')) return Parsed::Malformed;
            const size_t close = text.find(')', c.i);
            if (close == std::string::npos) return Parsed::Malformed;
            d.layout = text.substr(c.i, close - c.i);
            c.i = close + 1;
        } else if (word == "flat" || word == "smooth" || word == "centroid") {
            d.interpolation = word;
        } else if (word == "uniform" || word == "in" || word == "out") {
            if (!d.storage.empty()) return Parsed::Malformed;
            d.storage = word;
        } else if (word == "highp" || word == "mediump" || word == "lowp") {
            d.precision = word;
        } else {
            c.i = before;
            break;
        }
    }
    if (d.storage.empty()) return Parsed::NotADeclaration;  // a constant, a prototype, "precision ..."
    d.type = c.Word();
    if (d.type.empty()) return Parsed::Malformed;
    do {
        Declaration::Variable v;
        v.name = c.Word();
        if (v.name.empty()) return Parsed::Malformed;
        if (c.Eat('[')) {
            const std::string count = c.Word();
            if (count.empty() || !std::isdigit(static_cast<unsigned char>(count[0])) || !c.Eat(']')) return Parsed::Malformed;
            v.count = std::atoi(count.c_str());
            v.array = true;
            if (v.count <= 0) return Parsed::Malformed;
        }
        d.variables.push_back(v);
    } while (c.Eat(','));
    return c.AtEnd() ? Parsed::Ok : Parsed::Malformed;
}

// The number after "location =" in a layout qualifier, or -1.
int LayoutLocation(const std::string& layout) {
    const size_t at = FindWord(layout, "location");
    if (at == std::string::npos) return -1;
    const size_t equals = layout.find('=', at);
    if (equals == std::string::npos) return -1;
    return std::atoi(layout.c_str() + equals + 1);
}

std::string Trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && IsSpace(s[a])) a++;
    while (b > a && IsSpace(s[b - 1])) b--;
    return s.substr(a, b - a);
}

struct Member {
    ShaderUniform uniform;
    std::string type;  // as the shader names it
};

bool UniformTypeOf(const std::string& type, UniformType& out) {
    static const std::map<std::string, UniformType> kTypes = {
        {"float", UniformType::Float}, {"int", UniformType::Int},     {"uint", UniformType::Int},
        {"bool", UniformType::Int},    {"vec2", UniformType::Vec2},   {"vec3", UniformType::Vec3},
        {"vec4", UniformType::Vec4},   {"ivec2", UniformType::IVec2}, {"ivec3", UniformType::IVec3},
        {"ivec4", UniformType::IVec4}, {"mat2", UniformType::Mat2},   {"mat3", UniformType::Mat3},
        {"mat4", UniformType::Mat4}};
    const auto it = kTypes.find(type);
    if (it == kTypes.end()) return false;
    out = it->second;
    return true;
}

// std140: what a member is aligned to and how much it takes.
void Std140(UniformType type, int& align, int& size) {
    switch (type) {
        case UniformType::Float:
        case UniformType::Int: align = 4, size = 4; break;
        case UniformType::Vec2:
        case UniformType::IVec2: align = 8, size = 8; break;
        case UniformType::Vec3:
        case UniformType::IVec3: align = 16, size = 12; break;
        case UniformType::Vec4:
        case UniformType::IVec4: align = 16, size = 16; break;
        case UniformType::Mat2: align = 16, size = 32; break;  // columns as vec4s
        case UniformType::Mat3: align = 16, size = 48; break;
        case UniformType::Mat4: align = 16, size = 64; break;
    }
}

int RoundUp(int value, int to) { return (value + to - 1) / to * to; }

struct Builder {
    TranslatedProgram& program;
    std::string& error;
    std::vector<Member> members;
    std::map<std::string, int> varyings;  // the vertex shader's outputs: name -> location
    int nextAttribute = 0;
    bool fragCoord = false;

    bool Fail(const std::string& what) {
        if (error.empty()) error = what;
        return false;
    }

    bool AddMember(const Declaration& d, const Declaration::Variable& v) {
        UniformType type;
        if (!UniformTypeOf(d.type, type)) return Fail("uniform " + v.name + ": the type " + d.type + " isn't supported");
        for (const Member& m : members) {
            if (m.uniform.name != v.name) continue;
            if (m.type != d.type || m.uniform.count != v.count || m.uniform.array != v.array)
                return Fail("uniform " + v.name + " is declared differently in the two shaders");
            return true;
        }
        Member m;
        m.uniform.name = v.name;
        m.uniform.type = type;
        m.uniform.count = v.count;
        m.uniform.array = v.array;
        m.type = d.type;
        members.push_back(m);
        return true;
    }

    bool AddSampler(const Declaration& d, const Declaration::Variable& v, std::string& out) {
        if (v.array) return Fail("sampler " + v.name + ": arrays of samplers aren't supported");
        SamplerKind kind;
        if (d.type == "sampler2D") kind = SamplerKind::Texture2D;
        else if (d.type == "samplerCube") kind = SamplerKind::Cube;
        else if (d.type == "samplerExternalOES") kind = SamplerKind::External;
        else return Fail("sampler " + v.name + ": the type " + d.type + " isn't supported");
        int binding = -1;
        for (const ShaderSampler& s : program.samplers) {
            if (s.name != v.name) continue;
            if (s.kind != kind) return Fail("sampler " + v.name + " is declared differently in the two shaders");
            binding = s.binding;
        }
        if (binding < 0) {
            binding = kFirstSamplerBinding + int(program.samplers.size());
            program.samplers.push_back({v.name, kind, binding});
        }
        out += "layout(set = 0, binding = " + std::to_string(binding) + ") uniform " +
               (d.precision.empty() ? "" : d.precision + " ") + (kind == SamplerKind::Cube ? "samplerCube " : "sampler2D ") + v.name + ";";
        return true;
    }

    // One declaration, rewritten into `out`.
    bool Rewrite(const Declaration& d, bool fragment, std::string& out) {
        const std::string qualified = (d.precision.empty() ? "" : d.precision + " ") + d.type + " ";
        const std::string interpolation = d.interpolation.empty() ? "" : d.interpolation + " ";
        int location = LayoutLocation(d.layout);
        for (const auto& v : d.variables) {
            if (d.storage == "uniform") {
                if (d.type.find("sampler") != std::string::npos || d.type.find("image") != std::string::npos) {
                    if (!AddSampler(d, v, out)) return false;
                } else if (!AddMember(d, v)) {
                    return false;
                }
                continue;
            }
            if (v.array || d.type.rfind("mat", 0) == 0) return Fail(v.name + ": arrays and matrices between the shaders aren't supported");
            if (!fragment && d.storage == "in") {
                if (location < 0) location = nextAttribute;
                nextAttribute = location + 1;
                ShaderAttribute a;
                a.name = v.name;
                a.location = location;
                a.integer = d.type[0] == 'i' || d.type[0] == 'u';
                program.attributes.push_back(a);
                out += "layout(location = " + std::to_string(location) + ") in " + qualified + v.name + ";";
                location++;
            } else if (!fragment) {
                const int at = int(varyings.size());
                varyings[v.name] = at;
                out += "layout(location = " + std::to_string(at) + ") " + interpolation + "out " + qualified + v.name + ";";
            } else if (d.storage == "in") {
                const auto it = varyings.find(v.name);
                if (it == varyings.end()) return Fail("the fragment shader reads " + v.name + ", which the vertex shader doesn't write");
                out += "layout(location = " + std::to_string(it->second) + ") " + interpolation + "in " + qualified + v.name + ";";
            } else {
                out += "layout(location = 0) out " + qualified + v.name + ";";
            }
        }
        return true;
    }

    // A whole shader: every top-level piece as it is, but for the declarations Rewrite changes.
    bool Stage(const char* source, bool fragment, std::string& out) {
        std::string src = StripComments(source);
        if (fragment && FindWord(src, "gl_FragCoord") != std::string::npos) {
            fragCoord = true;
            ReplaceWord(src, "gl_FragCoord", "rc_FragCoord");
        }
        if (!fragment) {
            ReplaceWord(src, "gl_VertexID", "gl_VertexIndex");
            ReplaceWord(src, "gl_InstanceID", "gl_InstanceIndex");
        }
        size_t start = 0;
        int depth = 0;
        int colourOutputs = 0;
        bool mainFound = false;
        for (size_t i = 0; i < src.size(); i++) {
            const char c = src[i];
            if (depth == 0 && c == '#' && Trimmed(src.substr(start, i - start)).empty()) {
                size_t end = src.find('\n', i);
                if (end == std::string::npos) end = src.size();
                const std::string line = src.substr(i, end - i);
                // A video picture is an ordinary sampler here, which needs no extension.
                if (line.find("#extension") == std::string::npos || line.find("external") == std::string::npos) out += line;
                out += '\n';
                i = end;
                start = end + 1;
                continue;
            }
            if (c == '{' || c == '(') depth++;
            if (c == '}' || c == ')') depth--;
            if (depth != 0 || (c != ';' && c != '}')) continue;
            std::string piece = src.substr(start, i + 1 - start);
            start = i + 1;
            if (piece.find('{') != std::string::npos) {
                Cursor cursor{piece};
                const std::string first = cursor.Word();
                if (first == "uniform" || first == "layout" || first == "buffer")
                    return Fail("uniform blocks in a shader aren't supported: " + Trimmed(piece).substr(0, 60));
                // The vertex shader's main() gets a caller that corrects the depth.
                if (!fragment && first == "void" && cursor.Word() == "main") {
                    const size_t at = FindWord(piece, "main");
                    piece.replace(at, 4, "rc_main");
                    mainFound = true;
                }
                out += piece;
                continue;
            }
            Declaration d;
            const Parsed parsed = ParseDeclaration(piece.substr(0, piece.size() - 1), d);
            if (parsed == Parsed::Malformed) return Fail("can't read the declaration: " + Trimmed(piece));
            if (parsed == Parsed::NotADeclaration) {
                out += piece;
                continue;
            }
            if (fragment && d.storage == "out" && (++colourOutputs > 1 || d.variables.size() > 1))
                return Fail("more than one colour output isn't supported");
            out += '\n';
            if (!Rewrite(d, fragment, out)) return false;
        }
        out += src.substr(start);
        if (!fragment) {
            if (!mainFound) return Fail("the vertex shader has no main()");
            // OpenGL's clip space has z from -w to w, Vulkan's from 0 to w.
            out += "\nvoid main() {\n    rc_main();\n    gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n}\n";
        }
        return true;
    }
};

std::once_flag g_glslangOnce;

}  // namespace

bool Translate(const char* vertex, const char* fragment, TranslatedProgram& out, std::string& error) {
    out = {};
    error.clear();
    Builder b{out, error};
    std::string vs, fs;
    if (!b.Stage(vertex, false, vs) || !b.Stage(fragment, true, fs)) return false;

    if (b.fragCoord) {
        Member m;
        m.uniform.name = "rc_fragY";
        m.uniform.type = UniformType::Vec2;
        m.type = "vec2";
        b.members.push_back(m);
    }
    std::string block;
    if (!b.members.empty()) {
        int at = 0;
        block = "layout(std140, set = 0, binding = " + std::to_string(kBlockBinding) + ") uniform RcUniforms {\n";
        for (Member& m : b.members) {
            int align = 0, size = 0;
            Std140(m.uniform.type, align, size);
            if (m.uniform.array) {
                align = 16;
                size = RoundUp(size, 16);
            }
            m.uniform.stride = size;
            m.uniform.offset = RoundUp(at, align);
            at = m.uniform.offset + size * m.uniform.count;
            block += std::string("    ") + (m.type == "bool" ? "" : "highp ") + m.type + " " + m.uniform.name +
                     (m.uniform.array ? "[" + std::to_string(m.uniform.count) + "]" : "") + ";\n";
            if (m.uniform.name == "rc_fragY") out.fragCoordOffset = m.uniform.offset;
            out.uniforms.push_back(m.uniform);
        }
        block += "};\n";
        out.blockSize = RoundUp(at, 16);
    }
    const std::string head = "#version 310 es\nprecision highp float;\n" + block;
    out.vertex = head + vs;
    // gl_FragCoord.y from the bottom of the picture, as on OpenGL: an image whose first row is
    // the picture's top (an OpenXR swapchain's) has rc_fragY = (height, -1), any other (0, 1).
    out.fragment = head +
                   (b.fragCoord ? "#define rc_FragCoord vec4(gl_FragCoord.x, rc_fragY.x + rc_fragY.y * gl_FragCoord.y, gl_FragCoord.zw)\n" : "") +
                   fs;
    return true;
}

bool Compile(const TranslatedProgram& t, std::vector<uint32_t>& vertex, std::vector<uint32_t>& fragment, std::string& error) {
    std::call_once(g_glslangOnce, [] { glslang::InitializeProcess(); });
    const EShMessages messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    glslang::TShader vs(EShLangVertex), fs(EShLangFragment);
    const auto parse = [&](glslang::TShader& shader, EShLanguage stage, const std::string& source, const char* name) {
        const char* text = source.c_str();
        shader.setStrings(&text, 1);
        shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
        shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
        shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
        if (shader.parse(GetDefaultResources(), 310, false, messages)) return true;
        error = std::string(name) + " shader: " + shader.getInfoLog();
        return false;
    };
    if (!parse(vs, EShLangVertex, t.vertex, "vertex") || !parse(fs, EShLangFragment, t.fragment, "fragment")) return false;
    glslang::TProgram program;
    program.addShader(&vs);
    program.addShader(&fs);
    if (!program.link(messages)) {
        error = std::string("link: ") + program.getInfoLog();
        return false;
    }
    glslang::SpvOptions options;
    options.disableOptimizer = true;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangVertex), vertex, &options);
    glslang::GlslangToSpv(*program.getIntermediate(EShLangFragment), fragment, &options);
    if (vertex.empty() || fragment.empty()) {
        error = "no SPIR-V came out";
        return false;
    }
    // The block's layout as worked out in Translate has to be the compiler's: glUniform*()
    // writes by these offsets.
    if (program.buildReflection(EShReflectionAllBlockVariables)) {
        for (const ShaderUniform& u : t.uniforms) {
            int index = program.getReflectionIndex(u.name.c_str());
            if (index < 0) index = program.getReflectionIndex((u.name + "[0]").c_str());
            if (index < 0) continue;
            const int offset = program.getUniform(index).offset;
            if (offset >= 0 && offset != u.offset) {
                error = "uniform " + u.name + " is at " + std::to_string(offset) + " in the block, not at " + std::to_string(u.offset);
                return false;
            }
        }
    }
    return true;
}

}  // namespace rv::vkgl
