/* OpenGL presentation (--gl): the game picture into the window's 4:3
 * area with the same sharp-bilinear scaling as the SDL path (window.c):
 * a whole-factor nearest-neighbour enlargement into a target, then a
 * smooth step to the window size. Also the editor's textures and the
 * --window-shot read-back. */
#include "pc_present_gl.h"
#include "pc_gl.h"
#include "pc_hud.h"
#include "pc_platform.h"

#include <stdlib.h>
#include <string.h>

#define MAX_UPSCALED 4096

static PC_HOST GLuint program, vao, gameTexs[2], upTex, upFbo, gameFbo;
#define gameTex gameTexs[which]
#define gameW gameWs[which]
#define gameH gameHs[which]
static PC_HOST int which, gameWs[2], gameHs[2], upW, upH;
static PC_HOST GLint uSource, uToTarget;

static const char* const vertexSrc =
    "#version 330 core\n"
    "out vec2 uv;\n"
    "uniform int toTarget;\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
    /* Texture row 0 is the picture's top; the window's row 0 is its bottom,
     * a target's row 0 keeps the picture's top (as an upload). */
    "    uv = vec2(p.x, toTarget != 0 ? p.y : 1.0 - p.y);\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char* const fragmentSrc =
    "#version 330 core\n"
    "in vec2 uv;\n"
    "uniform sampler2D source;\n"
    "out vec4 colour;\n"
    "void main() { colour = vec4(texture(source, uv).rgb, 1.0); }\n";

int pc_present_gl_init(void)
{
    if (!pc_gl_load()) {
        return 0;
    }
    program = pc_gl_program(vertexSrc, fragmentSrc, NULL, 0);
    if (program == 0) {
        return 0;
    }
    uSource = gl_GetUniformLocation(program, "source");
    uToTarget = gl_GetUniformLocation(program, "toTarget");
    gl_GenVertexArrays(1, &vao);
    for (which = 1; which >= 0; --which) {
        gl_GenTextures(1, &gameTex);
        gl_BindTexture(GL_TEXTURE_2D, gameTex);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    which = 0;
    pc_log("gl: %s, %s", (const char*)gl_GetString(GL_RENDERER), (const char*)gl_GetString(GL_VERSION));
    return 1;
}

void pc_present_gl_which(int w) { which = w; }

void pc_present_gl_upload(const uint8_t* rgb, int w, int h)
{
    gl_BindTexture(GL_TEXTURE_2D, gameTex);
    gl_PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (w != gameW || h != gameH) {
        gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, rgb);
        gameW = w;
        gameH = h;
    } else {
        gl_TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    }
}

void pc_present_gl_from_fbo(unsigned fbo, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (gameFbo == 0) {
        gl_GenFramebuffers(1, &gameFbo);
    }
    gl_BindTexture(GL_TEXTURE_2D, gameTex);
    if (w != gameW || h != gameH) {
        gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gameW = w;
        gameH = h;
    }
    gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, gameFbo);
    gl_FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gameTex, 0);
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)fbo);
    gl_BlitFramebuffer(x, y, x + w, y + h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    /* The target's alpha is the PS1 mask bit: opaque for the editor's image. */
    gl_BindFramebuffer(GL_FRAMEBUFFER, gameFbo);
    gl_Viewport(0, 0, w, h);
    gl_Disable(GL_SCISSOR_TEST);
    gl_ColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    gl_ClearColor(0, 0, 0, 1);
    gl_Clear(GL_COLOR_BUFFER_BIT);
    gl_ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
}

uintptr_t pc_present_gl_game_texture(void) { return gameTex; }

static void blit(GLuint tex, GLint filter, int x, int y, int w, int h, int toTarget)
{
    gl_Viewport(x, y, w, h);
    gl_UseProgram(program);
    gl_ActiveTexture(GL_TEXTURE0);
    gl_BindTexture(GL_TEXTURE_2D, tex);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter == GL_LINEAR_MIPMAP_LINEAR ? GL_LINEAR : filter);
    gl_Uniform1i(uSource, 0);
    gl_Uniform1i(uToTarget, toTarget);
    gl_BindVertexArray(vao);
    gl_DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void pc_present_gl_clear(int winW, int winH)
{
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl_Viewport(0, 0, winW, winH);
    gl_Disable(GL_SCISSOR_TEST);
    gl_Disable(GL_BLEND);
    gl_ClearColor(0, 0, 0, 1);
    gl_Clear(GL_COLOR_BUFFER_BIT);
}

void pc_present_gl_draw(int winW, int winH)
{
    int outW = winW, outH = winH, x, y, k, kx, ky, shapeW, shapeH;
    if (gameW <= 0 || gameH <= 0 || winW <= 0 || winH <= 0) {
        return;
    }
    pc_picture_shape(&shapeW, &shapeH);
    if (outW * shapeH > outH * shapeW) {
        outW = outH * shapeW / shapeH; /* pillarboxed */
    } else {
        outH = outW * shapeH / shapeW; /* letterboxed */
    }
    x = (winW - outW) / 2;
    y = (winH - outH) / 2;
    kx = (outW + gameW - 1) / gameW;
    ky = (outH + gameH - 1) / gameH;
    k = kx > ky ? kx : ky;
    while (k > 1 && gameW * k > MAX_UPSCALED) {
        --k;
    }
    gl_Disable(GL_BLEND);
    gl_Disable(GL_SCISSOR_TEST);
    if (gameW > outW || gameH > outH) {
        /* A picture larger than its area (a --scale above the window's
         * size): averaged down through its mipmaps, which anti-aliases it. */
        gl_BindTexture(GL_TEXTURE_2D, gameTex);
        gl_GenerateMipmap(GL_TEXTURE_2D);
        blit(gameTex, GL_LINEAR_MIPMAP_LINEAR, x, y, outW, outH, 0);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); /* the editor: level 0 only */
        return;
    }
    if (k <= 1) {
        blit(gameTex, GL_LINEAR, x, y, outW, outH, 0);
        return;
    }
    if (upW != gameW * k || upH != gameH * k) {
        if (upTex == 0) {
            gl_GenTextures(1, &upTex);
            gl_GenFramebuffers(1, &upFbo);
        }
        upW = gameW * k;
        upH = gameH * k;
        gl_BindTexture(GL_TEXTURE_2D, upTex);
        gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, upW, upH, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl_BindFramebuffer(GL_FRAMEBUFFER, upFbo);
        gl_FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, upTex, 0);
    }
    /* Pass 1: whole-factor nearest-neighbour, into the target (drawn with
     * the picture's top at the target's row 0, as an upload). */
    gl_BindFramebuffer(GL_FRAMEBUFFER, upFbo);
    blit(gameTex, GL_NEAREST, 0, 0, upW, upH, 1);
    /* Pass 2: the small remaining step, smoothed, into the 4:3 area. */
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
    blit(upTex, GL_LINEAR, x, y, outW, outH, 0);
}

uintptr_t pc_present_gl_texture_rgba(uintptr_t tex, int w, int h, const void* rgba, int* allocated)
{
    GLuint t = (GLuint)tex;
    if (t == 0) {
        gl_GenTextures(1, &t);
        gl_BindTexture(GL_TEXTURE_2D, t);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        *allocated = 0;
    }
    gl_BindTexture(GL_TEXTURE_2D, t);
    gl_PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (*allocated != w * 65536 + h) {
        gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, rgba);
        *allocated = w * 65536 + h;
    } else {
        gl_TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, rgba);
    }
    return t;
}

int pc_present_gl_read(int winW, int winH, uint8_t* rgb)
{
    int y;
    uint8_t* row = malloc((size_t)winW * 3);
    if (row == NULL) {
        return 0;
    }
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl_PixelStorei(GL_PACK_ALIGNMENT, 1);
    gl_ReadPixels(0, 0, winW, winH, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    for (y = 0; y < winH / 2; ++y) { /* GL rows start at the bottom */
        uint8_t* a = rgb + (size_t)y * winW * 3;
        uint8_t* b = rgb + (size_t)(winH - 1 - y) * winW * 3;
        memcpy(row, a, (size_t)winW * 3);
        memcpy(a, b, (size_t)winW * 3);
        memcpy(b, row, (size_t)winW * 3);
    }
    free(row);
    return 1;
}

int pc_present_gl_read_fbo(unsigned fbo, int x, int y, int w, int h, uint8_t* rgb)
{
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)fbo);
    gl_PixelStorei(GL_PACK_ALIGNMENT, 1);
    gl_ReadPixels(x, y, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb); /* the target's rows are the VRAM's */
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    return gl_GetError() == GL_NO_ERROR;
}
