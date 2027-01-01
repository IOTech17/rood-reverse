/* --in-between: see pc_between.h. All of it is the host's: the game and its
 * save states know nothing of it. */
#include "pc_between.h"
#include "pc_platform.h"

#include "psx_types.h"
#include <libgte.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

PC_HOST int pc_between_on;

extern float pc_steady_shift[3], pc_steady_bend[3][3], pc_steady_turn[3][3], pc_steady_move[3];

typedef struct {
    float m[3][4];
} Mat;

/* A matrix by its address; placed twice in a picture (a model and its bright
 * edge), its second place is another one. */
typedef struct {
    uint32_t at;
    int nth;
    long picture, lastPicture;
    Mat now, last;
    float h, lastH;
} Entry;
#define ENTRIES 16384

/* What moves as one: a body, an object. moved, turned: the most of its
 * matrices in the world, in the picture. */
typedef struct {
    uint32_t at;
    struct {
        long picture;
        float moved, turned;
    } step[4];
} Group;
#define GROUPS 4096 /* 0: none; the pictures' low bits above */

typedef struct {
    long picture;
    Mat m, inverse;
    float moved, turned;
    int cut;
} View;

/* Commands without records, by what they are drawn with. */
typedef struct {
    int x[4], y[4], next;
} Place;
typedef struct {
    uint32_t key;
    long picture;            /* of count, first, last */
    int count, first, last, wasCount, was;
    int replaced; /* one of them is another one now: none has a place halfway */
} Key;
#define PLACES 16384
#define KEYS 32768
#define PARTS 260
#define BY_KEY 0x80000000u
#define BY_PART 0x40000000u

typedef struct {
    uint32_t sxy;
    long picture;
    PcBetween at;
} Point;
#define POINTS 8192

static PC_HOST struct Tables {
    Entry entries[ENTRIES];
    Group groups[GROUPS];
    Point points[POINTS];
    Place places[2][PLACES];
    Key keys[KEYS];
    int shifts[PARTS][32][3], shiftCount[PARTS];
}* t;

static PC_HOST long picture = 4, drawn;  /* being projected; that of the commands drawn now */
static PC_HOST View views[4];
static PC_HOST uint32_t used, group, groupFixed; /* group: a slot */
static PC_HOST Entry* entry;
static PC_HOST int dirty, keysNow, placeCount, around; /* around: points, with an effect's matrix */
static PC_HOST int32_t lastRegs[11];

static int tables(void)
{
    return pc_between_on && (t != NULL || (t = calloc(1, sizeof *t)) != NULL);
}

static View* view_of(long p) { return &views[p & 3]; }

/* The slot of what moves as one: its own, else one not in use since the
 * picture before; 0 when there is none near. */
static uint32_t slot_of(uint32_t at)
{
    uint32_t first = (at / 4 * 2654435761u) >> 20, free = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        uint32_t s = (first + i) & (GROUPS - 1);
        const Group* g = &t->groups[s];
        if (s != 0 && g->at == at) {
            return s;
        }
        if (s != 0 && free == 0 && g->step[picture & 3].picture != picture && g->step[(picture - 1) & 3].picture != picture - 1) {
            free = s;
        }
    }
    return free;
}

void pc_between_use(const void* m)
{
    used = (uint32_t)(uintptr_t)m;
    around = 0;
    dirty = 1;
}

void pc_between_effect(const void* m)
{
    uint32_t at = (uint32_t)(uintptr_t)m;
    at = at - 0x80000000u < 0x200000u ? at : 0; /* allocated by the game */
    if (at != used) {
        used = at;
        dirty = 1;
    }
    around = at != 0;
}

void pc_between_group(const void* bones) { groupFixed = (uint32_t)(uintptr_t)bones; }

void pc_between_forget(void)
{
    picture += 8;
    drawn = 0;
}

/* to world: inverse view * m */
static void world(const View* v, const Mat* m, Mat* out)
{
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            out->m[r][c] = v->inverse.m[r][0] * m->m[0][c] + v->inverse.m[r][1] * m->m[1][c]
                         + v->inverse.m[r][2] * m->m[2][c] + (c == 3 ? v->inverse.m[r][3] : 0.0f);
        }
    }
}

/* The angle between two placements, in degrees, whatever their sizes. */
static float turned(const Mat* a, const Mat* b)
{
    double most = 0;
    for (int c = 0; c < 3; ++c) {
        double dot = 0, la = 0, lb = 0, cosine;
        for (int r = 0; r < 3; ++r) {
            dot += (double)a->m[r][c] * b->m[r][c];
            la += (double)a->m[r][c] * a->m[r][c];
            lb += (double)b->m[r][c] * b->m[r][c];
        }
        cosine = la > 0 && lb > 0 ? dot / sqrt(la * lb) : 1.0;
        cosine = acos(cosine > 1.0 ? 1.0 : cosine < -1.0 ? -1.0 : cosine) * 57.29577951;
        most = cosine > most ? cosine : most;
    }
    return (float)most;
}

static float moved(const Mat* a, const Mat* b)
{
    return sqrtf((a->m[0][3] - b->m[0][3]) * (a->m[0][3] - b->m[0][3]) + (a->m[1][3] - b->m[1][3]) * (a->m[1][3] - b->m[1][3])
        + (a->m[2][3] - b->m[2][3]) * (a->m[2][3] - b->m[2][3]));
}

/* A jump, not a movement: far, and much more than in the picture before. */
static int jump(float now, float before, float always, float atOnce)
{
    return now > always || (now > atOnce && now > 4.0f * before);
}

/* Going on as before: a fast pan, a spin. */
static int goes_on(float now, float before, float slack)
{
    return now <= before * 2.0f + slack && before <= now * 2.0f + slack;
}

static int camera_cut(const View* v, const View* was)
{
    if (v->turned <= 25.0f && was->turned < 45.0f && was->moved < 1500.0f && goes_on(v->turned, was->turned, 1.0f) && goes_on(v->moved, was->moved, 10.0f)) {
        return 0;
    }
    if (was->cut) { /* how fast it is now is not known: a second cut? */
        return v->turned > 6.0f || v->moved > 150.0f;
    }
    return jump(v->turned, was->turned, 25.0f, 2.5f) || jump(v->moved, was->moved, 1500.0f, 40.0f);
}

void pc_between_view(const void* matrix)
{
    const MATRIX* m = matrix;
    View* v = view_of(picture);
    const View* was = view_of(picture - 1);
    double det = 0;
    if (!tables()) {
        return;
    }
    memset(v, 0, sizeof *v);
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            for (int k = 0; k < 3; ++k) {
                v->m.m[r][c] += pc_steady_turn[r][k] * (c < 3 ? (float)m->m[k][c] / 4096.0f : (float)m->t[k]);
            }
        }
        v->m.m[r][3] += pc_steady_move[r];
    }
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            int a = (j + 1) % 3, b = (j + 2) % 3, d = (i + 1) % 3, e = (i + 2) % 3;
            v->inverse.m[i][j] = v->m.m[a][d] * v->m.m[b][e] - v->m.m[a][e] * v->m.m[b][d];
        }
        det += v->inverse.m[i][0] * v->m.m[0][i];
    }
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            v->inverse.m[i][j] = (float)(v->inverse.m[i][j] / det);
            v->inverse.m[i][3] -= v->inverse.m[i][j] * v->m.m[j][3];
        }
    }
    v->picture = det != 0 ? picture : 0;
    dirty = 1;
    if (was->picture != picture - 1) {
        v->cut = 1;
        return;
    }
    v->moved = moved(&v->inverse, &was->inverse);
    v->turned = turned(&v->m, &was->m);
    v->cut = camera_cut(v, was);
}

/* The entry of the matrix in use, moved on to this picture. */
static void place(const int32_t* reg, float h)
{
    Mat now;
    const View *v = view_of(picture), *was = view_of(picture - 1);
    uint32_t key = used;
    entry = NULL;
    if (around) {
        const MATRIX* m = (const MATRIX*)(uintptr_t)used;
        if (memcmp(reg, m->m, sizeof m->m) != 0 || memcmp(reg + 5, m->t, 3 * sizeof *reg) != 0) {
            key = 0; /* another one since */
        }
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            now.m[r][c] = c == 3 ? pc_steady_move[r] : 0;
            for (int k = 0; k < 3; ++k) {
                int i = k * 3 + c; /* R11R12, R13R21, ... */
                now.m[r][c] += pc_steady_turn[r][k]
                             * (c == 3 ? (float)reg[5 + k] + pc_steady_shift[k]
                                       : (float)(int16_t)((uint32_t)reg[i / 2] >> (i % 2 * 16)) / 4096.0f + pc_steady_bend[k][c]);
            }
        }
    }
    if (key == 0) { /* the world itself, or not known */
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                if (fabsf(now.m[r][c] - v->m.m[r][c]) > (c < 3 ? 0.001f : 1.5f)) {
                    return;
                }
            }
        }
        key = 4;
    }
    for (int nth = 0; nth < 8; ++nth) {
        Entry* e = &t->entries[((key / 4 * 2654435761u) >> 18) + nth & (ENTRIES - 1)];
        if (e->at != key || e->nth != nth) {
            if (e->picture >= picture - 1 && e->at != 0) {
                return; /* another's place: not known */
            }
            memset(e, 0, sizeof *e);
            e->at = key;
            e->nth = nth;
        }
        if (e->picture == picture) {
            if (memcmp(&e->now, &now, sizeof now) == 0) {
                entry = e;
                break;
            }
            continue;
        }
        e->last = e->now;
        e->lastH = e->h;
        e->lastPicture = e->picture;
        e->now = now;
        e->h = h;
        e->picture = picture;
        entry = e;
        break;
    }
    if (entry == NULL) {
        return;
    }
    group = slot_of(groupFixed != 0 ? groupFixed : key);
    if (group == 0) {
        entry = NULL;
        return;
    }
    Group* g = &t->groups[group];
    if (g->at != (groupFixed != 0 ? groupFixed : key)) {
        memset(g, 0, sizeof *g);
        g->at = groupFixed != 0 ? groupFixed : key;
    }
    if (g->step[picture & 3].picture != picture) {
        g->step[picture & 3].picture = picture;
        g->step[picture & 3].moved = g->step[picture & 3].turned = 0;
    }
    if (entry->lastPicture != picture - 1) { /* new: as if it had stood there */
        Mat there;
        if (v->picture != picture || was->picture != picture - 1) {
            entry = NULL;
            return;
        }
        world(v, &entry->now, &there);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                entry->last.m[r][c] = was->m.m[r][0] * there.m[0][c] + was->m.m[r][1] * there.m[1][c]
                                    + was->m.m[r][2] * there.m[2][c] + (c == 3 ? was->m.m[r][3] : 0.0f);
            }
        }
        entry->lastH = h;
        return;
    }
    if (v->picture == picture && was->picture == picture - 1) {
        Mat a, b;
        float m;
        world(v, &entry->now, &a);
        world(was, &entry->last, &b);
        m = moved(&a, &b);
        g->step[picture & 3].moved = m > g->step[picture & 3].moved ? m : g->step[picture & 3].moved;
        m = turned(&a, &b);
        g->step[picture & 3].turned = m > g->step[picture & 3].turned ? m : g->step[picture & 3].turned;
    }
}

/* QA (VS_BETWEEN_CHECK): see the end of the file. */
static void check_point(const Entry* e, const double v[3], double ofx, double ofy, double wide, uint32_t from);
static PC_HOST int checking = -1;

static void project(const float (*m)[4], const double v[3], double h, double wide, double ofx, double ofy, PcBetween* o)
{
    double at[3], q;
    for (int r = 0; r < 3; ++r) {
        at[r] = m[r][0] * v[0] + m[r][1] * v[1] + m[r][2] * v[2] + m[r][3];
    }
    q = at[2] * 2.0 > h ? h / at[2] : 131071.0 / 65536.0;
    o->q = (float)q;
    o->y = (float)(at[1] * q + ofy);
    o->x = (float)(at[0] * q * wide + ofx);
}

void pc_between_point(const int32_t* rotation, const int32_t* screen, int h, double zoom, double wide, const int32_t in[3],
    uint32_t sxy, PcBetween* out)
{
    double v[3] = { in[0], in[1], in[2] };
    float m[3][4];
    out->from = 0;
    if (!tables()) {
        return;
    }
    if (dirty || memcmp(rotation, lastRegs, 8 * 4) != 0) {
        memcpy(lastRegs, rotation, 8 * 4);
        dirty = 0;
        place(rotation, (float)zoom);
    }
    (void)h;
    if (entry == NULL) {
        return;
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            m[r][c] = (entry->now.m[r][c] + entry->last.m[r][c]) * 0.5f;
        }
    }
    project(m, v, (entry->h + entry->lastH) * 0.5, wide, screen[0] / 65536.0, screen[1] / 65536.0, out);
    out->from = group | (uint32_t)(picture & 3) << 12;
    if (checking > 0) {
        check_point(entry, v, screen[0] / 65536.0, screen[1] / 65536.0, wide, out->from);
    }
    if (used == 0 || around) { /* something built around points: its packets have no records */
        pc_between_point_at(sxy, out);
    }
}

void pc_between_point_at(uint32_t sxy, const PcBetween* at)
{
    Point* p;
    if (!tables()) {
        return;
    }
    p = &t->points[(sxy * 2654435761u) >> 19];
    p->sxy = sxy;
    p->picture = picture;
    p->at = *at;
}

/* What a HUD part moved by: nearly all of it, and not far; else it is a new one. */
static int part_shift(int part, int axis)
{
    const int(*shift)[3] = t->shifts[part];
    int best = 0, all = 0, n = t->shiftCount[part];
    for (int i = 0; i < n; ++i) {
        all += shift[i][2];
        best = shift[i][2] > shift[best][2] ? i : best;
    }
    return n > 0 && shift[best][2] * 5 >= all * 4 && abs(shift[best][0]) <= 16 && abs(shift[best][1]) <= 16 ? shift[best][axis] : 0;
}

int pc_between_use_corner(uint32_t from, float* dx, float* dy)
{
    *dx = *dy = 0;
    if (from == 0) {
        return 0;
    }
    if (from & PC_BETWEEN_ALWAYS) {
        return 1;
    }
    if (from & BY_PART) {
        int part = (int)(from & 0xFFF);
        *dx = (float)part_shift(part, 0) * -0.5f;
        *dy = (float)part_shift(part, 1) * -0.5f;
        return 1;
    }
    if (from & BY_KEY) {
        const Key* k = &t->keys[from & (KEYS - 1)];
        return k->count == k->wasCount && !k->replaced;
    }
    const Group* g = &t->groups[from & 0xFFF];
    int p = (int)(from >> 12) & 3, before = (p + 3) & 3;
    float lastMoved = 0, lastTurned = 0;
    if (g->step[before].picture == g->step[p].picture - 1) {
        lastMoved = g->step[before].moved;
        lastTurned = g->step[before].turned;
    }
    return !jump(g->step[p].moved, lastMoved, 300.0f, 60.0f) && !jump(g->step[p].turned, lastTurned, 100.0f, 30.0f);
}

/* A puff of smoke grows a little; by a third, it is another one's turn. */
static int resized(const Place* o, const int (*xy)[2], int n)
{
    int was = 0, now = 0;
    for (int i = 1; i < n; ++i) {
        was += abs(o->x[i] - o->x[0]) + abs(o->y[i] - o->y[0]);
        now += abs(xy[i][0] - xy[0][0]) + abs(xy[i][1] - xy[0][1]);
    }
    return abs(now - was) > 8 && (now * 3 > was * 4 || was * 3 > now * 4);
}

void pc_between_find(uint32_t key, int n, const int (*xy)[2], int part, PcBetween* out)
{
    Key* k;
    Place* p;
    uint32_t at;
    int found = 0, was, far = 0;
    for (int i = 0; i < n; ++i) {
        out[i].from = 0;
        out[i].x = (float)xy[i][0];
        out[i].y = (float)xy[i][1];
        out[i].q = 1.0f;
    }
    if (!tables() || placeCount >= PLACES - 1) {
        return;
    }
    for (int i = 0; i < n && part == 0; ++i) { /* around projected points */
        uint32_t sxy = (uint32_t)(uint16_t)xy[i][1] << 16 | (uint16_t)xy[i][0];
        const Point* q = &t->points[(sxy * 2654435761u) >> 19];
        if (q->sxy == sxy && q->picture == drawn) {
            out[i] = q->at;
            ++found;
        }
    }
    /* A rectangle has one corner: a raindrop's point is on a tile of the
     * backdrop's now and then. One that stood still stays (below). */
    int one = n == 1 && found == 1;
    if (found == n && !one) {
        return;
    }
    for (int i = 0; i < n && found != 0 && !one; ++i) { /* some only: by chance */
        out[i].x = (float)xy[i][0];
        out[i].y = (float)xy[i][1];
        out[i].q = 1.0f;
        out[i].from = 0;
    }
    at = (key * 2654435761u) >> 17;
    for (int i = 0; i < 16 && t->keys[at].key != key && t->keys[at].picture >= drawn - 1; ++i) {
        at = (at + 1) & (KEYS - 1);
    }
    k = &t->keys[at];
    if (k->key != key) {
        if (k->picture >= drawn - 1 && k->picture != 0) {
            return;
        }
        memset(k, 0, sizeof *k);
        k->key = key;
    }
    if (k->picture != drawn) {
        k->was = k->picture == drawn - 1 ? k->first : 0;
        k->wasCount = k->picture == drawn - 1 ? k->count : 0;
        k->picture = drawn;
        k->count = k->first = k->last = k->replaced = 0;
    }
    p = &t->places[keysNow][++placeCount];
    p->next = 0;
    for (int i = 0; i < n; ++i) {
        p->x[i] = xy[i][0];
        p->y[i] = xy[i][1];
    }
    if (k->last != 0) {
        t->places[keysNow][k->last].next = placeCount;
    } else {
        k->first = placeCount;
    }
    k->last = placeCount;
    ++k->count;
    was = k->was;
    if (was != 0) {
        const Place* o = &t->places[keysNow ^ 1][was];
        k->was = o->next;
        for (int i = 0; i < n; ++i) {
            int dx = abs(o->x[i] - xy[i][0]), dy = abs(o->y[i] - xy[i][1]);
            far = dx > far ? dx : dy > far ? dy : far;
        }
        if (one) {
            if (far == 0) {
                out[0].x = (float)xy[0][0];
                out[0].y = (float)xy[0][1];
                out[0].from = 0;
            }
        } else if (part != 0 && part < PARTS && far < 64) {
            int dx = xy[0][0] - o->x[0], dy = xy[0][1] - o->y[0], i;
            for (i = 0; i < t->shiftCount[part] && (t->shifts[part][i][0] != dx || t->shifts[part][i][1] != dy); ++i) {
            }
            if (i < 32) {
                t->shifts[part][i][0] = dx;
                t->shifts[part][i][1] = dy;
                t->shifts[part][i][2] = i < t->shiftCount[part] ? t->shifts[part][i][2] + 1 : 1;
                t->shiftCount[part] += i == t->shiftCount[part];
            }
        } else if (part == 0 && (far >= 32 || resized(o, xy, n))) {
            k->replaced = 1;
        } else if (part == 0) {
            for (int i = 0; i < n; ++i) {
                out[i].x = (float)(o->x[i] + xy[i][0]) * 0.5f;
                out[i].y = (float)(o->y[i] + xy[i][1]) * 0.5f;
                out[i].from = BY_KEY | at;
            }
        }
    }
    if (part != 0 && part < PARTS) {
        for (int i = 0; i < n; ++i) {
            out[i].from = BY_PART | (uint32_t)part;
        }
    }
}

int pc_between_follows(void) { return view_of(drawn)->picture == drawn && !view_of(drawn)->cut; }

static void check_report(void);

void pc_between_next(void)
{
    if (!tables()) {
        return;
    }
    if (checking < 0) {
        checking = getenv("VS_BETWEEN_CHECK") != NULL;
    }
    if (checking) {
        check_report();
    }
    drawn = picture++;
    keysNow ^= 1;
    placeCount = 0;
    dirty = 1;
    memset(t->shiftCount, 0, sizeof t->shiftCount);
}

/* QA (VS_BETWEEN_CHECK=PIXELS): halfway between two pictures is not known,
 * but halfway between every second one is: the one the game drew. How far off
 * the corners would be there, twice the time: about 4 times too much. */
typedef struct {
    Mat m[3];
    long picture;
    uint32_t at;
    float h;
} Old;
static PC_HOST Old* old;
static PC_HOST float worst;
static PC_HOST uint32_t worstAt, worstGroup;
static PC_HOST long checked, off;

static void check_point(const Entry* e, const double v[3], double ofx, double ofy, double wide, uint32_t from)
{
    Old* o;
    PcBetween guess, real;
    Mat half;
    float d, dx, dy;
    if (old == NULL && (old = calloc(ENTRIES, sizeof *old)) == NULL) {
        return;
    }
    o = &old[e - t->entries];
    if (o->at != e->at || o->picture < picture - 1) {
        memset(o, 0, sizeof *o);
        o->at = e->at;
    }
    if (o->picture != picture) {
        o->m[0] = o->picture == picture - 1 ? o->m[1] : e->last;
        o->m[1] = e->last;
        o->h = o->picture == picture - 1 ? 1 : 0;
        o->picture = picture;
    }
    if (o->h == 0) {
        return;
    }
    for (int i = 0; i < 12; ++i) {
        half.m[i / 4][i % 4] = (o->m[0].m[i / 4][i % 4] + e->now.m[i / 4][i % 4]) * 0.5f;
    }
    project(half.m, v, (e->h + e->lastH) * 0.5, wide, ofx, ofy, &guess);
    project(e->last.m, v, e->lastH, wide, ofx, ofy, &real);
    if (real.q > 1.9f || guess.q > 1.9f || real.x < 0 || real.x > 320 || real.y < 0 || real.y > 224 || view_of(picture)->cut
        || view_of(picture - 1)->cut || !pc_between_use_corner(from, &dx, &dy)) {
        return;
    }
    d = hypotf(guess.x - real.x, guess.y - real.y);
    ++checked;
    off += d > (float)atof(getenv("VS_BETWEEN_CHECK"));
    if (d > worst) {
        worst = d;
        worstAt = e->at;
        worstGroup = from & 0xFFF;
    }
}

static void check_report(void)
{
    const View* v = view_of(picture);
    if (v->picture == picture && v->cut) {
        pc_log("between: %ld cut: camera moved %.0f turned %.1f", pc_frames_shown(), (double)v->moved, (double)v->turned);
    }
    for (int i = 1; i < GROUPS; ++i) {
        const Group* g = &t->groups[i];
        float dx, dy;
        if (g->at != 0 && g->step[picture & 3].picture == picture && v->picture == picture && !v->cut
            && !pc_between_use_corner((uint32_t)i | (uint32_t)(picture & 3) << 12, &dx, &dy)) {
            pc_log("between: %ld jump: %x moved %.0f turned %.0f, before %.0f %.0f", pc_frames_shown(), g->at,
                (double)g->step[picture & 3].moved, (double)g->step[picture & 3].turned,
                (double)g->step[(picture - 1) & 3].moved, (double)g->step[(picture - 1) & 3].turned);
        }
    }
    if (off > 0) {
        const Group* g = &t->groups[worstGroup];
        pc_log("between: %ld off: %ld of %ld corners, %.1f pixels at most: %x of %x moved %.0f turned %.0f, camera %.0f %.1f",
            pc_frames_shown(), off, checked, (double)worst, worstAt, g->at, (double)g->step[picture & 3].moved,
            (double)g->step[picture & 3].turned, (double)v->moved, (double)v->turned);
    }
    worst = 0;
    checked = off = 0;
}
