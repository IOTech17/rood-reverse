/* --clean-movies. The movies are compressed as MPEG-1 pictures are: 8x8
 * blocks, colours at half the resolution, 320x224 in all. Enlarged as it is,
 * the picture shows its pixels twice as large in colour, the edges of the
 * blocks and ripples round every outline. Here, for each picture:
 *  1. the small steps at block edges between two flat sides are spread out;
 *  2. each pixel is averaged with its neighbours of nearly the same value:
 *     the ripples go, outlines stay;
 *  3. colours and brightness are enlarged on smooth curves, the brightness
 *     sharpened a little and smoothed along the outlines, never beyond the
 *     darkest and lightest pixel around.
 * All from the picture shown, so that it does not matter who draws it. */
#include "pc_movie.h"
#include "pc_platform.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

int pc_movie_on;

enum { JOBS = 4, PAD = 4 }; /* threads; source rows or columns beyond the edge */

typedef struct {
    int w, h;
    float *at, *tmp; /* (w + 2 PAD) x (h + 2 PAD) */
} Plane;

typedef struct {
    Plane y, cb, cr;    /* cleaned */
    Plane sharp, lo, hi;
    Plane xx, yy, xy;   /* which way the outlines run */
    uint8_t* out;
    int w, h, k, size;
} Movie;

static PC_HOST Movie* m;

static int stride(const Plane* p) { return p->w + 2 * PAD; }
static float* row(const Plane* p, float* of, int y) { return of + (y + PAD) * stride(p) + PAD; }

static int plane(Plane* p, int w, int h)
{
    size_t n = (size_t)(w + 2 * PAD) * (h + 2 * PAD);
    free(p->at);
    free(p->tmp);
    p->w = w;
    p->h = h;
    p->at = calloc(n, sizeof(float));
    p->tmp = calloc(n, sizeof(float));
    return p->at != NULL && p->tmp != NULL;
}

/* The edge pixels repeated outwards. */
static void pad(const Plane* p, float* of)
{
    int x, y;
    for (y = 0; y < p->h; ++y) {
        float* r = row(p, of, y);
        for (x = 1; x <= PAD; ++x) {
            r[-x] = r[0];
            r[p->w - 1 + x] = r[p->w - 1];
        }
    }
    for (y = 1; y <= PAD; ++y) {
        memcpy(row(p, of, -y) - PAD, row(p, of, 0) - PAD, stride(p) * sizeof(float));
        memcpy(row(p, of, p->h - 1 + y) - PAD, row(p, of, p->h - 1) - PAD, stride(p) * sizeof(float));
    }
}

static float limit(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The block edge between a[-step] and a[0]. */
static void soften(float* a, int step, float strength)
{
    float jump = a[0] - a[-step];
    float left = fabsf(a[-step] - a[-3 * step]), right = fabsf(a[0] - a[2 * step]);
    float busy = left > right ? left : right;
    float g = limit(1.5f - fabsf(jump) / strength, 0, 1) * limit(1.5f - busy / (fabsf(jump) + 2), 0, 1);
    for (int i = 0; i < 3; ++i) {
        float part = jump * g * (2.5f - (float)i) / 6;
        a[-(i + 1) * step] += part;
        a[i * step] -= part;
    }
}

static void blocks(Plane* p, float strength)
{
    int x, y;
    for (y = 0; y < p->h; ++y) {
        for (x = 8; x < p->w; x += 8) {
            soften(row(p, p->at, y) + x, 1, strength);
        }
    }
    for (y = 8; y < p->h; y += 8) {
        for (x = 0; x < p->w; ++x) {
            soften(row(p, p->at, y) + x, stride(p), strength);
        }
    }
    pad(p, p->at);
}

/* Rows y0..y1-1 of p->tmp: step 2. like: how near a value must be. */
static void ripples(Plane* p, float like, int y0, int y1)
{
    static const float near[3][3] = { { 1, 0.7165f, 0.2636f }, { 0.7165f, 0.5134f, 0.1889f }, { 0.2636f, 0.1889f, 0.0695f } };
    float scale = 1 / (like * like);
    for (int y = y0; y < y1; ++y) {
        const float* r = row(p, p->at, y);
        float* o = row(p, p->tmp, y);
        for (int x = 0; x < p->w; ++x) {
            float sum = 0, all = 0;
            for (int j = -2; j <= 2; ++j) {
                const float* q = r + x + j * stride(p);
                for (int i = -2; i <= 2; ++i) {
                    float d = q[i] - r[x], t = 1 + d * d * scale * 0.5f;
                    float k = near[abs(j)][abs(i)] / (t * t * t); /* about exp(-d*d/like/like*1.3) */
                    sum += q[i] * k;
                    all += k;
                }
            }
            o[x] = sum / all;
        }
    }
}

/* What step 3 needs at the picture's own resolution. */
static void outlines(int y0, int y1)
{
    int s = stride(&m->y);
    for (int y = y0; y < y1; ++y) {
        const float* r = row(&m->y, m->y.at, y);
        float *sharp = row(&m->sharp, m->sharp.at, y), *lo = row(&m->lo, m->lo.at, y), *hi = row(&m->hi, m->hi.at, y);
        float *xx = row(&m->xx, m->xx.at, y), *yy = row(&m->yy, m->yy.at, y), *xy = row(&m->xy, m->xy.at, y);
        for (int x = 0; x < m->w; ++x) {
            const float* c = r + x;
            float mean = (4 * c[0] + 2 * (c[-1] + c[1] + c[-s] + c[s]) + c[-s - 1] + c[-s + 1] + c[s - 1] + c[s + 1]) / 16;
            float a = c[0], b = c[0], sxx = 0, syy = 0, sxy = 0;
            for (int j = -1; j <= 1; ++j) {
                for (int i = -1; i <= 1; ++i) {
                    const float* q = c + j * s + i;
                    float gx = (q[1] - q[-1]) * 2 + q[1 - s] - q[-1 - s] + q[1 + s] - q[-1 + s];
                    float gy = (q[s] - q[-s]) * 2 + q[s - 1] - q[-s - 1] + q[s + 1] - q[-s + 1];
                    float k = (float)((2 - abs(i)) * (2 - abs(j))) / 1024;
                    a = a < *q ? a : *q;
                    b = b > *q ? b : *q;
                    sxx += gx * gx * k;
                    syy += gy * gy * k;
                    sxy += gx * gy * k;
                }
            }
            sharp[x] = c[0] + 0.8f * (c[0] - mean);
            lo[x] = a - 3;
            hi[x] = b + 3;
            xx[x] = sxx;
            yy[x] = syy;
            xy[x] = sxy;
        }
    }
}

/* A smooth curve through four samples (Mitchell and Netravali's), t beyond
 * the second. soft: B-spline to Catmull-Rom, as they put it. */
static void curve(float t, float b, float c, float k[4])
{
    for (int i = 0; i < 4; ++i) {
        float x = fabsf(t - (float)(i - 1));
        k[i] = x < 1 ? ((12 - 9 * b - 6 * c) * x * x * x + (-18 + 12 * b + 6 * c) * x * x + 6 - 2 * b) / 6
            : x < 2 ? ((-b - 6 * c) * x * x * x + (6 * b + 30 * c) * x * x + (-12 * b - 48 * c) * x + 8 * b + 24 * c) / 6
                    : 0;
    }
}

/* Row Y of p enlarged n times, w values from value x0 on. */
static void enlarge(const Plane* p, int n, int Y, int x0, int w, int linear, float* out, float* line)
{
    float at = ((float)Y + 0.5f) / (float)n - 0.5f, k[4];
    int y = (int)floorf(at), x, i;
    const float *a, *b, *c, *d;
    if (linear) {
        k[0] = k[3] = 0;
        k[2] = at - (float)y;
        k[1] = 1 - k[2];
    } else {
        curve(at - (float)y, 1 / 3.f, 1 / 3.f, k);
    }
    y = y < -2 ? -2 : y > p->h ? p->h : y;
    a = row(p, p->at, y - 1) - PAD;
    b = a + stride(p);
    c = b + stride(p);
    d = y + 2 < p->h + PAD ? c + stride(p) : c;
    for (x = 0; x < stride(p); ++x) {
        line[x] = a[x] * k[0] + b[x] * k[1] + c[x] * k[2] + d[x] * k[3];
    }
    for (i = 0; i < n; ++i) { /* every n-th value has the same weights */
        float t = ((float)i + 0.5f) / (float)n - 0.5f;
        int base = (int)floorf(t), first = ((i - x0) % n + n) % n;
        if (linear) {
            k[2] = t - (float)base;
            k[1] = 1 - k[2];
        } else {
            curve(t - (float)base, 1 / 3.f, 1 / 3.f, k);
        }
        const float* s = line + PAD + base + (first + x0 - i) / n;
        for (x = first; x < w; x += n, ++s) {
            out[x] = linear ? s[0] * k[1] + s[1] * k[2] : s[-1] * k[0] + s[0] * k[1] + s[1] * k[2] + s[2] * k[3];
        }
    }
}

static int clean_band(void* arg) /* steps 1 and 2 */
{
    int i = (int)(intptr_t)arg;
    ripples(&m->y, 9, m->h * i / JOBS, m->h * (i + 1) / JOBS);
    ripples(&m->cb, 6, m->cb.h * i / JOBS, m->cb.h * (i + 1) / JOBS);
    ripples(&m->cr, 6, m->cr.h * i / JOBS, m->cr.h * (i + 1) / JOBS);
    return 0;
}

static int outline_band(void* arg)
{
    int i = (int)(intptr_t)arg;
    outlines(m->h * i / JOBS, m->h * (i + 1) / JOBS);
    return 0;
}

static int enlarge_band(void* arg) /* step 3 */
{
    int job = (int)(intptr_t)arg, k = m->k, W = m->w * k, H = m->h * k;
    int y0 = H * job / JOBS, y1 = H * (job + 1) / JOBS, reach = 2 * k, full = W + 2 * reach;
    int rows = 2 * reach + 1, x, y, i;
    /* `rows` rows of the enlarged brightness in a ring, then single rows. */
    float* ring = malloc(((size_t)rows + 7) * full * sizeof(float));
    float *lo = ring + (size_t)rows * full, *hi = lo + full, *xx = hi + full, *yy = xx + full, *xy = yy + full;
    float *cb = xy + full, *cr = cb + full;
    float* line = malloc((m->w + 2 * PAD) * sizeof(float));
    if (ring == NULL || line == NULL) {
        free(ring);
        free(line);
        return 1;
    }
    for (y = y0 - reach; y < y0 + reach; ++y) {
        enlarge(&m->sharp, k, y, -reach, full, 0, ring + (size_t)((y + rows) % rows) * full, line);
    }
    for (y = y0; y < y1; ++y) {
        uint8_t* o = m->out + (size_t)y * W * 3;
        const float* here = ring + (size_t)(y % rows) * full + reach;
        uint32_t noise = (uint32_t)y * 2654435761u;
        enlarge(&m->sharp, k, y + reach, -reach, full, 0, ring + (size_t)((y + reach) % rows) * full, line);
        enlarge(&m->lo, k, y, 0, W, 1, lo, line);
        enlarge(&m->hi, k, y, 0, W, 1, hi, line);
        enlarge(&m->xx, k, y, 0, W, 1, xx, line);
        enlarge(&m->yy, k, y, 0, W, 1, yy, line);
        enlarge(&m->xy, k, y, 0, W, 1, xy, line);
        enlarge(&m->cb, 2 * k, y, 0, W, 0, cb, line);
        enlarge(&m->cr, 2 * k, y, 0, W, 0, cr, line);
        for (x = 0; x < W; ++x) {
            float dif = xx[x] - yy[x], d = sqrtf(dif * dif + 4 * xy[x] * xy[x]), v = here[x];
            float clear = d / (xx[x] + yy[x] + 4); /* 1: a straight outline, 0: none */
            if (clear > 0.3f) {
                /* along the outline: across the steepest way */
                float c2 = dif / d, ux = -sqrtf(limit((1 - c2) / 2, 0, 1)), uy = sqrtf(limit((1 + c2) / 2, 0, 1));
                static const float weight[3] = { 0.846f, 0.513f, 0.223f };
                float sum = v, all = 1;
                if (xy[x] < 0) {
                    ux = -ux;
                }
                for (i = 0; i < 6; ++i) {
                    float t = (float)(i / 2 + 1) * (i & 1 ? -1.f : 1.f) * (float)k / 3;
                    float px = (float)x + ux * t, py = (float)y + uy * t;
                    int ix = (int)floorf(px), iy = (int)floorf(py);
                    float fx = px - (float)ix, fy = py - (float)iy;
                    const float* a = ring + (size_t)((iy + rows) % rows) * full + reach + ix;
                    const float* b = ring + (size_t)((iy + 1 + rows) % rows) * full + reach + ix;
                    sum += ((a[0] * (1 - fx) + a[1] * fx) * (1 - fy) + (b[0] * (1 - fx) + b[1] * fx) * fy) * weight[i / 2];
                    all += weight[i / 2];
                }
                v += (sum / all - v) * clear * clear;
            }
            v = limit(v, lo[x], hi[x]);
            noise = noise * 1664525u + 1013904223u; /* no bands where 8 bits are too few */
            v += (float)(noise >> 24) / 256;
            o[x * 3] = (uint8_t)limit(v + 1.402f * cr[x], 0, 255);
            o[x * 3 + 1] = (uint8_t)limit(v - 0.3437f * cb[x] - 0.7143f * cr[x], 0, 255);
            o[x * 3 + 2] = (uint8_t)limit(v + 1.772f * cb[x], 0, 255);
        }
    }
    free(ring);
    free(line);
    return 0;
}

static int all_bands(int (*band)(void*))
{
    SDL_Thread* t[JOBS];
    int i, failed = 0, r;
    for (i = 1; i < JOBS; ++i) {
        t[i] = SDL_CreateThread(band, "movie", (void*)(intptr_t)i);
        if (t[i] == NULL) {
            failed |= band((void*)(intptr_t)i);
        }
    }
    failed |= band((void*)0);
    for (i = 1; i < JOBS; ++i) {
        r = 0;
        if (t[i] != NULL) {
            SDL_WaitThread(t[i], &r);
        }
        failed |= r;
    }
    return !failed;
}

static void swap(Plane* p)
{
    float* a = p->at;
    p->at = p->tmp;
    p->tmp = a;
    pad(p, p->at);
}

const uint8_t* pc_movie_clean(const uint8_t* rgb, int w, int h, int k)
{
    int x, y, size = w * k * h * k * 3;
    if (m == NULL && (m = calloc(1, sizeof *m)) == NULL) {
        return NULL;
    }
    w &= ~1;
    h &= ~1;
    if (m->w != w || m->h != h) {
        m->w = m->h = 0;
        if (!plane(&m->y, w, h) || !plane(&m->cb, w / 2, h / 2) || !plane(&m->cr, w / 2, h / 2) || !plane(&m->sharp, w, h)
            || !plane(&m->lo, w, h) || !plane(&m->hi, w, h) || !plane(&m->xx, w, h) || !plane(&m->yy, w, h) || !plane(&m->xy, w, h)) {
            return NULL;
        }
        m->w = w;
        m->h = h;
    }
    if (size > m->size) {
        free(m->out);
        m->size = 0;
        if ((m->out = malloc((size_t)size)) == NULL) {
            return NULL;
        }
        m->size = size;
    }
    m->k = k;
    for (y = 0; y < h; ++y) {
        const uint8_t* s = rgb + (size_t)y * w * 3;
        float *l = row(&m->y, m->y.at, y), *cb = row(&m->cb, m->cb.at, y / 2), *cr = row(&m->cr, m->cr.at, y / 2);
        for (x = 0; x < w; ++x, s += 3) {
            float v = 0.299f * s[0] + 0.587f * s[1] + 0.114f * s[2];
            if (((x | y) & 1) == 0) {
                cb[x / 2] = cr[x / 2] = 0;
            }
            l[x] = v;
            cb[x / 2] += (s[2] - v) / (1.772f * 4);
            cr[x / 2] += (s[0] - v) / (1.402f * 4);
        }
    }
    pad(&m->y, m->y.at);
    pad(&m->cb, m->cb.at);
    pad(&m->cr, m->cr.at);
    blocks(&m->y, 14);
    blocks(&m->cb, 10);
    blocks(&m->cr, 10);
    all_bands(clean_band);
    swap(&m->y);
    swap(&m->cb);
    swap(&m->cr);
    all_bands(outline_band);
    pad(&m->sharp, m->sharp.at);
    pad(&m->lo, m->lo.at);
    pad(&m->hi, m->hi.at);
    pad(&m->xx, m->xx.at);
    pad(&m->yy, m->yy.at);
    pad(&m->xy, m->xy.at);
    return all_bands(enlarge_band) ? m->out : NULL;
}
