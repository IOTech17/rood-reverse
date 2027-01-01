/* Memory card (PsyQ libcard and the BIOS "bu" file device).
 *
 * Each slot is a standard raw 128 KiB memory card image (.mcd), the format
 * PS1 emulators use, so saves move freely between this port and an emulator:
 *   block 0       header frame, 15 directory frames, broken-sector list
 *   blocks 1..15  file data, 8 KiB each; directory frame N describes block N
 * A directory frame holds the block state (0x51 first block of a file, 0x52
 * middle, 0x53 last, 0xA0 free), the file size (first block only), the next
 * block of the file (0-based, 0xFFFF = none), the file name and an XOR
 * checksum in its last byte.
 *
 * The game's save code (src/MENU/memcard.h) uses:
 *  - _card_info / _card_load / _card_clear, whose result arrives as a card
 *    event (I/O end, error, timeout = no card, new card = unformatted);
 *  - the BIOS file API on "bu00:" (slot 1) and "bu10:" (slot 2), renamed
 *    psx_* in the PC build: open (O_CREAT with the block count in bits
 *    16+), read/write (O_NOWAIT completes with a software card I/O end
 *    event), close, erase and rename (1 = success, 0 = failure, like the
 *    BIOS), firstfile/nextfile with '?' and '*' wildcards.
 * Every change is written back to the image file at once (written to a
 * temporary file, then renamed over the image), so a crash never leaves a
 * half-written card.
 */
#define _POSIX_C_SOURCE 200809L
#define _LANGUAGE_C /* kernel.h declares struct DIRENTRY only for C */
#include "pc_card.h"
#include "pc_events.h"
#include "pc_platform.h"
#include "pc_state.h"
#include "psx_types.h"
#include <kernel.h>
#include <sys/file.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define CARD_SIZE     (128 * 1024)
#define FRAME_SIZE    128
#define BLOCK_SIZE    (8 * 1024)
#define BLOCK_COUNT   15 /* data blocks */
#define NAME_LEN      20 /* longest file name, without the terminating zero */
#define MAX_FILES     4  /* open file descriptors */

enum {
    STATE_FIRST = 0x51,
    STATE_MIDDLE = 0x52,
    STATE_LAST = 0x53,
    STATE_FREE = 0xA0,
    NEXT_NONE = 0xFFFF,
};

typedef struct {
    char path[1024];          /* image file; empty = no card in the slot */
    unsigned char data[CARD_SIZE];
    int present;              /* a valid image is loaded */
} Card;

typedef struct {
    int used;
    int slot;
    int block;                /* first block, 1..15 */
    long pos;
    unsigned long mode;
} OpenFile;

/* The cards belong to the host, not to save states: the image files stay
 * authoritative when a state is loaded (like an emulator's memory cards). */
static PC_HOST Card cards[2];
static PC_HOST OpenFile files[MAX_FILES];

/* firstfile/nextfile search state. */
static PC_HOST int searchSlot = -1;
static PC_HOST int searchBlock;
static PC_HOST char searchPattern[NAME_LEN + 1];

static unsigned char* frame(Card* c, int block, int index)
{
    return c->data + block * BLOCK_SIZE + index * FRAME_SIZE;
}

static unsigned char* dir_frame(Card* c, int block) { return frame(c, 0, block); }

static uint32_t get32(const unsigned char* p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(unsigned char* p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void set_checksum(unsigned char* f)
{
    unsigned char x = 0;
    int i;
    for (i = 0; i < FRAME_SIZE - 1; ++i) {
        x ^= f[i];
    }
    f[FRAME_SIZE - 1] = x;
}

static void set_dir(Card* c, int block, int state, uint32_t size, int next, const char* name)
{
    unsigned char* f = dir_frame(c, block);
    memset(f, 0, FRAME_SIZE);
    put32(f, state);
    put32(f + 4, size);
    f[8] = next;
    f[9] = next >> 8;
    if (name != NULL) {
        strncpy((char*)f + 10, name, NAME_LEN);
    }
    set_checksum(f);
}

static void format_image(Card* c)
{
    int i;
    unsigned char* f;

    memset(c->data, 0, CARD_SIZE);
    f = frame(c, 0, 0);
    f[0] = 'M';
    f[1] = 'C';
    set_checksum(f);
    for (i = 1; i <= BLOCK_COUNT; ++i) {
        set_dir(c, i, STATE_FREE, 0, NEXT_NONE, NULL);
    }
    for (i = 16; i < 36; ++i) { /* broken sector list: none */
        f = frame(c, 0, i);
        put32(f, 0xFFFFFFFF);
        f[8] = 0xFF;
        f[9] = 0xFF;
        set_checksum(f);
    }
    memcpy(frame(c, 0, 63), frame(c, 0, 0), FRAME_SIZE); /* write test frame */
}

static int save_image(Card* c)
{
    char tmp[sizeof c->path + 8];
    FILE* f;
    int ok;

    if (pc_state_trying) {
        return 1;
    }
    snprintf(tmp, sizeof tmp, "%s.tmp", c->path);
    f = fopen(tmp, "wb");
    if (f == NULL) {
        pc_log("memory card: cannot write %s: %s", tmp, strerror(errno));
        return 0;
    }
    ok = fwrite(c->data, 1, CARD_SIZE, f) == CARD_SIZE;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, c->path) != 0) {
        pc_log("memory card: cannot save %s: %s", c->path, strerror(errno));
        remove(tmp);
        return 0;
    }
    return 1;
}

void pc_card_trial(int on)
{
    static PC_HOST Card* cardsWere; /* heap: 256 KB of the 24-bit window (platform.c) otherwise */
    static PC_HOST OpenFile filesWere[MAX_FILES];
    if (cardsWere == NULL && (cardsWere = malloc(sizeof cards)) == NULL) {
        pc_fatal("memory card: out of memory");
    }
    if (on) {
        memcpy(cardsWere, cards, sizeof cards);
        memcpy(filesWere, files, sizeof files);
    } else {
        memcpy(cards, cardsWere, sizeof cards);
        memcpy(files, filesWere, sizeof files);
    }
}

void pc_make_parent_dirs(const char* path)
{
    char buf[1024];
    char* p;

    snprintf(buf, sizeof buf, "%s", path);
    for (p = buf + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0755);
            *p = '/';
        }
    }
}

static void load_image(int slot, const char* path)
{
    Card* c = &cards[slot];
    FILE* f;

    snprintf(c->path, sizeof c->path, "%s", path);
    f = fopen(path, "rb");
    if (f == NULL) {
        if (errno != ENOENT) {
            pc_log("memory card %d: cannot open %s: %s", slot + 1, path, strerror(errno));
            return;
        }
        /* No image yet: a new, formatted card, like inserting a blank one. */
        pc_make_parent_dirs(path);
        format_image(c);
        if (!save_image(c)) {
            return;
        }
        pc_log("memory card %d: created %s", slot + 1, path);
        c->present = 1;
        return;
    }
    if (fread(c->data, 1, CARD_SIZE, f) != CARD_SIZE || fgetc(f) != EOF
        || c->data[0] != 'M' || c->data[1] != 'C') {
        /* Never format a file we did not create: report no card instead. */
        pc_log("memory card %d: %s is not a 128 KiB raw memory card image (.mcd); "
               "slot left empty", slot + 1, path);
        fclose(f);
        return;
    }
    fclose(f);
    c->present = 1;
    pc_log("memory card %d: %s", slot + 1, path);
}

void pc_card_init(const char* slot1, const char* slot2)
{
    if (slot1 != NULL && *slot1 != '\0') {
        load_image(0, slot1);
    }
    if (slot2 != NULL && *slot2 != '\0') {
        load_image(1, slot2);
    }
}

/* "bu00:NAME" -> slot 0 and NAME; "bu10:..." -> slot 1. NULL if no card. */
static Card* parse_name(const char* full, int* slot, const char** name)
{
    if (full == NULL || strncmp(full, "bu", 2) != 0 || (full[2] != '0' && full[2] != '1')
        || full[3] != '0' || full[4] != ':') {
        return NULL;
    }
    *slot = full[2] - '0';
    *name = full + 5;
    return cards[*slot].present ? &cards[*slot] : NULL;
}

static const char* dir_name(Card* c, int block) { return (const char*)dir_frame(c, block) + 10; }

static int dir_state(Card* c, int block) { return get32(dir_frame(c, block)) & 0xFF; }

static int dir_next(Card* c, int block)
{
    const unsigned char* f = dir_frame(c, block);
    return f[8] | f[9] << 8;
}

static int find_file(Card* c, const char* name)
{
    int b;
    for (b = 1; b <= BLOCK_COUNT; ++b) {
        if (dir_state(c, b) == STATE_FIRST && strncmp(dir_name(c, b), name, NAME_LEN) == 0) {
            return b;
        }
    }
    return 0;
}

/* Data block holding byte `pos` of the file starting at `first`; 0 if past
 * the end of its block chain. */
static int block_at(Card* c, int first, long pos)
{
    int b = first;
    long n;
    for (n = pos / BLOCK_SIZE; n > 0 && b != 0; --n) {
        int next = dir_next(c, b);
        b = (next == NEXT_NONE) ? 0 : next + 1;
    }
    return b;
}

static void free_chain(Card* c, int first)
{
    int b = first;
    while (b >= 1 && b <= BLOCK_COUNT) {
        int next = dir_next(c, b);
        set_dir(c, b, STATE_FREE, 0, NEXT_NONE, NULL);
        b = (next == NEXT_NONE) ? 0 : next + 1;
    }
}

static int wildcard_match(const char* pattern, const char* name)
{
    int i;
    for (i = 0; i < NAME_LEN; ++i) {
        if (pattern[i] == '*') {
            return 1;
        }
        if (pattern[i] != '?' && pattern[i] != name[i]) {
            return 0;
        }
        if (pattern[i] == '\0') {
            return 1;
        }
    }
    return 1;
}

/* struct DIRENTRY as the game lays it out (kernel.h, 40 bytes): its next
 * is a 4-byte game pointer. In the 64-bit build the host's own struct
 * DIRENTRY has an 8-byte next (48 bytes): filling that overwrote the game's
 * stack past its DIRENTRY (the title screen's save check crashed). */
typedef struct {
    char name[20];
    int32_t attr;
    int32_t size;
    uint32_t next;
    int32_t head;
    char system[4];
} PsxDirEntry;
_Static_assert(sizeof(PsxDirEntry) == 40, "the PS1's struct DIRENTRY");

static void fill_direntry(Card* c, int block, PsxDirEntry* d)
{
    memset(d, 0, sizeof *d);
    strncpy(d->name, dir_name(c, block), sizeof d->name - 1);
    d->attr = STATE_FIRST;
    d->size = (int32_t)get32(dir_frame(c, block) + 4);
    d->head = block;
}

static struct DIRENTRY* search_next(struct DIRENTRY* dir)
{
    Card* c;
    if (searchSlot < 0 || dir == NULL) {
        return NULL;
    }
    c = &cards[searchSlot];
    for (; searchBlock <= BLOCK_COUNT; ++searchBlock) {
        if (dir_state(c, searchBlock) == STATE_FIRST
            && wildcard_match(searchPattern, dir_name(c, searchBlock))) {
            fill_direntry(c, searchBlock++, (PsxDirEntry*)dir);
            return dir;
        }
    }
    return NULL;
}

/* ---- libcard: the result of each command arrives as a card event. ---- */

static void report(int chan, unsigned long desc)
{
    int slot = (chan >> 4) & 1;
    pc_events_deliver(desc, cards[slot].present ? EvSpIOE : EvSpTIMOUT);
}

void InitCARD(long val) { (void)val; }

long StartCARD(void) { return 1; }

void _bu_init(void) {}

long _card_info(long chan)
{
    report(chan, SwCARD);
    return 1;
}

long _card_load(long chan)
{
    report(chan, SwCARD);
    return 1;
}

long _card_clear(long chan)
{
    report(chan, HwCARD);
    return 1;
}

long _card_format(long chan)
{
    Card* c = &cards[(chan >> 4) & 1];
    if (c->present) {
        format_image(c);
        save_image(c);
    }
    report(chan, SwCARD);
    return 1;
}

/* ---- BIOS file API ---- */

long psx_open(char* fullName, unsigned long mode)
{
    int slot;
    const char* name;
    Card* c = parse_name(fullName, &slot, &name);
    int first;
    int i;

    if (c == NULL || strlen(name) == 0 || strlen(name) > NAME_LEN) {
        return -1;
    }
    first = find_file(c, name);
    if (mode & FCREAT) {
        int blocks = (int)(mode >> 16);
        int found[BLOCK_COUNT];
        int n = 0;

        if (first != 0) {
            return -1; /* the BIOS does not overwrite: the game erases first */
        }
        if (blocks < 1) {
            blocks = 1;
        }
        for (i = 1; i <= BLOCK_COUNT && n < blocks; ++i) {
            if (dir_state(c, i) == STATE_FREE) {
                found[n++] = i;
            }
        }
        if (n < blocks) {
            return -1; /* card full */
        }
        for (i = 0; i < n; ++i) {
            int state = (i == 0) ? STATE_FIRST : (i == n - 1) ? STATE_LAST : STATE_MIDDLE;
            int next = (i == n - 1) ? NEXT_NONE : found[i + 1] - 1;
            set_dir(c, found[i], state, (i == 0) ? (uint32_t)blocks * BLOCK_SIZE : 0, next,
                (i == 0) ? name : NULL);
            memset(c->data + found[i] * BLOCK_SIZE, 0, BLOCK_SIZE);
        }
        if (!save_image(c)) {
            return -1;
        }
        first = found[0];
    } else if (first == 0) {
        return -1;
    }
    for (i = 0; i < MAX_FILES; ++i) {
        if (!files[i].used) {
            files[i].used = 1;
            files[i].slot = slot;
            files[i].block = first;
            files[i].pos = 0;
            files[i].mode = mode;
            return i;
        }
    }
    pc_log("memory card: too many open files");
    return -1;
}

long psx_close(long fd)
{
    if (fd < 0 || fd >= MAX_FILES || !files[fd].used) {
        return -1;
    }
    files[fd].used = 0;
    return fd;
}

/* Copies between the file and buf; returns the byte count or -1. */
static long transfer(long fd, void* buf, long n, int writing)
{
    OpenFile* f;
    Card* c;
    long size;
    long done = 0;

    if (fd < 0 || fd >= MAX_FILES || !files[fd].used || n < 0) {
        return -1;
    }
    f = &files[fd];
    c = &cards[f->slot];
    if (!c->present || !(f->mode & (writing ? FWRITE : FREAD))) {
        return -1;
    }
    size = (long)get32(dir_frame(c, f->block) + 4);
    if (f->pos + n > size) {
        n = size - f->pos;
    }
    while (done < n) {
        int b = block_at(c, f->block, f->pos);
        long off = f->pos % BLOCK_SIZE;
        long chunk = BLOCK_SIZE - off;
        unsigned char* p;
        if (b == 0) {
            break;
        }
        if (chunk > n - done) {
            chunk = n - done;
        }
        p = c->data + b * BLOCK_SIZE + off;
        if (writing) {
            memcpy(p, (unsigned char*)buf + done, chunk);
        } else {
            memcpy((unsigned char*)buf + done, p, chunk);
        }
        done += chunk;
        f->pos += chunk;
    }
    if (writing && done > 0 && !save_image(c)) {
        return -1;
    }
    if (f->mode & FASYNC) {
        pc_events_deliver(SwCARD, EvSpIOE); /* the transfer is already done */
    }
    return done;
}

long psx_read(long fd, void* buf, long n) { return transfer(fd, buf, n, 0); }

long psx_write(long fd, void* buf, long n) { return transfer(fd, buf, n, 1); }

long psx_erase(char* fullName)
{
    int slot;
    const char* name;
    Card* c = parse_name(fullName, &slot, &name);
    int first = (c != NULL) ? find_file(c, name) : 0;

    if (first == 0) {
        return 0;
    }
    free_chain(c, first);
    return save_image(c) ? 1 : 0;
}

long psx_rename(char* fromName, char* toName)
{
    int slot, toSlot;
    const char* from;
    const char* to;
    Card* c = parse_name(fromName, &slot, &from);
    int first;

    if (c == NULL || parse_name(toName, &toSlot, &to) != c || strlen(to) == 0
        || strlen(to) > NAME_LEN || find_file(c, to) != 0) {
        return 0;
    }
    first = find_file(c, from);
    if (first == 0) {
        return 0;
    }
    {
        unsigned char* f = dir_frame(c, first);
        memset(f + 10, 0, NAME_LEN + 1);
        strncpy((char*)f + 10, to, NAME_LEN);
        set_checksum(f);
    }
    return save_image(c) ? 1 : 0;
}

struct DIRENTRY* psx_firstfile(char* pattern, struct DIRENTRY* dir)
{
    int slot;
    const char* name;

    searchSlot = -1;
    if (parse_name(pattern, &slot, &name) == NULL) {
        return NULL;
    }
    snprintf(searchPattern, sizeof searchPattern, "%s", name);
    searchSlot = slot;
    searchBlock = 1;
    return search_next(dir);
}

struct DIRENTRY* psx_nextfile(struct DIRENTRY* dir) { return search_next(dir); }
