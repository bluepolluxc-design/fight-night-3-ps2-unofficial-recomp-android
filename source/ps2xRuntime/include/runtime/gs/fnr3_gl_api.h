#pragma once
// FNR3-GL: the few OpenGL functions the GPU backend uses, loaded at run time (OpenGL 3.3 core on a PC,
// OpenGL ES 3.0 on a phone). Own declarations, so no GL header or loader library is needed.
#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#define FNR3_GLAPI __stdcall
#else
#define FNR3_GLAPI
#endif

namespace fnr3gl
{
    using GLenum = unsigned int;
    using GLuint = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLbitfield = unsigned int;
    using GLboolean = unsigned char;
    using GLfloat = float;
    using GLchar = char;
    using GLsizeiptr = std::ptrdiff_t;
    using GLintptr = std::ptrdiff_t;
    using GLsync = void *;
    using GLuint64 = uint64_t;

    enum : GLenum
    {
        GL_ZERO = 0,
        GL_ONE = 1,
        GL_LINES = 1,
        GL_TRIANGLES = 4,
        GL_NEVER = 0x0200,
        GL_GREATER = 0x0204,
        GL_GEQUAL = 0x0206,
        GL_ALWAYS = 0x0207,
        GL_SRC_ALPHA = 0x0302,
        GL_ONE_MINUS_SRC_ALPHA = 0x0303,
        GL_DST_ALPHA = 0x0304,
        GL_ONE_MINUS_DST_ALPHA = 0x0305,
        GL_DITHER = 0x0BD0,
        GL_BLEND = 0x0BE2,
        GL_DEPTH_TEST = 0x0B71,
        GL_CULL_FACE = 0x0B44,
        GL_SCISSOR_TEST = 0x0C11,
        GL_UNPACK_ALIGNMENT = 0x0CF5,
        GL_PACK_ALIGNMENT = 0x0D05,
        GL_TEXTURE_2D = 0x0DE1,
        GL_UNSIGNED_BYTE = 0x1401,
        GL_UNSIGNED_SHORT = 0x1403,
        GL_UNSIGNED_INT = 0x1405,
        GL_FLOAT = 0x1406,
        GL_RGBA = 0x1908,
        GL_DEPTH_COMPONENT = 0x1902,
        GL_VENDOR = 0x1F00,
        GL_RENDERER = 0x1F01,
        GL_VERSION = 0x1F02,
        GL_NEAREST = 0x2600,
        GL_LINEAR = 0x2601,
        GL_TEXTURE_MAG_FILTER = 0x2800,
        GL_TEXTURE_MIN_FILTER = 0x2801,
        GL_TEXTURE_WRAP_S = 0x2802,
        GL_TEXTURE_WRAP_T = 0x2803,
        GL_REPEAT = 0x2901,
        GL_CONSTANT_ALPHA = 0x8003,
        GL_ONE_MINUS_CONSTANT_ALPHA = 0x8004,
        GL_FUNC_ADD = 0x8006,
        GL_FUNC_SUBTRACT = 0x800A,
        GL_FUNC_REVERSE_SUBTRACT = 0x800B,
        GL_RGBA8 = 0x8058,
        GL_CLAMP_TO_EDGE = 0x812F,
        GL_DEPTH_COMPONENT16 = 0x81A5,
        GL_DEPTH_COMPONENT24 = 0x81A6,
        GL_TEXTURE0 = 0x84C0,
        GL_ARRAY_BUFFER = 0x8892,
        GL_STREAM_DRAW = 0x88E0,
        GL_FRAGMENT_SHADER = 0x8B30,
        GL_VERTEX_SHADER = 0x8B31,
        GL_COMPILE_STATUS = 0x8B81,
        GL_LINK_STATUS = 0x8B82,
        GL_READ_FRAMEBUFFER = 0x8CA8,
        GL_DRAW_FRAMEBUFFER = 0x8CA9,
        GL_FRAMEBUFFER_COMPLETE = 0x8CD5,
        GL_COLOR_ATTACHMENT0 = 0x8CE0,
        GL_DEPTH_ATTACHMENT = 0x8D00,
        GL_FRAMEBUFFER = 0x8D40,
        GL_COLOR_BUFFER_BIT = 0x4000,
        GL_DEPTH_BUFFER_BIT = 0x0100,
        GL_PIXEL_PACK_BUFFER = 0x88EB,
        GL_STREAM_READ = 0x88E1,
        GL_MAP_READ_BIT = 0x0001,
        GL_MAP_WRITE_BIT = 0x0002,
        GL_MAP_INVALIDATE_RANGE_BIT = 0x0004,
        GL_MAP_INVALIDATE_BUFFER_BIT = 0x0008,
        GL_MAP_UNSYNCHRONIZED_BIT = 0x0020,
        GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117,
        GL_ALREADY_SIGNALED = 0x911A,
        GL_CONDITION_SATISFIED = 0x911C,
    };

#define FNR3_GL_FUNCTIONS(X)                                                                                              \
    X(const unsigned char *, GetString, (GLenum name))                                                                    \
    X(GLenum, GetError, ())                                                                                               \
    X(void, Enable, (GLenum cap))                                                                                         \
    X(void, Disable, (GLenum cap))                                                                                        \
    X(void, Viewport, (GLint x, GLint y, GLsizei w, GLsizei h))                                                           \
    X(void, Scissor, (GLint x, GLint y, GLsizei w, GLsizei h))                                                            \
    X(void, ClearColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a))                                                     \
    X(void, Clear, (GLbitfield mask))                                                                                     \
    X(void, ColorMask, (GLboolean r, GLboolean g, GLboolean b, GLboolean a))                                              \
    X(void, DepthMask, (GLboolean flag))                                                                                  \
    X(void, DepthFunc, (GLenum func))                                                                                     \
    X(void, BlendFuncSeparate, (GLenum srcRgb, GLenum dstRgb, GLenum srcA, GLenum dstA))                                  \
    X(void, BlendEquationSeparate, (GLenum rgb, GLenum a))                                                                \
    X(void, BlendColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a))                                                     \
    X(void, PixelStorei, (GLenum name, GLint value))                                                                      \
    X(void, GenTextures, (GLsizei n, GLuint *ids))                                                                        \
    X(void, DeleteTextures, (GLsizei n, const GLuint *ids))                                                               \
    X(void, BindTexture, (GLenum target, GLuint id))                                                                      \
    X(void, ActiveTexture, (GLenum unit))                                                                                 \
    X(void, TexImage2D, (GLenum t, GLint l, GLint inf, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void *p)) \
    X(void, TexSubImage2D, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *p)) \
    X(void, TexParameteri, (GLenum target, GLenum name, GLint value))                                                     \
    X(void, ReadPixels, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, void *p))                            \
    X(void, GenFramebuffers, (GLsizei n, GLuint *ids))                                                                    \
    X(void, DeleteFramebuffers, (GLsizei n, const GLuint *ids))                                                           \
    X(void, BindFramebuffer, (GLenum target, GLuint id))                                                                  \
    X(void, FramebufferTexture2D, (GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level))                 \
    X(GLenum, CheckFramebufferStatus, (GLenum target))                                                                    \
    X(void, BlitFramebuffer, (GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)) \
    X(void, GenBuffers, (GLsizei n, GLuint *ids))                                                                         \
    X(void, BindBuffer, (GLenum target, GLuint id))                                                                       \
    X(void, BufferData, (GLenum target, GLsizeiptr size, const void *data, GLenum usage))                                 \
    X(void, BufferSubData, (GLenum target, GLintptr offset, GLsizeiptr size, const void *data))                           \
    X(void *, MapBufferRange, (GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access))                      \
    X(GLboolean, UnmapBuffer, (GLenum target))                                                                            \
    X(void, GenVertexArrays, (GLsizei n, GLuint *ids))                                                                    \
    X(void, BindVertexArray, (GLuint id))                                                                                 \
    X(void, EnableVertexAttribArray, (GLuint index))                                                                      \
    X(void, VertexAttribPointer, (GLuint index, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *p))  \
    X(void, DrawArrays, (GLenum mode, GLint first, GLsizei count))                                                        \
    X(GLuint, CreateShader, (GLenum type))                                                                                \
    X(void, ShaderSource, (GLuint id, GLsizei n, const GLchar *const *src, const GLint *len))                             \
    X(void, CompileShader, (GLuint id))                                                                                   \
    X(void, GetShaderiv, (GLuint id, GLenum name, GLint *out))                                                            \
    X(void, GetShaderInfoLog, (GLuint id, GLsizei max, GLsizei *len, GLchar *log))                                        \
    X(void, DeleteShader, (GLuint id))                                                                                    \
    X(GLuint, CreateProgram, ())                                                                                          \
    X(void, AttachShader, (GLuint program, GLuint shader))                                                                \
    X(void, LinkProgram, (GLuint id))                                                                                     \
    X(void, GetProgramiv, (GLuint id, GLenum name, GLint *out))                                                           \
    X(void, GetProgramInfoLog, (GLuint id, GLsizei max, GLsizei *len, GLchar *log))                                       \
    X(void, UseProgram, (GLuint id))                                                                                      \
    X(GLint, GetUniformLocation, (GLuint id, const GLchar *name))                                                         \
    X(void, Uniform1i, (GLint loc, GLint v))                                                                              \
    X(void, Uniform1f, (GLint loc, GLfloat v))                                                                            \
    X(void, Uniform2f, (GLint loc, GLfloat a, GLfloat b))                                                                 \
    X(void, Uniform4f, (GLint loc, GLfloat a, GLfloat b, GLfloat c, GLfloat d))                                           \
    X(void, Uniform4i, (GLint loc, GLint a, GLint b, GLint c, GLint d))                                                   \
    X(GLsync, FenceSync, (GLenum condition, GLbitfield flags))                                                            \
    X(GLenum, ClientWaitSync, (GLsync sync, GLbitfield flags, uint64_t timeout))                                          \
    X(void, DeleteSync, (GLsync sync))                                                                                    \
    X(void, Finish, ())                                                                                                   \
    X(void, Flush, ())

    struct Api
    {
#define X(ret, name, args) ret(FNR3_GLAPI *name) args = nullptr;
        FNR3_GL_FUNCTIONS(X)
#undef X
        using GetProc = void *(*)(const char *name);
        // Returns the name of a function that is missing, or null when all are there.
        const char *load(GetProc getProc)
        {
#define X(ret, name, args)                                                           \
    name = reinterpret_cast<ret(FNR3_GLAPI *) args>(getProc("gl" #name));            \
    if (!name)                                                                       \
        return "gl" #name;
            FNR3_GL_FUNCTIONS(X)
#undef X
            return nullptr;
        }
    };
}
