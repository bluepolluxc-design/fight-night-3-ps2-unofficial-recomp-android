#include <GLES3/gl3.h>
#include <jni.h>
#include <string>
#include "gamecheck.h"
#include "scene.h"
namespace
{
    GLuint g_program = 0, g_vao = 0;
    std::string g_error;
    GLuint compile(GLenum type, const char *source)
    {
        const GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &source, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[512] = {};
            glGetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
            g_error += log;
        }
        return s;
    }
}
extern "C" JNIEXPORT jstring JNICALL Java_com_eli_fnr3port_MainActivity_nativeStart(JNIEnv *env, jclass)
{
    g_error.clear();
    g_program = glCreateProgram();
    glAttachShader(g_program, compile(GL_VERTEX_SHADER, kVertex));
    glAttachShader(g_program, compile(GL_FRAGMENT_SHADER, kFragment));
    glLinkProgram(g_program);
    GLint ok = 0;
    glGetProgramiv(g_program, GL_LINK_STATUS, &ok);
    if (!ok && g_error.empty())
        g_error = "the drawing program did not link";
    glGenVertexArrays(1, &g_vao);
    return env->NewStringUTF(g_error.c_str());
}
extern "C" JNIEXPORT void JNICALL Java_com_eli_fnr3port_MainActivity_nativeDraw(JNIEnv *, jclass, jint w, jint h, jfloat t)
{
    glViewport(0, 0, w, h);
    glUseProgram(g_program);
    glUniform2f(glGetUniformLocation(g_program, "size"), static_cast<float>(w), static_cast<float>(h));
    glUniform1f(glGetUniformLocation(g_program, "time"), t);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}
extern "C" JNIEXPORT jstring JNICALL Java_com_eli_fnr3port_MainActivity_nativeInfo(JNIEnv *env, jclass)
{
    const char *renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    const char *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    std::string s = std::string("Graphics chip: ") + (renderer ? renderer : "?") + "\n" + (version ? version : "?") + "\nProcessor code: ";
#if defined(__aarch64__)
    s += "64-bit ARM";
#else
    s += "other";
#endif
    return env->NewStringUTF(s.c_str());
}

extern "C" JNIEXPORT jstring JNICALL Java_com_eli_fnr3port_MainActivity_nativeCheckGame(JNIEnv *env, jclass, jint fd)
{
    return env->NewStringUTF(gamecheck::check(fd).c_str());
}
extern "C" JNIEXPORT jstring JNICALL Java_com_eli_fnr3port_MainActivity_nativeStorageSpeed(JNIEnv *env, jclass, jint fd, jint seed)
{
    return env->NewStringUTF(gamecheck::speed(fd, static_cast<uint32_t>(seed)).c_str());
}

// The game's own program (6.5 MB) is the only file that is copied out of the disc.
extern "C" JNIEXPORT jstring JNICALL Java_com_eli_fnr3port_MainActivity_nativeUnpackProgram(JNIEnv *env, jclass, jint fd, jstring path)
{
    const char *name = env->GetStringUTFChars(path, nullptr);
    const std::string problem = gamecheck::unpack(fd, name);
    env->ReleaseStringUTFChars(path, name);
    return env->NewStringUTF(problem.c_str());
}
