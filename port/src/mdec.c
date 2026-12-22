/* Movie decoding: PsyQ libpress (DecDCT*) and the MDEC hardware in software.
 *
 * Pipeline, as on the PS1:
 *  1. DecDCTvlc2: the compressed frame (STR "bitstream" v2 or v3) is turned
 *     into MDEC run-level codes: per 8x8 block, a DC word
 *     (quant scale << 10 | DC) then (zero run << 10 | AC level) words, ended
 *     by 0xFE00. Blocks come six per 16x16 macroblock: Cr, Cb, Y1-Y4.
 *  2. DecDCTin: the MDEC dequantizes, runs the inverse DCT and converts
 *     YCbCr to RGB; we decode the whole frame there.
 *  3. DecDCTout: the game pulls the RGB output in macroblock column order
 *     (each column 16 pixels wide, top to bottom); after each transfer its
 *     callback uploads the column to VRAM and requests the next one.
 *
 * References: psx-spx "Macroblock Decoder (MDEC)" and "CDROM File Video STR
 * Streaming and BS Picture Compression"; AC codes are the standard MPEG-1
 * intra DCT coefficient table (ISO/IEC 11172-2 Table B.14).
 */
#include "pc_gpu.h"
#include "pc_platform.h"
#include "pc_stream.h"
#include "psx_types.h"
#include <libpress.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define EOB_CODE        0xFE00
/* Hard cap on DecDCTvlc2 output: the game's run-level buffers are 0x23000
 * bytes (TITLE.PRG 22C.c); a header asking for more is truncated. */
#define MAX_OUT_HALVES  (0x23000 / 2)
#define MAX_MACROBLOCKS (40 * 30)     /* 640x480 */

/* ---- AC coefficient VLC table (MPEG-1 Table B.14, without sign bit) ---- */

typedef struct {
    const char* code;
    unsigned char run;
    unsigned char level;
} AcCode;

static const AcCode acTable[] = {
    { "11", 0, 1 }, { "011", 1, 1 }, { "0100", 0, 2 }, { "0101", 2, 1 },
    { "00101", 0, 3 }, { "00111", 3, 1 }, { "00110", 4, 1 }, { "000110", 1, 2 },
    { "000111", 5, 1 }, { "000101", 6, 1 }, { "000100", 7, 1 }, { "0000110", 0, 4 },
    { "0000100", 2, 2 }, { "0000111", 8, 1 }, { "0000101", 9, 1 }, { "00100110", 0, 5 },
    { "00100001", 0, 6 }, { "00100101", 1, 3 }, { "00100100", 3, 2 }, { "00100111", 10, 1 },
    { "00100011", 11, 1 }, { "00100010", 12, 1 }, { "00100000", 13, 1 },
    { "0000001010", 0, 7 }, { "0000001100", 1, 4 }, { "0000001011", 2, 3 },
    { "0000001111", 4, 2 }, { "0000001001", 5, 2 }, { "0000001110", 14, 1 },
    { "0000001101", 15, 1 }, { "0000001000", 16, 1 }, { "000000011101", 0, 8 },
    { "000000011000", 0, 9 }, { "000000010011", 0, 10 }, { "000000010000", 0, 11 },
    { "000000011011", 1, 5 }, { "000000010100", 2, 4 }, { "000000011100", 3, 3 },
    { "000000010010", 4, 3 }, { "000000011110", 6, 2 }, { "000000010101", 7, 2 },
    { "000000010001", 8, 2 }, { "000000011111", 17, 1 }, { "000000011010", 18, 1 },
    { "000000011001", 19, 1 }, { "000000010111", 20, 1 }, { "000000010110", 21, 1 },
    { "0000000011010", 0, 12 }, { "0000000011001", 0, 13 }, { "0000000011000", 0, 14 },
    { "0000000010111", 0, 15 }, { "0000000010110", 1, 6 }, { "0000000010101", 1, 7 },
    { "0000000010100", 2, 5 }, { "0000000010011", 3, 4 }, { "0000000010010", 5, 3 },
    { "0000000010001", 9, 2 }, { "0000000010000", 10, 2 }, { "0000000011111", 22, 1 },
    { "0000000011110", 23, 1 }, { "0000000011101", 24, 1 }, { "0000000011100", 25, 1 },
    { "0000000011011", 26, 1 }, { "00000000011111", 0, 16 }, { "00000000011110", 0, 17 },
    { "00000000011101", 0, 18 }, { "00000000011100", 0, 19 }, { "00000000011011", 0, 20 },
    { "00000000011010", 0, 21 }, { "00000000011001", 0, 22 }, { "00000000011000", 0, 23 },
    { "00000000010111", 0, 24 }, { "00000000010110", 0, 25 }, { "00000000010101", 0, 26 },
    { "00000000010100", 0, 27 }, { "00000000010011", 0, 28 }, { "00000000010010", 0, 29 },
    { "00000000010001", 0, 30 }, { "00000000010000", 0, 31 }, { "000000000011000", 0, 32 },
    { "000000000010111", 0, 33 }, { "000000000010110", 0, 34 }, { "000000000010101", 0, 35 },
    { "000000000010100", 0, 36 }, { "000000000010011", 0, 37 }, { "000000000010010", 0, 38 },
    { "000000000010001", 0, 39 }, { "000000000010000", 0, 40 }, { "000000000011111", 1, 8 },
    { "000000000011110", 1, 9 }, { "000000000011101", 1, 10 }, { "000000000011100", 1, 11 },
    { "000000000011011", 1, 12 }, { "000000000011010", 1, 13 }, { "000000000011001", 1, 14 },
    { "0000000000010011", 1, 15 }, { "0000000000010010", 1, 16 }, { "0000000000010001", 1, 17 },
    { "0000000000010000", 1, 18 }, { "0000000000010100", 6, 3 }, { "0000000000011010", 11, 2 },
    { "0000000000011001", 12, 2 }, { "0000000000011000", 13, 2 }, { "0000000000010111", 14, 2 },
    { "0000000000010110", 15, 2 }, { "0000000000010101", 16, 2 }, { "0000000000011111", 27, 1 },
    { "0000000000011110", 28, 1 }, { "0000000000011101", 29, 1 }, { "0000000000011100", 30, 1 },
    { "0000000000011011", 31, 1 },
};

/* Lookup by (code length, code value), codes are at most 16 bits long.
 * Entries hold (run << 8 | level) + 1, so 0 means "no code". Built once.
 * Allocated on the heap: large static buffers would push the executable's
 * data past the 24-bit address window the game needs (see platform.c). */
static PC_HOST uint16_t (*acLookup)[1 << 16];
static PC_HOST int acReady;

static uint16_t* ac_slot(int len, unsigned value) { return &acLookup[len][value & 0xFFFF]; }

static void build_ac_table(void)
{
    size_t i;
    if (acReady) {
        return;
    }
    acLookup = calloc(17, sizeof *acLookup);
    if (acLookup == NULL) {
        pc_fatal("mdec: out of memory");
    }
    for (i = 0; i < sizeof acTable / sizeof acTable[0]; ++i) {
        const char* c = acTable[i].code;
        int len = (int)strlen(c);
        unsigned v = 0;
        int k;
        for (k = 0; k < len; ++k) {
            v = (v << 1) | (unsigned)(c[k] - '0');
        }
        *ac_slot(len, v) = (uint16_t)(((acTable[i].run << 8) | acTable[i].level) + 1);
    }
    acReady = 1;
}

/* ---- Bit reader: 16-bit little-endian words, most significant bit first -- */

typedef struct {
    const uint16_t* words;
    uint32_t count;  /* words available */
    uint32_t pos;    /* bit position */
    int overrun;
} BitReader;

static unsigned get_bit(BitReader* br)
{
    uint32_t w = br->pos >> 4;
    unsigned bit;
    if (w >= br->count) {
        br->overrun = 1;
        return 0;
    }
    bit = (br->words[w] >> (15 - (br->pos & 15))) & 1;
    ++br->pos;
    return bit;
}

static unsigned get_bits(BitReader* br, int n)
{
    unsigned v = 0;
    while (n-- > 0) {
        v = (v << 1) | get_bit(br);
    }
    return v;
}

/* Reads one AC code. Returns 0 on EOB, 1 with run/level, -1 on bad data. */
static int read_ac(BitReader* br, int* run, int* level)
{
    unsigned v = 0;
    int len;
    /* "10" is end of block. */
    if (((br->pos >> 4) < br->count) && get_bits(br, 2) == 2) {
        return 0;
    }
    br->pos -= 2;
    /* Escape "000001": 6-bit run, 10-bit signed level. */
    if (get_bits(br, 6) == 1) {
        *run = (int)get_bits(br, 6);
        *level = (int)get_bits(br, 10);
        if (*level & 0x200) {
            *level -= 0x400;
        }
        return br->overrun ? -1 : 1;
    }
    br->pos -= 6;
    for (len = 1; len <= 16; ++len) {
        uint16_t e;
        v = (v << 1) | get_bit(br);
        e = *ac_slot(len, v);
        if (e != 0) {
            --e;
            *run = e >> 8;
            *level = e & 0xFF;
            if (get_bit(br)) {
                *level = -*level;
            }
            return br->overrun ? -1 : 1;
        }
    }
    return -1;
}

/* DC size codes for version 3 frames (MPEG-1 luma/chroma DC size tables). */
static int read_dc_size(BitReader* br, int chroma)
{
    static const struct { const char* code; int size; } luma[] = {
        { "100", 0 }, { "00", 1 }, { "01", 2 }, { "101", 3 }, { "110", 4 },
        { "1110", 5 }, { "11110", 6 }, { "111110", 7 }, { "1111110", 8 },
    };
    static const struct { const char* code; int size; } chromaTab[] = {
        { "00", 0 }, { "01", 1 }, { "10", 2 }, { "110", 3 }, { "1110", 4 },
        { "11110", 5 }, { "111110", 6 }, { "1111110", 7 }, { "11111110", 8 },
    };
    char bits[9];
    int len, i;
    for (len = 1; len <= 8; ++len) {
        bits[len - 1] = (char)('0' + get_bit(br));
        bits[len] = '\0';
        for (i = 0; i < 9; ++i) {
            const char* c = chroma ? chromaTab[i].code : luma[i].code;
            if (strcmp(c, bits) == 0) {
                return chroma ? chromaTab[i].size : luma[i].size;
            }
        }
    }
    return -1;
}

/* ---- DecDCTvlc2: bitstream -> run-level codes ---------------------------- */

void DecDCTvlcBuild(u_short* table)
{
    (void)table; /* our decoder needs no game-side table */
    build_ac_table();
}

/* Frame header (8 bytes): code count (u16), 0x3800, quant scale, version. */
int DecDCTvlc2(u_long* bs, u_long* buf, DECDCTTAB table)
{
    const uint16_t* in = (const uint16_t*)bs;
    uint16_t* out = (uint16_t*)buf;
    uint32_t outLimit, outPos = 2; /* after the 32-bit header word */
    unsigned qscale, version, codeCount;
    int prevDc[3] = { 0, 0, 0 }; /* Cr, Cb, Y predictors (version 3) */
    BitReader br;
    int block = 0;

    (void)table;
    if (bs == NULL || buf == NULL) {
        return -1;
    }
    build_ac_table();
    codeCount = in[0];
    qscale = in[2] & 0x3F;
    version = in[3];
    if (in[1] != 0x3800 || version < 1 || version > 3) {
        pc_log("mdec: unsupported frame (magic %04X, version %u)", in[1], version);
        /* The game ignores the result and passes buf to DecDCTin: leave a
         * valid empty command there rather than stale or uninitialised data. */
        ((u_long*)buf)[0] = 0x3800ul << 16;
        return -1;
    }
    /* The header announces the decoded size; never write more than that. */
    outLimit = 2 + (uint32_t)codeCount * 2;
    if (outLimit > MAX_OUT_HALVES) {
        outLimit = MAX_OUT_HALVES;
    }
    /* Never read past the frame: its size is known from the stream ring.
     * Frames from elsewhere (none in this game) get a conservative bound. */
    br.words = in + 4;
    br.count = pc_stream_frame_bytes(bs) / 2;
    br.count = br.count > 4 ? br.count - 4 : (br.count == 0 ? 0x1000 : 0);
    br.pos = 0;
    br.overrun = 0;

    while (outPos + 2 < outLimit) {
        int component = block % 6 < 2 ? block % 6 : 2; /* Cr, Cb, then Y */
        int dc, run, level, r;
        if (version == 3) {
            int size = read_dc_size(&br, component < 2);
            int diff = 0;
            if (size < 0) {
                break;
            }
            if (size > 0) {
                diff = (int)get_bits(&br, size);
                if (!(diff & (1 << (size - 1)))) {
                    diff -= (1 << size) - 1;
                }
            }
            dc = prevDc[component] + diff * 4;
            prevDc[component] = dc;
        } else {
            dc = (int)get_bits(&br, 10);
            if (dc & 0x200) {
                dc -= 0x400;
            }
        }
        if (br.overrun) {
            break;
        }
        out[outPos++] = (uint16_t)((qscale << 10) | (dc & 0x3FF));
        while ((r = read_ac(&br, &run, &level)) == 1 && outPos + 1 < outLimit) {
            out[outPos++] = (uint16_t)(((run & 0x3F) << 10) | (level & 0x3FF));
        }
        if (r < 0) {
            break; /* corrupt data: stop at this block */
        }
        out[outPos++] = EOB_CODE;
        ++block;
    }
    while (outPos < outLimit) {
        out[outPos++] = EOB_CODE; /* pad like the hardware expects */
    }
    /* Header word: MDEC "decode" command (0x3800 << 16) | size in words. */
    ((u_long*)buf)[0] = (0x3800ul << 16) | ((outPos - 2) / 2);
    return 0;
}

/* ---- MDEC: dequantization, IDCT, colour conversion ----------------------- */

static const int zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* Default quantization matrix loaded by DecDCTReset (natural order). */
static const int quantTable[64] = {
    2, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37,
    19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

static double idctCos[8][8];
#define FRAME_RGB_BYTES (MAX_MACROBLOCKS * 16 * 16 * 3)
/* Decoded frame, macroblock order (heap). Not in save states: a state
 * loaded during a movie shows at most one undecoded frame. */
static PC_HOST uint8_t* frameRgb;

static void alloc_frame(void)
{
    if (frameRgb == NULL && (frameRgb = calloc(1, FRAME_RGB_BYTES)) == NULL) {
        pc_fatal("mdec: out of memory");
    }
}
static uint32_t frameBytes;
static uint32_t frameReadPos;
static void (*outCallback)(void);
static int outPending;
static int dispatching;

void DecDCTReset(int mode)
{
    int x, u;
    (void)mode;
    for (x = 0; x < 8; ++x) {
        for (u = 0; u < 8; ++u) {
            idctCos[x][u] = (u == 0 ? sqrt(0.125) : 0.5) * cos((2 * x + 1) * u * M_PI / 16.0);
        }
    }
    alloc_frame();
    frameBytes = frameReadPos = 0;
    outPending = 0;
}

/* Decodes one block's codes into 8x8 samples. Returns the next code index,
 * or -1 if the data ran out. */
static int decode_block(const uint16_t* codes, int count, int i, double out[64])
{
    double coef[64];
    int k, q, x, y;
    memset(coef, 0, sizeof coef);
    if (i >= count) {
        return -1;
    }
    /* Padding EOBs between blocks are skipped. */
    while (i < count && codes[i] == EOB_CODE) {
        ++i;
    }
    if (i >= count) {
        return -1;
    }
    q = codes[i] >> 10;
    {
        int dc = codes[i] & 0x3FF;
        if (dc & 0x200) dc -= 0x400;
        coef[0] = dc * quantTable[0];
    }
    ++i;
    k = 0;
    while (i < count && codes[i] != EOB_CODE) {
        int run = codes[i] >> 10;
        int level = codes[i] & 0x3FF;
        if (level & 0x200) level -= 0x400;
        k += run + 1;
        ++i;
        if (k > 63) {
            break; /* malformed: ignore the rest of the block */
        }
        {
            int pos = zigzag[k];
            int v = (level * quantTable[pos] * q + 4) / 8;
            coef[pos] = v < -1024 ? -1024 : v > 1023 ? 1023 : v;
        }
    }
    if (i < count) {
        ++i; /* the EOB */
    }
    if (pc_gpu_skip_pixels) {
        return i; /* fast mode: the picture is not needed, only the length */
    }
    for (y = 0; y < 8; ++y) {
        for (x = 0; x < 8; ++x) {
            double s = 0;
            int u, v;
            for (v = 0; v < 8; ++v) {
                for (u = 0; u < 8; ++u) {
                    s += idctCos[x][u] * idctCos[y][v] * coef[v * 8 + u];
                }
            }
            out[y * 8 + x] = s;
        }
    }
    return i;
}

static uint8_t clamp8(double v)
{
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5));
}

void DecDCTin(u_long* buf, int mode)
{
    const uint16_t* codes;
    int count, i = 0, mb;
    if (buf == NULL) {
        return;
    }
    alloc_frame(); /* normally done by DecDCTReset; not after a state load */
    (void)mode; /* bit 0: 24-bit output, the only mode the game uses */
    count = (int)((buf[0] & 0xFFFF) * 2);
    codes = (const uint16_t*)(buf + 1);
    frameBytes = frameReadPos = 0;
    for (mb = 0; mb < MAX_MACROBLOCKS; ++mb) {
        double cr[64], cb[64], ys[4][64];
        uint8_t* o = frameRgb + (size_t)mb * 16 * 16 * 3;
        int b, x, y;
        if ((i = decode_block(codes, count, i, cr)) < 0) break;
        if ((i = decode_block(codes, count, i, cb)) < 0) break;
        for (b = 0; b < 4; ++b) {
            if ((i = decode_block(codes, count, i, ys[b])) < 0) break;
        }
        if (i < 0) break;
        for (y = 0; y < 16 && !pc_gpu_skip_pixels; ++y) {
            for (x = 0; x < 16; ++x) {
                const double* yb = ys[(y >= 8) * 2 + (x >= 8)];
                double Y = yb[(y & 7) * 8 + (x & 7)] + 128.0;
                double Cr = cr[(y / 2) * 8 + x / 2];
                double Cb = cb[(y / 2) * 8 + x / 2];
                uint8_t* p = o + (y * 16 + x) * 3;
                p[0] = clamp8(Y + 1.402 * Cr);
                p[1] = clamp8(Y - 0.3437 * Cb - 0.7143 * Cr);
                p[2] = clamp8(Y + 1.772 * Cb);
            }
        }
        frameBytes += 16 * 16 * 3;
    }
}

int DecDCToutCallback(void (*func)())
{
    void (*old)(void) = outCallback;
    outCallback = (void (*)(void))func;
    return (int)(intptr_t)old;
}

/* Copies `size` 32-bit words of output. 24-bit output is streamed in
 * macroblock column order: each macroblock is 16 rows of 48 bytes, so a
 * column of N macroblocks is exactly the 16-pixel-wide strip the game
 * uploads. (15-bit output is not used by the game.)
 *
 * Completion callbacks are delivered one after another through a small
 * trampoline instead of recursively: the game's callback requests the next
 * transfer before uploading the current buffer, which relies on the PS1
 * delivering the next interrupt only after the callback returns. */
void DecDCTout(u_long* buf, int size)
{
    uint32_t bytes;
    if (buf == NULL || size <= 0) {
        return;
    }
    bytes = (uint32_t)size * 4;
    if (frameReadPos < frameBytes) {
        uint32_t n;
        alloc_frame();
        n = frameBytes - frameReadPos < bytes ? frameBytes - frameReadPos : bytes;
        memcpy(buf, frameRgb + frameReadPos, n);
        if (n < bytes) {
            memset((u_char*)buf + n, 0, bytes - n);
        }
        frameReadPos += n;
    } else {
        memset(buf, 0, bytes);
    }
    outPending = 1;
    if (dispatching) {
        return; /* the running dispatcher will deliver it */
    }
    dispatching = 1;
    while (outPending) {
        outPending = 0;
        if (outCallback != NULL) {
            outCallback();
        }
    }
    dispatching = 0;
}
