// The app draws with OpenGL ES calls throughout, on either of two graphics APIs: OpenGL ES
// itself, or Vulkan, where gfx/vk/vkgl carries the same calls out. Every OpenGL ES function the
// app uses is listed here and called through the table below, which points at the OpenGL ES
// library or at vkgl (vkgl::Init switches it).
//
// A function that isn't listed would go straight to the OpenGL ES library, and on Vulkan there
// is no OpenGL ES context: add it here and in vkgl.cpp first. headset/tests/gfx-parity checks
// the sources for calls that aren't listed.
//
// Included by gl.h, after the OpenGL ES headers.
#pragma once

#define RC_GL_FUNCTIONS(X)     \
    X(ActiveTexture)           \
    X(BeginQuery)              \
    X(BindBuffer)              \
    X(BindFramebuffer)         \
    X(BindRenderbuffer)        \
    X(BindTexture)             \
    X(BindVertexArray)         \
    X(BlendColor)              \
    X(BlendFunc)               \
    X(BlitFramebuffer)         \
    X(BufferData)              \
    X(CheckFramebufferStatus)  \
    X(Clear)                   \
    X(ClearColor)              \
    X(ClearDepthf)             \
    X(DeleteBuffers)           \
    X(DeleteFramebuffers)      \
    X(DeleteProgram)           \
    X(DeleteRenderbuffers)     \
    X(DeleteTextures)          \
    X(DeleteVertexArrays)      \
    X(DepthFunc)               \
    X(DepthMask)               \
    X(Disable)                 \
    X(DrawArrays)              \
    X(DrawArraysInstanced)     \
    X(DrawElements)            \
    X(Enable)                  \
    X(EnableVertexAttribArray) \
    X(EndQuery)                \
    X(Flush)                   \
    X(FramebufferRenderbuffer) \
    X(FramebufferTexture2D)    \
    X(GenBuffers)              \
    X(GenFramebuffers)         \
    X(GenQueries)              \
    X(GenRenderbuffers)        \
    X(GenTextures)             \
    X(GenVertexArrays)         \
    X(GenerateMipmap)          \
    X(GetBooleanv)             \
    X(GetError)                \
    X(GetIntegerv)             \
    X(GetQueryObjectuiv)       \
    X(GetString)               \
    X(GetUniformLocation)      \
    X(InvalidateFramebuffer)   \
    X(IsEnabled)               \
    X(PixelStorei)             \
    X(RenderbufferStorage)     \
    X(Scissor)                 \
    X(TexParameterf)           \
    X(TexParameteri)           \
    X(TexStorage2D)            \
    X(TexSubImage2D)           \
    X(Uniform1f)               \
    X(Uniform1i)               \
    X(Uniform2f)               \
    X(Uniform3f)               \
    X(Uniform4f)               \
    X(Uniform4fv)              \
    X(UniformMatrix3fv)        \
    X(UniformMatrix4fv)        \
    X(UseProgram)              \
    X(VertexAttribIPointer)    \
    X(VertexAttribPointer)     \
    X(Viewport)

namespace rv {

struct GlApi {
#define RC_GL_MEMBER(name) decltype(&::gl##name) name;
    RC_GL_FUNCTIONS(RC_GL_MEMBER)
#undef RC_GL_MEMBER
};
extern GlApi gGl;

// Whether Vulkan draws (vkgl is in use) rather than OpenGL ES.
bool GraphicsIsVulkan();

}  // namespace rv

// gl_api.cpp and vkgl.cpp name the OpenGL ES library's own functions.
#ifndef RC_GL_DIRECT
#define glActiveTexture ::rv::gGl.ActiveTexture
#define glBeginQuery ::rv::gGl.BeginQuery
#define glBindBuffer ::rv::gGl.BindBuffer
#define glBindFramebuffer ::rv::gGl.BindFramebuffer
#define glBindRenderbuffer ::rv::gGl.BindRenderbuffer
#define glBindTexture ::rv::gGl.BindTexture
#define glBindVertexArray ::rv::gGl.BindVertexArray
#define glBlendColor ::rv::gGl.BlendColor
#define glBlendFunc ::rv::gGl.BlendFunc
#define glBlitFramebuffer ::rv::gGl.BlitFramebuffer
#define glBufferData ::rv::gGl.BufferData
#define glCheckFramebufferStatus ::rv::gGl.CheckFramebufferStatus
#define glClear ::rv::gGl.Clear
#define glClearColor ::rv::gGl.ClearColor
#define glClearDepthf ::rv::gGl.ClearDepthf
#define glDeleteBuffers ::rv::gGl.DeleteBuffers
#define glDeleteFramebuffers ::rv::gGl.DeleteFramebuffers
#define glDeleteProgram ::rv::gGl.DeleteProgram
#define glDeleteRenderbuffers ::rv::gGl.DeleteRenderbuffers
#define glDeleteTextures ::rv::gGl.DeleteTextures
#define glDeleteVertexArrays ::rv::gGl.DeleteVertexArrays
#define glDepthFunc ::rv::gGl.DepthFunc
#define glDepthMask ::rv::gGl.DepthMask
#define glDisable ::rv::gGl.Disable
#define glDrawArrays ::rv::gGl.DrawArrays
#define glDrawArraysInstanced ::rv::gGl.DrawArraysInstanced
#define glDrawElements ::rv::gGl.DrawElements
#define glEnable ::rv::gGl.Enable
#define glEnableVertexAttribArray ::rv::gGl.EnableVertexAttribArray
#define glEndQuery ::rv::gGl.EndQuery
#define glFlush ::rv::gGl.Flush
#define glFramebufferRenderbuffer ::rv::gGl.FramebufferRenderbuffer
#define glFramebufferTexture2D ::rv::gGl.FramebufferTexture2D
#define glGenBuffers ::rv::gGl.GenBuffers
#define glGenFramebuffers ::rv::gGl.GenFramebuffers
#define glGenQueries ::rv::gGl.GenQueries
#define glGenRenderbuffers ::rv::gGl.GenRenderbuffers
#define glGenTextures ::rv::gGl.GenTextures
#define glGenVertexArrays ::rv::gGl.GenVertexArrays
#define glGenerateMipmap ::rv::gGl.GenerateMipmap
#define glGetBooleanv ::rv::gGl.GetBooleanv
#define glGetError ::rv::gGl.GetError
#define glGetIntegerv ::rv::gGl.GetIntegerv
#define glGetQueryObjectuiv ::rv::gGl.GetQueryObjectuiv
#define glGetString ::rv::gGl.GetString
#define glGetUniformLocation ::rv::gGl.GetUniformLocation
#define glInvalidateFramebuffer ::rv::gGl.InvalidateFramebuffer
#define glIsEnabled ::rv::gGl.IsEnabled
#define glPixelStorei ::rv::gGl.PixelStorei
#define glRenderbufferStorage ::rv::gGl.RenderbufferStorage
#define glScissor ::rv::gGl.Scissor
#define glTexParameterf ::rv::gGl.TexParameterf
#define glTexParameteri ::rv::gGl.TexParameteri
#define glTexStorage2D ::rv::gGl.TexStorage2D
#define glTexSubImage2D ::rv::gGl.TexSubImage2D
#define glUniform1f ::rv::gGl.Uniform1f
#define glUniform1i ::rv::gGl.Uniform1i
#define glUniform2f ::rv::gGl.Uniform2f
#define glUniform3f ::rv::gGl.Uniform3f
#define glUniform4f ::rv::gGl.Uniform4f
#define glUniform4fv ::rv::gGl.Uniform4fv
#define glUniformMatrix3fv ::rv::gGl.UniformMatrix3fv
#define glUniformMatrix4fv ::rv::gGl.UniformMatrix4fv
#define glUseProgram ::rv::gGl.UseProgram
#define glVertexAttribIPointer ::rv::gGl.VertexAttribIPointer
#define glVertexAttribPointer ::rv::gGl.VertexAttribPointer
#define glViewport ::rv::gGl.Viewport
#endif
