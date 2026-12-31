/* Save states: a snapshot of the whole emulated machine at a frame boundary.
 *
 * The game is native code, so "where the game is" is not a PS1 CPU register
 * file but the x86 call stack: VSync -> present hook -> this module, below
 * the game's own frames. A state therefore holds, besides the memory, the
 * used part of the game's stack and the registers to resume with. To make
 * that possible the game runs on its own stack at a fixed address
 * (GAME_STACK_BASE), started and, for a load, abandoned by a supervisor on
 * the process's main stack. Context switches use the small routines below
 * rather than setjmp/longjmp, whose saved stack and code pointers glibc
 * scrambles with a key that changes with every process.
 *
 * What a state holds:
 *  - every variable from the start of .data to the end of .bss: the game's
 *    globals, its overlays and the platform layer's emulated hardware (VRAM,
 *    SPU RAM and voices, CD drive, GTE, timers...), except the "pc_host"
 *    section (PC_HOST variables: host handles, heap pointers, options) and
 *    the libc stdio pointers the linker copies into .bss;
 *  - PS1 RAM and the scratchpad;
 *  - the game stack in use, and the resume context.
 * Code and data addresses only stay the same within one build, so a state
 * records a hash of the executable's code and is refused by any other build
 * (memory card saves are the way across builds).
 *
 * A damaged or foreign file is refused before anything is written: the
 * build must match, every region must lie inside one of those ranges and
 * outside the host section, and the resume point must be in the game's code.
 * A state still holds code pointers (callbacks, return addresses), so a
 * crafted one can run arbitrary code: load only states you made, like any
 * executable.
 */
#define _GNU_SOURCE
#include "pc_gpu_gl.h"
#include "pc_state.h"
#include "pc_audio.h"
#include "pc_card.h"
#include "pc_clock.h"
#include "pc_platform.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* ---- Context switching. ---- */

/* PcContext, pc_ctx_save and pc_ctx_jump are declared in pc_state.h. */
#if defined(__x86_64__) /* System V: ctx in rdi, value in esi */
__asm__(".text\n"
        ".globl pc_ctx_save\n"
        ".type pc_ctx_save, @function\n"
        "pc_ctx_save:\n"
        "    movq %rbx, 0(%rdi)\n"
        "    movq %rbp, 8(%rdi)\n"
        "    movq %r12, 16(%rdi)\n"
        "    movq %r13, 24(%rdi)\n"
        "    movq %r14, 32(%rdi)\n"
        "    movq %r15, 40(%rdi)\n"
        "    leaq 8(%rsp), %rcx\n" /* the caller's stack pointer after return */
        "    movq %rcx, 48(%rdi)\n"
        "    movq (%rsp), %rcx\n" /* return address */
        "    movq %rcx, 56(%rdi)\n"
        "    fnstcw 64(%rdi)\n"
        "    stmxcsr 68(%rdi)\n"
        "    xorl %eax, %eax\n"
        "    ret\n"
        ".size pc_ctx_save, .-pc_ctx_save\n"
        ".globl pc_ctx_jump\n"
        ".type pc_ctx_jump, @function\n"
        "pc_ctx_jump:\n"
        "    movl %esi, %eax\n"
        "    movq 0(%rdi), %rbx\n"
        "    movq 8(%rdi), %rbp\n"
        "    movq 16(%rdi), %r12\n"
        "    movq 24(%rdi), %r13\n"
        "    movq 32(%rdi), %r14\n"
        "    movq 40(%rdi), %r15\n"
        "    fldcw 64(%rdi)\n"
        "    ldmxcsr 68(%rdi)\n"
        "    movq 48(%rdi), %rsp\n"
        "    jmp *56(%rdi)\n"
        ".size pc_ctx_jump, .-pc_ctx_jump\n");
#else /* i386, cdecl */
__asm__(".text\n"
        ".globl pc_ctx_save\n"
        ".type pc_ctx_save, @function\n"
        "pc_ctx_save:\n"
        "    movl 4(%esp), %eax\n"
        "    movl %ebx, 0(%eax)\n"
        "    movl %esi, 4(%eax)\n"
        "    movl %edi, 8(%eax)\n"
        "    movl %ebp, 12(%eax)\n"
        "    leal 4(%esp), %ecx\n" /* the caller's stack pointer after return */
        "    movl %ecx, 16(%eax)\n"
        "    movl (%esp), %ecx\n" /* return address */
        "    movl %ecx, 20(%eax)\n"
        "    fnstcw 24(%eax)\n"
        "    stmxcsr 28(%eax)\n"
        "    xorl %eax, %eax\n"
        "    ret\n"
        ".size pc_ctx_save, .-pc_ctx_save\n"
        ".globl pc_ctx_jump\n"
        ".type pc_ctx_jump, @function\n"
        "pc_ctx_jump:\n"
        "    movl 4(%esp), %edx\n"
        "    movl 8(%esp), %eax\n"
        "    movl 0(%edx), %ebx\n"
        "    movl 4(%edx), %esi\n"
        "    movl 8(%edx), %edi\n"
        "    movl 12(%edx), %ebp\n"
        "    fldcw 24(%edx)\n"
        "    ldmxcsr 28(%edx)\n"
        "    movl 16(%edx), %esp\n"
        "    jmp *20(%edx)\n"
        ".size pc_ctx_jump, .-pc_ctx_jump\n");
#endif

/* ---- Layout. ---- */

#define GAME_STACK_BASE 0x70000000u
#define GAME_STACK_SIZE 0x00400000u /* 4 MiB */
#define GAME_STACK_TOP  (GAME_STACK_BASE + GAME_STACK_SIZE)

#define STATE_MAGIC   "VSPCSTAT"
#define STATE_VERSION 1u
#define MAX_REGIONS   16

extern char __data_start[], _end[];             /* linker: .data start, .bss end */
extern char __start_pc_host[], __stop_pc_host[]; /* the PC_HOST section */
extern char __executable_start[], etext[];      /* the code */

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t regionCount;
    uint64_t buildId;
    int64_t clockNs;        /* pc_clock_ns() when saved */
    int32_t frame;          /* frames shown when saved */
    uint32_t reserved;
    PcContext resume;
} StateHeader;

typedef struct {
    uint32_t addr, size;
} Region;

/* Requests to the supervisor (pc_ctx_jump values to mainCtx). */
enum { RUN_START = 0, RUN_LOAD = 1, RUN_DONE = 2, RUN_SAVE = 3, RUN_TRY = 4, RUN_UNDO = 5 };
/* What pc_state_frame's resume point returns. */
enum { RESUMED_SAVED = 2, RESUMED_LOADED = 1 };
/* Supervisor and request state: all of it belongs to this process. */
static PC_HOST PcContext mainCtx;    /* the supervisor, on the main stack */
static PC_HOST PcContext yieldCtx;   /* the game, when it asked for a load */
static PC_HOST PcContext resumeCtx;  /* where a loaded state resumes */
static PC_HOST void (*gameEntry)(void);
static PC_HOST int gameStarted;
static PC_HOST int saveRequested, loadRequested;
static PC_HOST char savePath[1024], loadPath[1024];
static PC_HOST long saveAtFrame = -1;
static PC_HOST long saveFrame; /* the frame being saved */
static PC_HOST long loadAtFrame = -1;
static PC_HOST char loadAtPath[1024];
static PC_HOST int64_t loadedClockNs;

static uint64_t build_id(void)
{
    /* FNV-1a over the code: identical for identical builds. */
    uint64_t h = 0xcbf29ce484222325ull;
    const unsigned char* p;
    for (p = (const unsigned char*)__executable_start; p < (const unsigned char*)etext; ++p) {
        h = (h ^ *p) * 0x100000001b3ull;
    }
    return h;
}

/* Words of the data range that must keep this process's value: the libc
 * stdio pointers, which the linker copies into .bss (R_386_COPY). Returns 1
 * if [a, e) overlaps one of them. */
static int overlaps_host_word(uint64_t a, uint64_t e)
{
    const uintptr_t words[3] = { (uintptr_t)&stdin, (uintptr_t)&stdout, (uintptr_t)&stderr };
    int i;
    for (i = 0; i < 3; ++i) {
        if (words[i] + sizeof(FILE*) > a && words[i] < e) {
            return 1;
        }
    }
    return 0;
}

/* Splits the data range into the regions to save: everything except the
 * host section and the stdio pointers. Returns the region count. */
static int data_regions(Region* out, int max)
{
    uintptr_t start = (uintptr_t)__data_start, end = (uintptr_t)_end;
    uintptr_t hostStart = (uintptr_t)__start_pc_host, hostEnd = (uintptr_t)__stop_pc_host;
    uintptr_t skips[8][2];
    int skipCount = 0, n = 0, i;
    uintptr_t a;
    const FILE* const* stdio[3] = { (const FILE* const*)&stdin, (const FILE* const*)&stdout,
        (const FILE* const*)&stderr };

    if (hostEnd > hostStart) {
        skips[skipCount][0] = hostStart;
        skips[skipCount++][1] = hostEnd;
    }
    for (i = 0; i < 3; ++i) {
        a = (uintptr_t)stdio[i];
        if (a >= start && a < end) {
            skips[skipCount][0] = a;
            skips[skipCount++][1] = a + sizeof(FILE*);
        }
    }
    /* Walk the range, cutting out the skips (few, so a simple scan). */
    a = start;
    while (a < end && n < max) {
        uintptr_t next = end;
        int inside = 0;
        for (i = 0; i < skipCount; ++i) {
            if (a >= skips[i][0] && a < skips[i][1]) {
                a = skips[i][1];
                inside = 1;
                break;
            }
            if (skips[i][0] > a && skips[i][0] < next) {
                next = skips[i][0];
            }
        }
        if (inside) {
            continue;
        }
        out[n].addr = (uint32_t)a;
        out[n].size = (uint32_t)(next - a);
        ++n;
        a = next;
    }
    return n;
}

/* A region from a file is acceptable if it lies inside one of the ranges a
 * state may hold, and outside the host section and stdio pointers. */
static int region_allowed(uint32_t addr, uint32_t size)
{
    uint64_t a = addr, e = (uint64_t)addr + size;
    uint64_t hostStart = (uintptr_t)__start_pc_host, hostEnd = (uintptr_t)__stop_pc_host;

    if (size == 0 || (e > hostStart && a < hostEnd) || overlaps_host_word(a, e)) {
        return 0;
    }
    if (a >= (uintptr_t)__data_start && e <= (uintptr_t)_end) {
        return 1;
    }
    if (a >= PC_PSX_RAM_BASE && e <= (uint64_t)PC_PSX_RAM_BASE + PC_PSX_RAM_SIZE) {
        return 1;
    }
    if (a >= PC_SCRATCH_BASE && e <= (uint64_t)PC_SCRATCH_BASE + PC_SCRATCH_SIZE) {
        return 1;
    }
    return a >= GAME_STACK_BASE && e <= GAME_STACK_TOP;
}

/* ---- Saving (by the supervisor, on the main stack: the game stack is
 * idle, its contents exactly as at the resume point). ---- */

/* Lowest used address of the game stack (a fresh mapping is all zeros),
 * rounded down to 64 bytes and never above the resume point. */
static uint32_t stack_low(void)
{
    const uint32_t* p = (const uint32_t*)(uintptr_t)GAME_STACK_BASE;
    const uint32_t* end = (const uint32_t*)(uintptr_t)resumeCtx.sp;
    while (p < end && *p == 0) {
        ++p;
    }
    return (uint32_t)(uintptr_t)p & ~63u;
}

static int write_state(const char* path, long frame)
{
    Region regions[MAX_REGIONS];
    StateHeader h;
    char tmp[1100];
    FILE* f;
    int n, i, ok = 1;

    n = data_regions(regions, MAX_REGIONS - 3);
    regions[n].addr = PC_PSX_RAM_BASE;
    regions[n++].size = PC_PSX_RAM_SIZE;
    regions[n].addr = PC_SCRATCH_BASE;
    regions[n++].size = PC_SCRATCH_SIZE;
    /* The stack: not only the live frames above esp but also what lies
     * below, down to the deepest byte ever written. Game code reads some
     * uninitialised locals (as on the PS1), so a loaded state must give
     * them the same leftovers to replay the same way. */
    regions[n].addr = stack_low();
    regions[n].size = GAME_STACK_TOP - regions[n].addr;
    ++n;

    memset(&h, 0, sizeof h);
    memcpy(h.magic, STATE_MAGIC, sizeof h.magic);
    h.version = STATE_VERSION;
    h.regionCount = (uint32_t)n;
    h.buildId = build_id();
    h.clockNs = pc_clock_ns();
    h.frame = (int32_t)frame;
    h.resume = resumeCtx;

    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    pc_make_parent_dirs(path);
    f = fopen(tmp, "wb");
    if (f == NULL) {
        pc_log("state: cannot write %s: %s", tmp, strerror(errno));
        return 0;
    }
    ok = fwrite(&h, sizeof h, 1, f) == 1;
    for (i = 0; ok && i < n; ++i) {
        ok = fwrite(&regions[i], sizeof regions[i], 1, f) == 1
            && fwrite((const void*)(uintptr_t)regions[i].addr, 1, regions[i].size, f)
                   == regions[i].size;
    }
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path) != 0) {
        pc_log("state: cannot save %s: %s", path, strerror(errno));
        remove(tmp);
        return 0;
    }
    pc_log("state: saved frame %ld to %s", frame, path);
    return 1;
}

/* ---- Loading (on the main stack, the game stack is not in use). ---- */

/* Reads a state into memory. Everything is checked before the first byte of
 * machine memory is written. Returns 1 and fills resumeCtx on success. */
static int read_state(const char* path)
{
    StateHeader h;
    Region regions[MAX_REGIONS];
    long offsets[MAX_REGIONS];
    FILE* f = fopen(path, "rb");
    long fileSize, pos;
    uint32_t i;
    int ok = 0;

    if (f == NULL) {
        pc_log("state: cannot open %s: %s", path, strerror(errno));
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (fileSize = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        pc_log("state: cannot read %s", path);
        goto done;
    }
    if (fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, STATE_MAGIC, sizeof h.magic) != 0
        || h.version != STATE_VERSION) {
        pc_log("state: %s is not a save state of this port (or an older version)", path);
        goto done;
    }
    if (h.buildId != build_id()) {
        pc_log("state: %s was saved by another build of the game; states only load in the "
               "build that wrote them (use a memory card save across builds)", path);
        goto done;
    }
    if (h.regionCount == 0 || h.regionCount > MAX_REGIONS
        || h.resume.sp < GAME_STACK_BASE || h.resume.sp >= GAME_STACK_TOP
        || h.resume.ip < (uintptr_t)__executable_start || h.resume.ip >= (uintptr_t)etext) {
        pc_log("state: %s is damaged (bad header)", path);
        goto done;
    }
    pos = (long)sizeof h;
    for (i = 0; i < h.regionCount; ++i) {
        if (fread(&regions[i], sizeof regions[i], 1, f) != 1
            || !region_allowed(regions[i].addr, regions[i].size)) {
            pc_log("state: %s is damaged (bad region %u)", path, i);
            goto done;
        }
        offsets[i] = pos + (long)sizeof regions[i];
        pos = offsets[i] + (long)regions[i].size;
        if (pos > fileSize || fseek(f, pos, SEEK_SET) != 0) {
            pc_log("state: %s is truncated", path);
            goto done;
        }
    }
    if (pos != fileSize) {
        pc_log("state: %s has trailing data", path);
        goto done;
    }
    for (i = 0; i < h.regionCount; ++i) {
        if (fseek(f, offsets[i], SEEK_SET) != 0
            || fread((void*)(uintptr_t)regions[i].addr, 1, regions[i].size, f)
                   != regions[i].size) {
            /* Memory is half-written: the game cannot continue. */
            pc_fatal("state: read error in %s after the load started", path);
        }
    }
    resumeCtx = h.resume;
    loadedClockNs = h.clockNs;
    ok = 1;
    pc_log("state: loaded frame %d from %s", h.frame, path);
done:
    fclose(f);
    return ok;
}

/* ---- Trial runs: the same regions, copied to the heap and back. ---- */

PC_HOST int pc_state_trying;
static PC_HOST PcContext tryCtx;
static PC_HOST Region tryRegions[MAX_REGIONS];
static PC_HOST int tryCount;
static PC_HOST char* tryCopy;
static PC_HOST size_t tryCap;

static int try_save(void)
{
    size_t total = 0;
    char* p;
    int n, i;
    resumeCtx = tryCtx; /* stack_low reads it */
    n = data_regions(tryRegions, MAX_REGIONS - 3);
    tryRegions[n].addr = PC_PSX_RAM_BASE;
    tryRegions[n++].size = PC_PSX_RAM_SIZE;
    tryRegions[n].addr = PC_SCRATCH_BASE;
    tryRegions[n++].size = PC_SCRATCH_SIZE;
    tryRegions[n].addr = stack_low();
    tryRegions[n].size = GAME_STACK_TOP - tryRegions[n].addr;
    tryCount = ++n;
    for (i = 0; i < n; ++i) {
        total += tryRegions[i].size;
    }
    if (total > tryCap) {
        free(tryCopy);
        tryCopy = malloc(total);
        tryCap = tryCopy != NULL ? total : 0;
        if (tryCopy == NULL) {
            return 0;
        }
    }
    for (i = 0, p = tryCopy; i < n; p += tryRegions[i++].size) {
        memcpy(p, (const void*)(uintptr_t)tryRegions[i].addr, tryRegions[i].size);
    }
    return 1;
}

static void try_restore(void)
{
    const char* p = tryCopy;
    uint32_t low;
    int i;
    /* The trial may have gone deeper into the stack: leftovers there are
     * zeros again, as before it. */
    resumeCtx = tryCtx;
    low = stack_low();
    if (low < tryRegions[tryCount - 1].addr) {
        memset((void*)(uintptr_t)low, 0, tryRegions[tryCount - 1].addr - low);
    }
    for (i = 0; i < tryCount; p += tryRegions[i++].size) {
        memcpy((void*)(uintptr_t)tryRegions[i].addr, p, tryRegions[i].size);
    }
}

/* What pc_state_try's resume point returns. */
enum { TRY_FAILED = 1, TRY_STARTED = 2, TRY_UNDONE = 3 };

PC_NO_CANARY int pc_state_try(void)
{
    switch (pc_ctx_save(&tryCtx)) {
    case 0:
        pc_ctx_jump(&mainCtx, RUN_TRY); /* copied from the main stack */
    case TRY_STARTED:
        return 1;
    case TRY_UNDONE:
        pc_gpu_gl_reload();
        return 0;
    default:
        return -1;
    }
}

void pc_state_undo(void) { pc_ctx_jump(&mainCtx, RUN_UNDO); }

/* ---- Supervisor. ---- */

static PC_NO_CANARY __attribute__((noreturn)) void game_trampoline(void)
{
    gameEntry();
    pc_ctx_jump(&mainCtx, RUN_DONE);
}

static __attribute__((noreturn)) void start_game(void)
{
    static PC_HOST PcContext start;
    uintptr_t sp = GAME_STACK_TOP - 32;

    /* At a function's entry the ABI wants the stack pointer plus one word
     * 16-byte aligned; that word is the (never used) return address. */
    sp -= sizeof(uintptr_t);
    *(uintptr_t*)sp = 0;
    memset(&start, 0, sizeof start);
    start.sp = sp;
    start.ip = (uintptr_t)game_trampoline;
    start.fpuControl = 0x037F; /* x87 default: round to nearest, extended */
    start.mxcsr = 0x1F80;      /* SSE default */
    gameStarted = 1;
    pc_ctx_jump(&start, 0);
}

void pc_state_run(void (*entry)(void), const char* startPath)
{
    void* stack = mmap((void*)(uintptr_t)GAME_STACK_BASE, GAME_STACK_SIZE,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    int r;

    if (stack != (void*)(uintptr_t)GAME_STACK_BASE) {
        pc_fatal("cannot map the game stack at 0x%08X: %s", GAME_STACK_BASE, strerror(errno));
    }
    gameEntry = entry;
    if (startPath != NULL) {
        snprintf(loadPath, sizeof loadPath, "%s", startPath);
        loadRequested = 1;
    }
    /* The supervisor: the game comes back here (pc_ctx_jump to mainCtx)
     * to save or load, so that neither runs on the stack being saved. */
    r = pc_ctx_save(&mainCtx);
    if (r == RUN_DONE) {
        return;
    }
    if (r == RUN_SAVE) {
        write_state(savePath, saveFrame);
        pc_ctx_jump(&resumeCtx, RESUMED_SAVED);
    }
    if (r == RUN_TRY) {
        pc_state_trying = try_save();
        pc_card_trial(1);
        pc_ctx_jump(&tryCtx, pc_state_trying ? TRY_STARTED : TRY_FAILED);
    }
    if (r == RUN_UNDO) {
        try_restore();
        pc_card_trial(0);
        pc_state_trying = 0;
        pc_ctx_jump(&tryCtx, TRY_UNDONE);
    }
    if (loadRequested) {
        loadRequested = 0;
        if (read_state(loadPath)) {
            gameStarted = 1;
            pc_ctx_jump(&resumeCtx, RESUMED_LOADED); /* continue in pc_state_frame */
        }
        if (gameStarted) {
            pc_ctx_jump(&yieldCtx, 1); /* load failed: carry on playing */
        }
        pc_fatal("could not load the start state %s", loadPath);
    }
    start_game();
}

/* ---- Requests, served at frame boundaries. ---- */

void pc_state_request_save(const char* path)
{
    snprintf(savePath, sizeof savePath, "%s", path);
    saveRequested = 1;
}

void pc_state_request_load(const char* path)
{
    snprintf(loadPath, sizeof loadPath, "%s", path);
    loadRequested = 1;
}

void pc_state_save_at(long frame, const char* path)
{
    snprintf(savePath, sizeof savePath, "%s", path);
    saveAtFrame = frame;
}

void pc_state_load_at(long frame, const char* path)
{
    snprintf(loadAtPath, sizeof loadAtPath, "%s", path);
    loadAtFrame = frame;
}

static void after_load(void)
{
    pc_clock_resume(loadedClockNs);
    pc_gpu_gl_reload();
    pc_audio_flush();
}

PC_NO_CANARY void pc_state_frame(long framesShown)
{
    if (saveAtFrame >= 0 && framesShown == saveAtFrame) {
        saveAtFrame = -1;
        saveRequested = 1;
    }
    if (loadAtFrame >= 0 && framesShown == loadAtFrame) {
        loadAtFrame = -1;
        pc_state_request_load(loadAtPath);
    }
    if (saveRequested) {
        saveRequested = 0;
        saveFrame = framesShown;
        switch (pc_ctx_save(&resumeCtx)) {
        case 0:
            pc_ctx_jump(&mainCtx, RUN_SAVE); /* written from the main stack */
        case RESUMED_LOADED:
            after_load(); /* a state saved here was just loaded */
            return;
        default: /* RESUMED_SAVED */
            break;
        }
    }
    if (loadRequested) {
        /* Loading overwrites the game stack: do it from the main stack. */
        if (pc_ctx_save(&yieldCtx) == 0) {
            pc_ctx_jump(&mainCtx, RUN_LOAD);
        }
        /* Back here only if the load failed. */
    }
}

const char* pc_state_default_path(void)
{
    static PC_HOST char path[1024];
    const char* data = getenv("XDG_DATA_HOME");
    const char* home = getenv("HOME");
    if (data != NULL && *data == '/') {
        snprintf(path, sizeof path, "%s/vagrantstory/quicksave.vss", data);
    } else if (home != NULL && *home != '\0') {
        snprintf(path, sizeof path, "%s/.local/share/vagrantstory/quicksave.vss", home);
    } else {
        return NULL;
    }
    return path;
}
