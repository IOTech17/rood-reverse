/* PsyQ libgpu on top of the software GPU (gpu.c).
 *
 * Most functions build or submit GPU command packets exactly like the PS1
 * library, so the packets the game writes into RAM are interpreted by the
 * same code path whether they come from DrawOTag, DrawPrim or PutDrawEnv.
 * Drawing is synchronous on PC: DrawSync always reports "idle", and the
 * DrawSync callback is delivered at the next timing poll.
 */
#include "pc_gpu.h"
#include "pc_platform.h"
#include "pc_timing.h"
#include "psx_types.h"
#include <libgte.h> /* libgpu.h uses its vector types */
#include <libgpu.h>

#include <string.h>

static void (*drawSyncCallback)(void);
static int drawSyncPending;

/* 24-bit link field of a packet header, as the PS1 stores pointers. */
#define LINK(p) ((u_long)(p) & 0xFFFFFF)
#define TERMINATOR 0xFFFFFF

/* E2 texture window from a RECT in pixels (power-of-two width/height that the
 * texture coordinates wrap within; 0 = no window). The hardware wants the
 * bits to replace as a mask and the window position, in 8-pixel units. */
static u_long texwin_cmd(const RECT* tw)
{
    u_long maskX, maskY;
    if (tw == NULL || (tw->w == 0 && tw->h == 0)) {
        return 0xE2000000;
    }
    maskX = tw->w ? (u_long)(((-tw->w) & 0xFF) >> 3) : 0;
    maskY = tw->h ? (u_long)(((-tw->h) & 0xFF) >> 3) : 0;
    return 0xE2000000 | maskX | (maskY << 5) | ((u_long)((tw->x >> 3) & 0x1F) << 10)
         | ((u_long)((tw->y >> 3) & 0x1F) << 15);
}

/* ---- Environment ------------------------------------------------------- */

DRAWENV* SetDefDrawEnv(DRAWENV* env, int x, int y, int w, int h)
{
    if (env == NULL) {
        return NULL;
    }
    memset(env, 0, sizeof *env);
    env->clip.x = (short)x;
    env->clip.y = (short)y;
    env->clip.w = (short)w;
    env->clip.h = (short)h;
    env->ofs[0] = (short)x;
    env->ofs[1] = (short)y;
    env->tpage = 10; /* PsyQ default: 15-bit page at (640, 0) */
    env->dtd = 1;
    env->dfe = 0;
    return env;
}

DISPENV* SetDefDispEnv(DISPENV* env, int x, int y, int w, int h)
{
    if (env == NULL) {
        return NULL;
    }
    memset(env, 0, sizeof *env);
    env->disp.x = (short)x;
    env->disp.y = (short)y;
    env->disp.w = (short)w;
    env->disp.h = (short)h;
    return env;
}

/* Applies a drawing environment with the E1-E6 commands, then clears the
 * drawing area if requested (isbg). */
DRAWENV* PutDrawEnv(DRAWENV* env)
{
    u_long cmd[6];
    int x0, y0, x1, y1;
    if (env == NULL) {
        return NULL;
    }
    x0 = env->clip.x;
    y0 = env->clip.y;
    x1 = env->clip.x + env->clip.w - 1;
    y1 = env->clip.y + env->clip.h - 1;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    cmd[0] = 0xE1000000 | (env->tpage & 0x1FF) | ((env->dtd & 1) << 9) | ((env->dfe & 1) << 10);
    cmd[1] = texwin_cmd(&env->tw);
    cmd[2] = 0xE3000000 | (x0 & 0x3FF) | ((y0 & 0x1FF) << 10);
    cmd[3] = 0xE4000000 | (x1 & 0x3FF) | ((y1 & 0x1FF) << 10);
    cmd[4] = 0xE5000000 | (env->ofs[0] & 0x7FF) | ((env->ofs[1] & 0x7FF) << 11);
    cmd[5] = 0xE6000000;
    pc_gpu_exec((const uint32_t*)cmd, 6);
    if (env->isbg) {
        pc_gpu_fill(env->clip.x, env->clip.y, env->clip.w, env->clip.h,
            env->r0 | (env->g0 << 8) | ((u_long)env->b0 << 16));
    }
    return env;
}

PC_NO_CANARY DISPENV* PutDispEnv(DISPENV* env)
{
    if (env == NULL) {
        return NULL;
    }
    /* Masked to VRAM like the hardware's display-area registers, so the
     * snapshot never indexes outside pc_vram. */
    pc_display.x = env->disp.x & (PC_VRAM_W - 1);
    pc_display.y = env->disp.y & (PC_VRAM_H - 1);
    pc_display.w = env->disp.w > 0 ? env->disp.w : 320;
    /* screen.h is the number of lines actually shown (e.g. 224 of 240). */
    pc_display.h = env->screen.h > 0 ? env->screen.h : env->disp.h;
    if (pc_display.h <= 0) {
        pc_display.h = 240;
    }
    /* An area taller than 256 is shown interlaced, two lines of VRAM for each
     * of the screen's (the title: 224 -> 448), as libgpu does. */
    if (env->disp.h > 256 && pc_display.h <= 256) {
        pc_display.h *= 2;
    }
    pc_display.rgb24 = env->isrgb24 != 0;
    pc_timing_flip();
    return env;
}

void SetDispMask(int mask) { pc_display.enabled = mask != 0; }

int ResetGraph(int mode)
{
    if (mode == 0) {
        pc_gpu_reset();
    }
    return 0;
}

int SetGraphDebug(int level)
{
    (void)level;
    return 0;
}

long SetVideoMode(long mode)
{
    (void)mode; /* NTSC only: the port emulates a 59.94 Hz display */
    return 0;
}

/* ---- Ordering tables and primitives ----------------------------------- */

u_long* ClearOTag(u_long* ot, int n)
{
    int i;
    if (ot == NULL || n <= 0) {
        return ot;
    }
    for (i = 0; i < n - 1; ++i) {
        ot[i] = LINK(&ot[i + 1]);
    }
    ot[n - 1] = TERMINATOR;
    return ot;
}

/* Reverse table: entry i links to i - 1; drawing starts at the last entry. */
u_long* ClearOTagR(u_long* ot, int n)
{
    int i;
    if (ot == NULL || n <= 0) {
        return ot;
    }
    for (i = n - 1; i > 0; --i) {
        ot[i] = LINK(&ot[i - 1]);
    }
    ot[0] = TERMINATOR;
    return ot;
}

void AddPrim(void* ot, void* p)
{
    u_long* o = ot;
    u_long* tag = p;
    *tag = (*tag & 0xFF000000) | (*o & 0xFFFFFF);
    *o = (*o & 0xFF000000) | LINK(p);
}

/* Inserts the already-linked chain p0 ... p1 at `ot`. */
void AddPrims(void* ot, void* p0, void* p1)
{
    u_long* o = ot;
    u_long* tail = p1;
    *tail = (*tail & 0xFF000000) | (*o & 0xFFFFFF);
    *o = (*o & 0xFF000000) | LINK(p0);
}

void DrawOTag(u_long* p)
{
    if (p != NULL) {
        pc_gpu_draw_list((const uint32_t*)p);
        drawSyncPending = 1;
    }
}

/* Draws one packet without following its link. */
void DrawPrim(void* p)
{
    const u_long* tag = p;
    if (p != NULL) {
        pc_gpu_exec((const uint32_t*)(tag + 1), (int)(*tag >> 24));
        drawSyncPending = 1;
    }
}

int DrawSync(int mode)
{
    (void)mode;
    return 0; /* drawing is synchronous: nothing left in the queue */
}

u_long DrawSyncCallback(void (*func)(void))
{
    void (*old)(void) = drawSyncCallback;
    drawSyncCallback = func;
    return (u_long)old;
}

void pc_gpu_poll_callbacks(void)
{
    if (drawSyncPending) {
        void (*cb)(void) = drawSyncCallback;
        drawSyncPending = 0;
        if (cb != NULL) {
            cb();
        }
    }
}

u_short GetTPage(int tp, int abr, int x, int y)
{
    return (u_short)(((tp & 3) << 7) | ((abr & 3) << 5) | ((y & 0x100) >> 4) | ((x & 0x3FF) >> 6)
                     | ((y & 0x200) << 2));
}

u_short GetClut(int x, int y) { return (u_short)((y << 6) | ((x >> 4) & 0x3F)); }

/* Packet header helpers: length in words (top byte of the tag) and the GPU
 * command code (top byte of the first command word). */
static void set_len_code(void* p, int len, int code)
{
    u_long* w = p;
    w[0] = (w[0] & 0x00FFFFFF) | ((u_long)len << 24);
    ((u_char*)p)[7] = (u_char)code;
}

void SetPolyF4(POLY_F4* p) { set_len_code(p, 5, 0x28); }
void SetPolyFT4(POLY_FT4* p) { set_len_code(p, 9, 0x2C); }
void SetPolyG4(POLY_G4* p) { set_len_code(p, 8, 0x38); }
void SetLineF2(LINE_F2* p) { set_len_code(p, 3, 0x40); }
void SetSprt(SPRT* p) { set_len_code(p, 4, 0x64); }
void SetTile(TILE* p) { set_len_code(p, 3, 0x60); }

void SetSemiTrans(void* p, int abe)
{
    u_char* code = (u_char*)p + 7;
    *code = abe ? (u_char)(*code | 2) : (u_char)(*code & ~2);
}

static u_long tpage_cmd(int dfe, int dtd, int tpage)
{
    return 0xE1000000 | (tpage & 0x9FF) | ((dtd ? 1 : 0) << 9) | ((dfe ? 1 : 0) << 10);
}

void SetDrawTPage(DR_TPAGE* p, int dfe, int dtd, int tpage)
{
    u_long* w = (u_long*)p;
    w[0] = (w[0] & 0x00FFFFFF) | (1ul << 24);
    w[1] = tpage_cmd(dfe, dtd, tpage);
}

void SetDrawMode(DR_MODE* p, int dfe, int dtd, int tpage, RECT* tw)
{
    u_long* w = (u_long*)p;
    w[0] = (w[0] & 0x00FFFFFF) | (2ul << 24);
    w[1] = tpage_cmd(dfe, dtd, tpage);
    w[2] = texwin_cmd(tw);
}

void SetDrawArea(DR_AREA* p, RECT* r)
{
    u_long* w = (u_long*)p;
    int x1, y1;
    if (r == NULL) {
        return;
    }
    x1 = r->x + r->w - 1;
    y1 = r->y + r->h - 1;
    w[0] = (w[0] & 0x00FFFFFF) | (2ul << 24);
    w[1] = 0xE3000000 | (r->x & 0x3FF) | ((r->y & 0x1FF) << 10);
    w[2] = 0xE4000000 | (x1 & 0x3FF) | ((y1 & 0x1FF) << 10);
}

void SetDrawMove(DR_MOVE* p, RECT* rect, int x, int y)
{
    u_long* w = (u_long*)p;
    if (rect == NULL) {
        return;
    }
    w[0] = (w[0] & 0x00FFFFFF) | (5ul << 24);
    w[1] = 0x01000000; /* flush texture cache */
    w[2] = 0x80000000; /* VRAM to VRAM copy */
    w[3] = (rect->x & 0x3FF) | ((u_long)(rect->y & 0x1FF) << 16);
    w[4] = (x & 0x3FF) | ((u_long)(y & 0x1FF) << 16);
    w[5] = (rect->w & 0x3FF) | ((u_long)(rect->h & 0x1FF) << 16);
}

void SetDrawStp(DR_STP* p, int pbw)
{
    u_long* w = (u_long*)p;
    w[0] = (w[0] & 0x00FFFFFF) | (2ul << 24);
    w[1] = 0xE6000000 | (pbw ? 1 : 0);
    w[2] = 0;
}

/* ---- VRAM transfers ---------------------------------------------------- */

static int rect_ok(const RECT* r)
{
    return r != NULL && r->w > 0 && r->h > 0 && r->w <= PC_VRAM_W && r->h <= PC_VRAM_H;
}

int LoadImage(RECT* rect, u_long* p)
{
    if (rect_ok(rect) && p != NULL) {
        pc_gpu_load(rect->x, rect->y, rect->w, rect->h, (const uint16_t*)p);
    }
    return 0;
}

int LoadImage2(RECT* rect, u_long* p) { return LoadImage(rect, p); }

int StoreImage(RECT* rect, u_long* p)
{
    if (rect_ok(rect) && p != NULL) {
        pc_gpu_store(rect->x, rect->y, rect->w, rect->h, (uint16_t*)p);
    }
    return 0;
}

int MoveImage(RECT* rect, int x, int y)
{
    if (rect_ok(rect)) {
        pc_gpu_move(rect->x, rect->y, x, y, rect->w, rect->h);
    }
    return 0;
}

int ClearImage(RECT* rect, u_char r, u_char g, u_char b)
{
    if (rect_ok(rect)) {
        pc_gpu_fill(rect->x, rect->y, rect->w, rect->h, r | (g << 8) | ((u_long)b << 16));
    }
    return 0;
}

int ClearImage2(RECT* rect, u_char r, u_char g, u_char b) { return ClearImage(rect, r, g, b); }

/* ---- Debug font (developer printouts, not shown in the retail game) ---- */

void FntLoad(int tx, int ty)
{
    (void)tx;
    (void)ty;
}

int FntOpen(int x, int y, int w, int h, int isbg, int n)
{
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)isbg;
    (void)n;
    return 0;
}

u_long* FntFlush(int id)
{
    (void)id;
    return NULL;
}

void SetDumpFnt(int id) { (void)id; }
