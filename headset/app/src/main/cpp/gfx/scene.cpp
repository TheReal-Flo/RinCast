#include "scene.h"

#include <cstring>
#include <vector>

#ifndef GL_FRAMEBUFFER_SRGB_EXT
#define GL_FRAMEBUFFER_SRGB_EXT 0x8DB9  // GL_EXT_sRGB_write_control
#endif

namespace rv {

// Video into an sRGB layer image without the hardware's sRGB encoding, for as long as it's in
// scope (see m_rawSrgbWrites): the shaders' ToLayer() then leaves the gamma-encoded values alone.
struct RawSrgbWrites {
    explicit RawSrgbWrites(bool on) : on(on) {
        if (on) glDisable(GL_FRAMEBUFFER_SRGB_EXT);
    }
    ~RawSrgbWrites() {
        if (on) glEnable(GL_FRAMEBUFFER_SRGB_EXT);
    }
    bool on;
};

// Panel: a strip grid with u in [0,1] across, v in [0,1] down. The vertex
// shader bends it around a vertical cylinder centred `radius` behind the
// panel when uRadius > 0 (arc length == width).
static const char* kPanelVs = R"(
layout(location = 0) in vec2 aUv;
uniform mat4 uMvp;
uniform vec2 uSize;     // meters
uniform float uRadius;  // meters, 0 = flat
out vec2 vUv;
out vec2 vLocal;
void main() {
    vec2 local = vec2((aUv.x - 0.5) * uSize.x, (0.5 - aUv.y) * uSize.y);
    vec3 p = vec3(local, 0.0);
    if (uRadius > 0.0) {
        float a = local.x / uRadius;
        p = vec3(sin(a) * uRadius, local.y, uRadius - cos(a) * uRadius);
    }
    vUv = aUv;
    vLocal = local;
    gl_Position = uMvp * vec4(p, 1.0);
}
)";

static const char* kPanelFsCommon = R"(
uniform float uOpacity;
uniform float uBrightness;
uniform vec2 uSize;
uniform float uCorner;
uniform int uHole;
in vec2 vUv;
in vec2 vLocal;
out vec4 oColor;
float cornerMask() {
    vec2 q = abs(vLocal) - uSize * 0.5 + uCorner;
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - uCorner;
    return clamp(0.5 - d / max(fwidth(d), 1e-5), 0.0, 1.0);
}
)";

static const char* kPanel2DFs = R"(
uniform sampler2D uTex;
void main() {
    float m = cornerMask();
    if (uHole == 1) { if (m < 0.5) discard; oColor = vec4(0.0); return; }
    // UI textures are y-up (rendered via FBO): flip v.
    vec4 c = texture(uTex, vec2(vUv.x, 1.0 - vUv.y));
    // Clears what's behind by the canvas's coverage (blended with ZERO, ONE_MINUS_SRC_ALPHA).
    if (uHole == 2) { if (c.a < 0.02) discard; oColor = vec4(0.0, 0.0, 0.0, c.a); return; }
    oColor = vec4(c.rgb * uBrightness, c.a) * uOpacity * m;
    // Clear parts (around the canvas's rounded card) mustn't hide what's behind them.
    if (oColor.a < 0.02) discard;
}
)";

static const char* kPanelExtFs = R"(
uniform samplerExternalOES uTex;
uniform vec4 uCrop;      // where the picture is in the decoder's buffer: offset.xy, scale.zw
uniform vec4 uCropEdge;  // the least (xy) and the most (zw) a sample may be at: not into the padding
void main() {
    float m = cornerMask();
    if (uHole == 1) { if (m < 0.5) discard; oColor = vec4(0.0); return; }
    // Video is gamma encoded; linearize because eye buffers are sRGB targets.
    vec3 g = texture(uTex, clamp(uCrop.xy + vUv * uCrop.zw, uCropEdge.xy, uCropEdge.zw)).rgb;
    vec4 c = vec4(mix(g / 12.92, pow((g + 0.055) / 1.055, vec3(2.4)), step(0.04045, g)), 1.0);
    oColor = vec4(c.rgb * uBrightness, 1.0) * uOpacity * m;
    if (oColor.a < 0.02) discard;
}
)";

static const char* kBeamVs = R"(
layout(location = 0) in vec4 aPos;   // xyz, t (0 at start, 1 at end)
layout(location = 1) in float aSide;
uniform mat4 uViewProj;
out float vT;
out float vSide;
void main() { vT = aPos.w; vSide = aSide; gl_Position = uViewProj * vec4(aPos.xyz, 1.0); }
)";
static const char* kBeamFs = R"(
uniform vec4 uStart;
uniform vec4 uEnd;
in float vT;
in float vSide;
out vec4 oColor;
void main() {
    vec4 c = mix(uStart, uEnd, vT);
    float edge = 1.0 - abs(vSide);
    c.a *= smoothstep(0.0, 0.6, edge);
    oColor = vec4(c.rgb * c.a, c.a);
}
)";

static const char* kDotVs = R"(
uniform mat4 uViewProj;
uniform vec3 uCenter;
uniform vec3 uRight;
uniform vec3 uUp;
out vec2 vP;
void main() {
    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)) * 2.0 - 1.0;
    vP = c;
    gl_Position = uViewProj * vec4(uCenter + uRight * c.x + uUp * c.y, 1.0);
}
)";
static const char* kDotFs = R"(
uniform vec4 uColor;
in vec2 vP;
out vec4 oColor;
void main() {
    float r = length(vP);
    float core = 1.0 - smoothstep(0.55, 0.65, r);
    float ring = (1.0 - smoothstep(0.85, 1.0, r)) * 0.35;
    float a = max(core, ring) * uColor.a;
    vec3 col = mix(uColor.rgb, vec3(1.0), core * 0.3);
    oColor = vec4(col * a, a);
}
)";

static const char* kBlitVs = R"(
uniform vec4 uRect;   // u0 v0 u1 v1
out vec2 vUv;
void main() {
    // Fullscreen triangle: c is (0,0), (2,0), (0,2); the screen spans c = 0..1,
    // so c itself is the 0..1 coordinate across the viewport.
    vec2 c = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vUv = mix(uRect.xy, uRect.zw, c);
    gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);
}
)";
// Foveated encoding (rc::VrFoveationMetadata): where a point of the full picture is in the
// squeezed frame. uv over both eyes side by side, y from the top.
static const char* kFoveateFs = R"(
uniform int uFoveated;
uniform vec4 uFoveaStart;   // left eye x, y, right eye x, y
uniform vec3 uFoveaLayout;  // size, density x, density y
float FoveaAxis(float u, float a, float s) {
    float F = uFoveaLayout.x;
    float e = u < a ? u * s : u < a + F ? a * s + (u - a) : a * s + F + (u - a - F) * s;
    return e / (F + (1.0 - F) * s);
}
vec2 Foveate(vec2 uv) {
    if (uFoveated == 0) return uv;
    float eye = uv.x < 0.5 ? 0.0 : 1.0;
    vec2 a = eye < 0.5 ? uFoveaStart.xy : uFoveaStart.zw;
    float x = FoveaAxis(uv.x * 2.0 - eye, a.x, uFoveaLayout.y);
    return vec2((x + eye) * 0.5, FoveaAxis(uv.y, a.y, uFoveaLayout.z));
}
// Whether the frame has every pixel of this point: all of a frame that isn't foveated, and
// the full-density square of one that is.
bool FullDetail(vec2 uv) {
    if (uFoveated == 0) return true;
    float eye = uv.x < 0.5 ? 0.0 : 1.0;
    vec2 a = eye < 0.5 ? uFoveaStart.xy : uFoveaStart.zw;
    vec2 p = vec2(uv.x * 2.0 - eye, uv.y);
    return all(greaterThanEqual(p, a)) && all(lessThan(p, a + uFoveaLayout.x));
}
)";
// Catmull-Rom interpolation of TAP(coordinate) around `at`, a position in pixels of size
// `px`, through nine bilinear samples instead of sixteen single ones. Where a picture is
// enlarged, one bilinear sample a pixel blurs it and lets its pixel grid show through as
// shimmer; this keeps more of both (measured with tools/clarity-bench).
#define RC_CATMULL_ROM(TAP, at, px)                                                              \
    "vec2 c_ = floor((" at ") - 0.5) + 0.5, f_ = (" at ") - c_;\n"                                \
    "vec2 w0_ = f_ * (-0.5 + f_ * (1.0 - 0.5 * f_)), w1_ = 1.0 + f_ * f_ * (-2.5 + 1.5 * f_);\n"  \
    "vec2 w2_ = f_ * (0.5 + f_ * (2.0 - 1.5 * f_)), w3_ = f_ * f_ * (-0.5 + 0.5 * f_);\n"         \
    "vec2 w12_ = w1_ + w2_;\n"                                                                    \
    "vec2 t0_ = (c_ - 1.0) * (" px "), t12_ = (c_ + w2_ / w12_) * (" px "), t3_ = (c_ + 2.0) * (" px ");\n" \
    "vec3 sum_ = " TAP "(vec2(t0_.x, t0_.y)) * (w0_.x * w0_.y) + " TAP "(vec2(t12_.x, t0_.y)) * (w12_.x * w0_.y) + " TAP "(vec2(t3_.x, t0_.y)) * (w3_.x * w0_.y)\n" \
    "    + " TAP "(vec2(t0_.x, t12_.y)) * (w0_.x * w12_.y) + " TAP "(vec2(t12_.x, t12_.y)) * (w12_.x * w12_.y) + " TAP "(vec2(t3_.x, t12_.y)) * (w3_.x * w12_.y)\n" \
    "    + " TAP "(vec2(t0_.x, t3_.y)) * (w0_.x * w3_.y) + " TAP "(vec2(t12_.x, t3_.y)) * (w12_.x * w3_.y) + " TAP "(vec2(t3_.x, t3_.y)) * (w3_.x * w3_.y);\n"
// A point of a decoded picture (uv 0..1 across it), sharpened when asked for.
//
// The headset's compositor stretches the picture to its display, most in the middle of the
// lens, and that softens it. Sharpening gives fine contrast back: each pixel is pushed away
// from the average of its four neighbours, more where they are alike and less at an edge that
// is strong already, which keeps edges from ringing. The approach is that of AMD's FidelityFX
// Contrast Adaptive Sharpening. Measured with tools/clarity-bench, the picture is closest to
// what a game would show drawn straight at the display's pixels at a strength of about 0.6.
// The setting starts a little below that: a Quest's compositor sharpens as well.
static const char* kVideoFs = R"(
uniform samplerExternalOES uTex;
uniform vec4 uCrop;      // where the picture is in the decoder's buffer: offset.xy, scale.zw
uniform vec4 uCropEdge;  // the least (xy) and the most (zw) a sample may be at: not into the padding
uniform vec3 uSharpen;   // strength, 0 = off (x); one pixel of the picture in texture coordinates (yz)
uniform int uFine;       // 1: the squeezed part of a foveated frame through VideoStretched
vec3 Texel(vec2 t) { return texture(uTex, clamp(t, uCropEdge.xy, uCropEdge.zw)).rgb; }
vec3 Video(vec2 uv) {
    vec2 t = uCrop.xy + uv * uCrop.zw;
    vec3 c = Texel(t);
    if (uSharpen.x <= 0.0) return c;
    vec3 n = Texel(t - vec2(0.0, uSharpen.z)), s = Texel(t + vec2(0.0, uSharpen.z));
    vec3 w = Texel(t - vec2(uSharpen.y, 0.0)), e = Texel(t + vec2(uSharpen.y, 0.0));
    vec3 lo = min(c, min(min(n, s), min(w, e))), hi = max(c, max(max(n, s), max(w, e)));
    // How far the brightest and darkest of them are from clipping, against how bright they are.
    vec3 room = sqrt(clamp(min(lo, 1.0 - hi) / max(hi, vec3(1e-4)), 0.0, 1.0));
    vec3 k = room * (-0.2 * uSharpen.x);
    return clamp((c + (n + s + w + e) * k) / (1.0 + 4.0 * k), 0.0, 1.0);
}
// The same point where a foveated frame was squeezed, and is stretched back here: with one
// bilinear sample and no sharpening, or (uFine, with Upscaling on) a Catmull-Rom filter, which
// is 0.6 dB closer there for nine samples a pixel. The cheap way is the usual one: this is the
// part of the picture the eyes aren't on, and most of its pixels.
vec3 VideoStretched(vec2 uv) {
    if (uFine == 0 || uSharpen.y <= 0.0) return Texel(uCrop.xy + uv * uCrop.zw);
)"
    RC_CATMULL_ROM("Texel", "(uCrop.xy + uv * uCrop.zw) / uSharpen.yz", "uSharpen.yz")
    R"(    return clamp(sum_, 0.0, 1.0);
}
// A point of the picture as it was before any squeezing (uv 0..1 across both eyes, y from the top).
vec3 Picture(vec2 uv) { return FullDetail(uv) ? Video(Foveate(uv)) : VideoStretched(Foveate(uv)); }
)";
static const char* kBlitExtFs = R"(
in vec2 vUv;
out vec4 oColor;
// Layer swapchains are sRGB: ToLayer() linearizes the gamma-encoded video, or with sRGB writes
// off leaves it as it is.
void main() {
    vec3 g = Picture(vec2(vUv.x, 1.0 - vUv.y));
    oColor = vec4(ToLayer(g), 1.0);
}
)";
// The video as it is, gamma-encoded: what the upscaler and frame generation work from.
static const char* kBlitExtGammaFs = R"(
in vec2 vUv;
out vec4 oColor;
void main() { oColor = vec4(Picture(vec2(vUv.x, 1.0 - vUv.y)), 1.0); }
)";
// The kept picture enlarged into a larger layer (the "Upscaling" setting). The compositor
// then has less stretching left to do with its one bilinear sample, which is where a stream
// loses most of its sharpness: measured, a 100% stream shown through a layer one and a half
// times its size is 1.5 dB closer to what the display could show, and shimmers less. (Up to
// 1.2.x this was Snapdragon Game Super Resolution. Catmull-Rom on the sharpened picture came
// out closer to the original, with a fifth less shimmer, for fewer samples.)
static const char* kEnlargeFs =
    R"(
uniform sampler2D uTex;
uniform vec4 uViewport;  // 1/width, 1/height, width, height of the kept picture
in vec2 vUv;
out vec4 oColor;
vec3 Kept(vec2 t) { return texture(uTex, t).rgb; }
void main() {
)"
    RC_CATMULL_ROM("Kept", "vUv * uViewport.zw", "uViewport.xy")
    R"(    oColor = vec4(ToLayer(clamp(sum_, 0.0, 1.0)), 1.0);
}
)";
static const char* kKeptFs = R"(
uniform sampler2D uTex;
in vec2 vUv;
out vec4 oColor;
void main() {
    vec3 g = texture(uTex, vUv).rgb;
    oColor = vec4(ToLayer(g), 1.0);
}
)";
// The kept picture has its top at v = 0; so does the motion field, whose y points down.
static const char* kKeptMovedFs = R"(
uniform sampler2D uTex;
uniform mediump sampler2D uMotion;
uniform vec2 uScale;
uniform vec2 uField;
in vec2 vUv;
out vec4 oColor;
void main() {
    vec2 uv = vec2(vUv.x, 1.0 - vUv.y);
    vec2 m = texture(uMotion, uv * uField).rg;
    uv -= m * uScale;
    float eye = step(0.5, vUv.x);
    uv.x = clamp(uv.x, eye * 0.5, 0.5 + eye * 0.5);
    vec3 g = texture(uTex, vec2(uv.x, 1.0 - uv.y)).rgb;
    oColor = vec4(ToLayer(g), 1.0);
}
)";
static const char* kBlit2DFs = R"(
uniform sampler2D uTex;
in vec2 vUv;
out vec4 oColor;
void main() { oColor = texture(uTex, vUv); }
)";

static std::string WithExt(const char* fs) {
    return std::string("#extension GL_OES_EGL_image_external_essl3 : require\n") + kPanelFsCommon + fs;
}

bool SceneRenderer::Init() {
    bool ok = m_panel2D.Build(kPanelVs, (std::string(kPanelFsCommon) + kPanel2DFs).c_str(), "panel2d");
    // GLSL requires #extension before any other statement: build the source with it first.
    const std::string extFs = WithExt(kPanelExtFs);
    ok &= m_panelExt.Build(kPanelVs, extFs.c_str(), "panelExt");
    ok &= m_beam.Build(kBeamVs, kBeamFs, "beam");
    ok &= m_dot.Build(kDotVs, kDotFs, "dot");
    // The video is gamma encoded and the layer images are sRGB. With sRGB writes switched off
    // (GL_EXT_sRGB_write_control) its values go in as they are; otherwise every pixel is decoded
    // to linear (three pow()s) for the hardware to encode right back, for the same bytes.
    const char* glExtensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    m_rawSrgbWrites = glExtensions && std::strstr(glExtensions, "GL_EXT_sRGB_write_control");
    const std::string toLayer = m_rawSrgbWrites
        ? "vec3 ToLayer(vec3 g) { return g; }\n"
        : "vec3 ToLayer(vec3 g) { return mix(g / 12.92, pow((g + 0.055) / 1.055, vec3(2.4)), step(0.04045, g)); }\n";
    const std::string ext = "#extension GL_OES_EGL_image_external_essl3 : require\n";
    const std::string blitExt = ext + toLayer + kFoveateFs + kVideoFs + kBlitExtFs;
    const std::string blitExtGamma = ext + kFoveateFs + kVideoFs + kBlitExtGammaFs;
    // Optional: without it, upscaling just stays off.
    m_upscalerReady = m_blitExtGamma.Build(kBlitVs, blitExtGamma.c_str(), "blitExtGamma");
    m_upscalerReady = m_enlarge.Build(kBlitVs, (toLayer + kEnlargeFs).c_str(), "enlarge") && m_upscalerReady;
    m_upscalerReady = m_kept.Build(kBlitVs, (toLayer + kKeptFs).c_str(), "kept") && m_upscalerReady;
    m_upscalerReady = m_keptMoved.Build(kBlitVs, (toLayer + kKeptMovedFs).c_str(), "keptMoved") && m_upscalerReady;
    ok &= m_blitExt.Build(kBlitVs, blitExt.c_str(), "blitExt");
    ok &= m_blit2D.Build(kBlitVs, kBlit2DFs, "blit2d");

    // Grid: (segments + 1) x 2 vertices as a triangle strip.
    std::vector<float> verts;
    for (int i = 0; i <= m_gridSegments; i++) {
        const float u = float(i) / m_gridSegments;
        verts.insert(verts.end(), {u, 0.f, u, 1.f});
    }
    glGenVertexArrays(1, &m_gridVao);
    glGenBuffers(1, &m_gridVbo);
    glBindVertexArray(m_gridVao);
    glBindBuffer(GL_ARRAY_BUFFER, m_gridVbo);
    glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(verts.size() * sizeof(float)), verts.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindVertexArray(0);
    return ok;
}

void SceneRenderer::Panel(const PanelDraw& p) {
    if (p.opacity <= 0.001f && !p.holePunch) return;
    const Program& prog = p.source == PanelSource::External ? m_panelExt : m_panel2D;
    prog.Use();
    const Mat4 mvp = m_viewProj * Mat4::FromPose(p.pose);
    glUniformMatrix4fv(prog.Uniform("uMvp"), 1, GL_FALSE, mvp.m);
    glUniform2f(prog.Uniform("uSize"), p.width, p.height);
    glUniform1f(prog.Uniform("uRadius"), p.radiusM);
    glUniform1f(prog.Uniform("uOpacity"), p.opacity);
    glUniform1f(prog.Uniform("uBrightness"), p.brightness);
    glUniform1f(prog.Uniform("uCorner"), p.cornerRadius);
    glUniform1i(prog.Uniform("uHole"), !p.holePunch ? 0 : p.holeFromAlpha ? 2 : 1);
    if (p.source == PanelSource::External) {
        glUniform4f(prog.Uniform("uCrop"), p.crop.offset[0], p.crop.offset[1], p.crop.scale[0], p.crop.scale[1]);
        glUniform4f(prog.Uniform("uCropEdge"), p.crop.least[0], p.crop.least[1], p.crop.most[0], p.crop.most[1]);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(p.source == PanelSource::External ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D, p.texture);
    glUniform1i(prog.Uniform("uTex"), 0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (p.holePunch) glBlendFunc(p.holeFromAlpha ? GL_ZERO : GL_ONE, p.holeFromAlpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ZERO);
    // Panels hide each other per pixel, whatever order they come in. One fading in or out
    // doesn't hide what's drawn after it.
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(p.opacity >= 0.98f || p.holePunch ? GL_TRUE : GL_FALSE);
    glBindVertexArray(m_gridVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, (m_gridSegments + 1) * 2);
    glBindVertexArray(0);
}

void SceneRenderer::Beam(const Vec3& from, const Vec3& to, float width, const Color& start, const Color& end) {
    const Vec3 dir = Normalize(to - from);
    const Vec3 toEye = Normalize(m_eye - (from + to) * 0.5f);
    const Vec3 side = Normalize(Cross(dir, toEye)) * (width * 0.5f);
    const float verts[] = {
        from.x - side.x, from.y - side.y, from.z - side.z, 0, -1,
        from.x + side.x, from.y + side.y, from.z + side.z, 0, 1,
        to.x - side.x,   to.y - side.y,   to.z - side.z,   1, -1,
        to.x + side.x,   to.y + side.y,   to.z + side.z,   1, 1,
    };
    static GLuint vao = 0, vbo = 0;
    if (!vao) {
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)(4 * sizeof(float)));
    }
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
    m_beam.Use();
    glUniformMatrix4fv(m_beam.Uniform("uViewProj"), 1, GL_FALSE, m_viewProj.m);
    glUniform4f(m_beam.Uniform("uStart"), start.r, start.g, start.b, start.a);
    glUniform4f(m_beam.Uniform("uEnd"), end.r, end.g, end.b, end.a);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
}

void SceneRenderer::Dot(const Vec3& position, const Vec3& normal, float radius, const Color& c) {
    const Vec3 n = Normalize(normal);
    const Vec3 ref = std::fabs(n.y) > 0.9f ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    const Vec3 right = Normalize(Cross(ref, n)) * radius;
    const Vec3 up = Normalize(Cross(n, right)) * radius;
    m_dot.Use();
    glUniformMatrix4fv(m_dot.Uniform("uViewProj"), 1, GL_FALSE, m_viewProj.m);
    const Vec3 center = position + n * 0.002f;
    glUniform3f(m_dot.Uniform("uCenter"), center.x, center.y, center.z);
    glUniform3f(m_dot.Uniform("uRight"), right.x, right.y, right.z);
    glUniform3f(m_dot.Uniform("uUp"), up.x, up.y, up.z);
    glUniform4f(m_dot.Uniform("uColor"), c.r, c.g, c.b, c.a);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void SceneRenderer::ControllerOrb(const Pose& aim, const Color& c) {
    const Vec3 toEye = Normalize(m_eye - aim.position);
    Dot(aim.position, toEye, 0.012f, c);
}

// Before a draw that covers the whole bound image: what it held isn't needed. Without this a
// tiled GPU, as the headsets have, first loads the old picture into every tile it is about to
// draw over, and for the game's picture that is millions of pixels read for nothing in the
// part of the frame the compositor waits for.
static void DiscardTarget() {
    const GLenum colour = GL_COLOR_ATTACHMENT0;
    glDisable(GL_SCISSOR_TEST);
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &colour);
}

// The squeeze of a foveated VR frame, or none.
static void SetFoveation(const Program& p, const VideoFoveation* f) {
    glUniform1i(p.Uniform("uFoveated"), f ? 1 : 0);
    if (!f) return;
    glUniform4f(p.Uniform("uFoveaStart"), f->start[0][0], f->start[0][1], f->start[1][0], f->start[1][1]);
    glUniform3f(p.Uniform("uFoveaLayout"), f->size, f->density[0], f->density[1]);
}

// Where the picture is in its texture and how much it is sharpened (kVideoFs).
static void SetVideo(const Program& p, const VideoCrop* crop, float sharpen, bool fine) {
    static const VideoCrop kWhole;
    const VideoCrop& c = crop ? *crop : kWhole;
    glUniform4f(p.Uniform("uCrop"), c.offset[0], c.offset[1], c.scale[0], c.scale[1]);
    glUniform4f(p.Uniform("uCropEdge"), c.least[0], c.least[1], c.most[0], c.most[1]);
    glUniform3f(p.Uniform("uSharpen"), c.texel[0] > 0 ? sharpen : 0.f, c.texel[0], c.texel[1]);
    glUniform1i(p.Uniform("uFine"), fine ? 1 : 0);
}

void SceneRenderer::BlitExternal(GLuint texture, int width, int height, const VideoCrop* crop, float u0, float v0, float u1,
                                 float v1, const VideoFoveation* foveation, float sharpen) {
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    if (u0 == 0 && v0 == 0 && u1 == 1 && v1 == 1) DiscardTarget();
    RawSrgbWrites raw(m_rawSrgbWrites);
    m_blitExt.Use();
    glUniform4f(m_blitExt.Uniform("uRect"), u0, v0, u1, v1);
    SetVideo(m_blitExt, crop, sharpen, false);
    SetFoveation(m_blitExt, foveation);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    glUniform1i(m_blitExt.Uniform("uTex"), 0);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void SceneRenderer::KeepVideo(GLuint texture, const VideoCrop* crop, int width, int height, const VideoFoveation* foveation,
                              float sharpen, bool fine) {
    if (width != m_keptWidth || height != m_keptHeight) {
        if (m_keptFbo) glDeleteFramebuffers(1, &m_keptFbo);
        if (m_keptTexture) glDeleteTextures(1, &m_keptTexture);
        glGenTextures(1, &m_keptTexture);
        glBindTexture(GL_TEXTURE_2D, m_keptTexture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &m_keptFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, m_keptFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_keptTexture, 0);
        m_keptWidth = width;
        m_keptHeight = height;
    }
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glBindVertexArray(EmptyVao());
    glBindFramebuffer(GL_FRAMEBUFFER, m_keptFbo);
    glViewport(0, 0, width, height);
    DiscardTarget();
    m_blitExtGamma.Use();
    glUniform4f(m_blitExtGamma.Uniform("uRect"), 0, 0, 1, 1);
    SetVideo(m_blitExtGamma, crop, sharpen, fine);
    SetFoveation(m_blitExtGamma, foveation);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    glUniform1i(m_blitExtGamma.Uniform("uTex"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void SceneRenderer::DrawKeptUpscaled(GLuint dstFbo, int dstW, int dstH) {
    glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
    glViewport(0, 0, dstW, dstH);
    DiscardTarget();
    RawSrgbWrites raw(m_rawSrgbWrites);
    m_enlarge.Use();
    glUniform4f(m_enlarge.Uniform("uRect"), 0, 0, 1, 1);
    glUniform4f(m_enlarge.Uniform("uViewport"), 1.f / m_keptWidth, 1.f / m_keptHeight, float(m_keptWidth), float(m_keptHeight));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_keptTexture);
    glUniform1i(m_enlarge.Uniform("uTex"), 0);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void SceneRenderer::DrawKept(GLuint dstFbo, int dstW, int dstH) {
    glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
    glViewport(0, 0, dstW, dstH);
    DiscardTarget();
    RawSrgbWrites raw(m_rawSrgbWrites);
    m_kept.Use();
    glUniform4f(m_kept.Uniform("uRect"), 0, 0, 1, 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_keptTexture);
    glUniform1i(m_kept.Uniform("uTex"), 0);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void SceneRenderer::DrawKeptMoved(GLuint dstFbo, int dstW, int dstH, float scaleX, float scaleY, float fieldU, float fieldV) {
    glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
    glViewport(0, 0, dstW, dstH);
    DiscardTarget();
    RawSrgbWrites raw(m_rawSrgbWrites);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    m_keptMoved.Use();
    glUniform4f(m_keptMoved.Uniform("uRect"), 0, 0, 1, 1);
    glUniform2f(m_keptMoved.Uniform("uScale"), scaleX, scaleY);
    glUniform2f(m_keptMoved.Uniform("uField"), fieldU, fieldV);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_keptTexture);
    glUniform1i(m_keptMoved.Uniform("uTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_motionTexture);
    glUniform1i(m_keptMoved.Uniform("uMotion"), 1);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glActiveTexture(GL_TEXTURE0);
}

void SceneRenderer::UploadMotion(const int8_t* grid, int width, int height) {
    if (width != m_motionWidth || height != m_motionHeight) {
        if (m_motionTexture) glDeleteTextures(1, &m_motionTexture);
        glGenTextures(1, &m_motionTexture);
        glBindTexture(GL_TEXTURE_2D, m_motionTexture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RG8_SNORM, width, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_motionWidth = width;
        m_motionHeight = height;
    }
    glBindTexture(GL_TEXTURE_2D, m_motionTexture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RG, GL_BYTE, grid);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// The same, faded: premultiplied canvas times `alpha` over cleared black, for a window that is
// a compositor layer while it fades in or out.
void SceneRenderer::Blit2DAlpha(GLuint texture, int width, int height, float alpha) {
    glViewport(0, 0, width, height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendColor(0, 0, 0, alpha);
    glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA);
    m_blit2D.Use();
    glUniform4f(m_blit2D.Uniform("uRect"), 0, 0, 1, 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform1i(m_blit2D.Uniform("uTex"), 0);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_BLEND);
}

void SceneRenderer::Blit2D(GLuint texture, int width, int height, float u0, float v0, float u1, float v1) {
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    m_blit2D.Use();
    glUniform4f(m_blit2D.Uniform("uRect"), u0, v0, u1, v1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform1i(m_blit2D.Uniform("uTex"), 0);
    glBindVertexArray(EmptyVao());
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

}  // namespace rv
