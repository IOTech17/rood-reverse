/* Save states (port/src/state.c). */
#pragma once

#include "pc_platform.h" /* PC_HOST */
#include <stdint.h>

/* An execution context: like a jmp_buf, but stored as plain values, so that
 * one saved by another process (in a state) can be resumed. The callee-saved
 * registers, the stack pointer after return (sp) and the return address (ip). */
#if defined(__x86_64__)
typedef struct {
    uint64_t rbx, rbp, r12, r13, r14, r15, sp, ip;
    uint32_t fpuControl; /* x87 control word (low 16 bits) */
    uint32_t mxcsr;
} PcContext;
#else
typedef struct {
    uint32_t ebx, esi, edi, ebp, sp, ip;
    uint32_t fpuControl; /* x87 control word (low 16 bits) */
    uint32_t mxcsr;
} PcContext;
#endif

/* Like setjmp: returns 0, and again (with `value`) after pc_ctx_jump. */
__attribute__((returns_twice)) int pc_ctx_save(PcContext* ctx);
/* Like longjmp. */
__attribute__((noreturn)) void pc_ctx_jump(const PcContext* ctx, int value);

/* Runs the game (`entry`, which normally never returns) on its own
 * fixed-address stack, so that a state can hold the game's call stack. If
 * `loadPath` is set, the game starts from that state instead. Returns when
 * the game returns. */
void pc_state_run(void (*entry)(void), const char* loadPath);

/* Asks for a save (or a load) at the next frame boundary. The path is
 * copied. */
void pc_state_request_save(const char* path);
void pc_state_request_load(const char* path);

/* Saves when framesShown reaches `frame` (--save-state-at). */
void pc_state_save_at(long frame, const char* path);

/* Loads `path` when framesShown reaches `frame` (--load-state-at: the same
 * path as the window's load key, for tests). */
void pc_state_load_at(long frame, const char* path);

/* A trial run, for the paused editor's live view: pc_state_try keeps a copy
 * of the machine in memory and returns 1, and the game may run on; at a
 * later point of the game pc_state_undo puts everything back, and the same
 * pc_state_try call returns once more, with 0. -1: no memory for the copy.
 * pc_state_trying: 1 in between; nothing may leave the process then (sound,
 * dumps, saves). */
int pc_state_try(void);
__attribute__((noreturn)) void pc_state_undo(void);
extern int pc_state_trying;

/* Called once per displayed frame, after the frame counter advanced: the
 * only point where states are saved or loaded. */
void pc_state_frame(long framesShown);

/* Default file for the window's quick save/load keys. NULL if unknown. */
const char* pc_state_default_path(void);
