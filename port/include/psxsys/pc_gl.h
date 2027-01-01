/* OpenGL 3.3 core entry points (port/src/gl.c), resolved at run time
 * through SDL_GL_GetProcAddress: each is a function pointer gl_<Name>.
 * The list pattern comes from rood-boi (pc/src/gl_api.h). */
#pragma once

#include <GL/glcorearb.h>

#define PC_GL_FUNCTIONS(X)                                                                         \
    X(void, Viewport, (GLint, GLint, GLsizei, GLsizei))                                            \
    X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                      \
    X(void, Clear, (GLbitfield))                                                                   \
    X(void, Enable, (GLenum))                                                                      \
    X(void, Disable, (GLenum))                                                                     \
    X(void, Scissor, (GLint, GLint, GLsizei, GLsizei))                                             \
    X(void, BlendFunc, (GLenum, GLenum))                                                           \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                                   \
    X(void, BlendEquation, (GLenum))                                                               \
    X(void, BlendEquationSeparate, (GLenum, GLenum))                                               \
    X(void, BlendColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                      \
    X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                               \
    X(void, GenTextures, (GLsizei, GLuint*))                                                       \
    X(void, DeleteTextures, (GLsizei, const GLuint*))                                              \
    X(void, BindTexture, (GLenum, GLuint))                                                         \
    X(void, ActiveTexture, (GLenum))                                                               \
    X(void, TexParameteri, (GLenum, GLenum, GLint))                                                \
    X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*)) \
    X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(void, PixelStorei, (GLenum, GLint))                                                          \
    X(void, GenerateMipmap, (GLenum))                                                              \
    X(void, GetFloatv, (GLenum, GLfloat*))                                                         \
    X(void, TexParameterf, (GLenum, GLenum, GLfloat))                                              \
    X(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*))                   \
    X(GLuint, CreateShader, (GLenum))                                                              \
    X(void, DeleteShader, (GLuint))                                                                \
    X(void, ShaderSource, (GLuint, GLsizei, const GLchar* const*, const GLint*))                   \
    X(void, CompileShader, (GLuint))                                                               \
    X(void, GetShaderiv, (GLuint, GLenum, GLint*))                                                 \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*))                                \
    X(GLuint, CreateProgram, (void))                                                               \
    X(void, AttachShader, (GLuint, GLuint))                                                        \
    X(void, BindAttribLocation, (GLuint, GLuint, const GLchar*))                                   \
    X(void, LinkProgram, (GLuint))                                                                 \
    X(void, GetProgramiv, (GLuint, GLenum, GLint*))                                                \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*))                               \
    X(void, UseProgram, (GLuint))                                                                  \
    X(GLint, GetUniformLocation, (GLuint, const GLchar*))                                          \
    X(void, Uniform1i, (GLint, GLint))                                                             \
    X(void, Uniform1f, (GLint, GLfloat))                                                           \
    X(void, Uniform2f, (GLint, GLfloat, GLfloat))                                                  \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                                \
    X(void, Uniform4i, (GLint, GLint, GLint, GLint, GLint))                                        \
    X(void, GenVertexArrays, (GLsizei, GLuint*))                                                   \
    X(void, BindVertexArray, (GLuint))                                                             \
    X(void, GenBuffers, (GLsizei, GLuint*))                                                        \
    X(void, BindBuffer, (GLenum, GLuint))                                                          \
    X(void, BufferData, (GLenum, GLsizeiptr, const void*, GLenum))                                 \
    X(void, BufferSubData, (GLenum, GLintptr, GLsizeiptr, const void*))                            \
    X(void, EnableVertexAttribArray, (GLuint))                                                     \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void*))         \
    X(void, VertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void*))                   \
    X(void, DrawArrays, (GLenum, GLint, GLsizei))                                                  \
    X(void, GenFramebuffers, (GLsizei, GLuint*))                                                   \
    X(void, DeleteFramebuffers, (GLsizei, const GLuint*))                                          \
    X(void, BindFramebuffer, (GLenum, GLuint))                                                     \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                         \
    X(GLenum, CheckFramebufferStatus, (GLenum))                                                    \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, DrawBuffers, (GLsizei, const GLenum*))                                                 \
    X(void, GenRenderbuffers, (GLsizei, GLuint*))                                                  \
    X(void, BindRenderbuffer, (GLenum, GLuint))                                                    \
    X(void, RenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                               \
    X(void, RenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))           \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                             \
    X(void, StencilFunc, (GLenum, GLint, GLuint))                                                  \
    X(void, StencilOp, (GLenum, GLenum, GLenum))                                                   \
    X(void, DepthFunc, (GLenum))                                                                   \
    X(void, DepthMask, (GLboolean))                                                                \
    X(void, StencilMask, (GLuint))                                                                 \
    X(void, ClearStencil, (GLint))                                                                 \
    X(void, GenQueries, (GLsizei, GLuint*))                                                        \
    X(void, QueryCounter, (GLuint, GLenum))                                                        \
    X(void, GetQueryObjectui64v, (GLuint, GLenum, GLuint64*))                                      \
    X(GLenum, GetError, (void))                                                                    \
    X(void, GetIntegerv, (GLenum, GLint*))                                                         \
    X(const GLubyte*, GetString, (GLenum))

#define PC_GL_DECLARE(ret, name, args) extern ret(*gl_##name) args;
PC_GL_FUNCTIONS(PC_GL_DECLARE)
#undef PC_GL_DECLARE

/* Resolves the entry points for the current context; 0 if one is missing. */
int pc_gl_load(void);

/* A linked program from vertex and fragment sources (GLSL 330 core);
 * 0 on error (logged). Attribute i is bound to the name attribs[i]. */
GLuint pc_gl_program(const char* vertex, const char* fragment, const char* const* attribs, int count);
