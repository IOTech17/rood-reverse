/* OpenGL 3.3 core loader and helpers (pc_gl.h). */
#include "pc_gl.h"
#include "pc_platform.h"

#include <SDL3/SDL.h>

#define PC_GL_DEFINE(ret, name, args) PC_HOST ret(*gl_##name) args;
PC_GL_FUNCTIONS(PC_GL_DEFINE)
#undef PC_GL_DEFINE

int pc_gl_load(void)
{
    int ok = 1;
#define PC_GL_RESOLVE(ret, name, args)                                                \
    gl_##name = (ret(*) args)SDL_GL_GetProcAddress("gl" #name);                       \
    if (gl_##name == NULL) {                                                          \
        pc_log("gl: gl%s missing", #name);                                            \
        ok = 0;                                                                       \
    }
    PC_GL_FUNCTIONS(PC_GL_RESOLVE)
#undef PC_GL_RESOLVE
    return ok;
}

static GLuint compile(GLenum kind, const char* source)
{
    GLuint s = gl_CreateShader(kind);
    GLint ok = 0;
    gl_ShaderSource(s, 1, &source, NULL);
    gl_CompileShader(s);
    gl_GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        gl_GetShaderInfoLog(s, sizeof log, NULL, log);
        pc_log("gl: %s shader: %s", kind == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        gl_DeleteShader(s);
        return 0;
    }
    return s;
}

GLuint pc_gl_program(const char* vertex, const char* fragment, const char* const* attribs, int count)
{
    GLuint vs = compile(GL_VERTEX_SHADER, vertex), fs = compile(GL_FRAGMENT_SHADER, fragment);
    GLuint p;
    GLint ok = 0;
    int i;
    if (vs == 0 || fs == 0) {
        return 0;
    }
    p = gl_CreateProgram();
    gl_AttachShader(p, vs);
    gl_AttachShader(p, fs);
    for (i = 0; i < count; ++i) {
        gl_BindAttribLocation(p, (GLuint)i, attribs[i]);
    }
    gl_LinkProgram(p);
    gl_DeleteShader(vs);
    gl_DeleteShader(fs);
    gl_GetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        gl_GetProgramInfoLog(p, sizeof log, NULL, log);
        pc_log("gl: link: %s", log);
        return 0;
    }
    return p;
}
