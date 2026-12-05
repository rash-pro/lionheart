#include "frame_blend.h"
#include "gte_divide.h"
#include <stdlib.h>
#include <string.h>

/* What blending needs of one identity frame, kept for the two after it:
 * a polygon corner of age 1 is a projection of the frame before, and its
 * pair is in the frame before that. */
typedef struct {
    uint64_t number;
    uint32_t tag, reason;
    int valid;
    frame_identity_projection_t *projections;
    frame_identity_run_t *runs;
    frame_identity_setup_t *setups;
    uint8_t *jumped;             /* per run: it jumped, by the cut rule applied to it alone */
    struct motion *motions;      /* per run: how it moves from the frame before */
    /* Points the CPU moved by a step (FRAME_IDENTITY_POINTS): the step from
     * the frame before, as its pairs give it, and per run the setup of the
     * frame before its paired points stood under, or -1. A placed point
     * stood at its input less the step under that setup. */
    int32_t step[3];
    int stepped;
    int32_t *placed;
    /* Its polygons, with the corners blending resolved, and an index of
     * them by linked corner: (corner, age, projection) to the first polygon,
     * then per polygon corner the next with the same. */
    frame_identity_polygon_t *polygons;
    /* Each polygon's corner colours as its packet gave them (one for a flat
     * polygon), the texture page word of a textured one, and whether its
     * packet was seen. */
    uint32_t (*colours)[4];
    uint32_t (*packets)[12];
    uint32_t *pages;
    uint64_t *textures;
    uint32_t *texture_windows, *draw_modes;
    size_t texture_capacity, window_capacity, mode_capacity;
    uint8_t *coloured;
    uint64_t *corner_keys;
    int32_t *corner_heads, *corner_next;
    size_t projection_count, run_count, setup_count, polygon_count;
    size_t projection_capacity, run_capacity, setup_capacity, jumped_capacity, motion_capacity, polygon_capacity;
    size_t placed_capacity;
    size_t corner_capacity, next_capacity, colour_capacity, page_capacity, coloured_capacity, packet_capacity;
} kept_t;

/* A polygon packet as the GPU took it, waiting for its identity frame. */
typedef struct {
    uint64_t serial;
    uint32_t opcode, page;
    uint32_t colours[4];
    uint32_t words[12];
    uint64_t texture;
    uint32_t window, mode;
} look_t;

/* A polygon of the frame before that the latest no longer draws: its packet
 * and its corners' vertices. Terrain is culled by facing as well as bounds. */
typedef struct {
    uint32_t words[12];
    int32_t vertex[4];
    int facing;                 /* terrain keeps the winding it was drawn with */
    uint32_t draw_mode;         /* saved GP0(E1) word for depth-ordered leftovers */
    uint32_t texture_window;    /* saved GP0(E2) word for depth-ordered leftovers */
    uint32_t before_polygon;    /* 0 = beneath whole frame; > 0 = before polygon index */
} leftover_t;

/* Both ends of a vertex: where it stood in the frame before (a) and now (b). */
typedef struct {
    int32_t view[2][3];
    int32_t ofx[2], ofy[2];
    uint32_t h[2], sxy[2];
    uint32_t shift, lm;
    int pinned;
    /* A vertex of a run that turns follows the run's motion (age, run and
     * its model-space input); otherwise, run is -1 and it moves on a
     * straight line in view space. */
    int32_t run;
    uint8_t age;
    int16_t input[3];
    /* A vertex projected anew each frame (unpaired), in polygons whose other
     * corners all move together, follows them: a shadow's centre in its ring.
     * The polygons that use it, those that use it as their one unpaired
     * corner, and the positions next to it. */
    uint8_t floating, neighbour_count;
    uint16_t uses, fans;
    int32_t neighbours[12];
} vertex_t;

enum { KEPT_SLOTS = 4 };

/* Aux motion for battle 2D HUD (ATB bars, cursors, damage numbers) and
 * unlinked semi-transparent battle FX (ribbons, particles, flashes). */
enum { AUX_NONE = 0, AUX_2D_HUD = 1, AUX_FX_RIBBON = 2, AUX_FX_PARTICLE = 3, AUX_FX_FLASH = 4 };

typedef struct {
    uint8_t kind;
    uint8_t corners;
    uint32_t xy0[4], xy1[4];
} aux_poly_t;

struct frame_blend {
    kept_t kept[KEPT_SLOTS];
    kept_t future;               /* optional speculative N+1 lookahead frame (A) */
    unsigned latest;             /* index in kept of the newest frame */
    frame_blend_info_t info;
    /* The latest frame's polygons: per corner, a vertex or -1. */
    int32_t (*corners)[4];
    uint8_t (*codes)[4];
    size_t corner_capacity, code_capacity;
    vertex_t *vertices;
    size_t vertex_count, vertex_capacity;
    /* Packet position to vertex, open addressing. */
    uint64_t *keys;
    int32_t *slots;
    size_t table_capacity;
    uint8_t *hidden;             /* per polygon: the GPU draws none of it */
    uint8_t *fan;                /* per polygon: its one unpaired corner, or 4 */
    size_t fan_capacity;
    size_t hidden_capacity;
    int32_t *surfaces;           /* per polygon: union-find over shared edges */
    size_t surface_capacity;
    double *moves;               /* four arrays of one value per run */
    uint64_t histogram[2048];
    size_t move_capacity;
    int straight;                /* every corner on a straight line, for comparison */
    int cubic;                   /* A+B+C: SQUAD splines, Catmull-Rom, battle HUD/FX */
    frame_blend_bone_hook_t bone_hook;
    void *bone_hook_context;
    aux_poly_t *aux;             /* per polygon: battle 2D HUD / FX fallback motion */
    size_t aux_capacity;
    look_t *looks;               /* packets not yet in a frame, in serial order */
    size_t look_count, look_capacity;
    /* The latest frame's polygons: the same polygon a game frame earlier, by
     * index in the frame before, or -1. */
    int32_t *before;
    size_t before_capacity;
    /* Polygons of the frame before with a successor in the latest; where the
     * projections of the frames before stand a game frame later, by index;
     * and what the latest frame no longer draws. */
    uint8_t *continued;
    int32_t *forward[2];
    /* Per run of the frames before whose points the CPU moves by a step: the
     * setup the frame a game frame later projected them under, or -1. */
    int32_t *ahead[2];
    leftover_t *leftovers;
    size_t continued_capacity, forward_capacity[2], ahead_capacity[2], leftover_count, leftover_capacity;
    uint64_t writes[32][64], revision;
    uint32_t window, mode, area[2];
    int32_t screen[2];           /* the picture's size in packet coordinates */
};

static int grow(void **items, size_t *capacity, size_t needed, size_t size) {
    size_t n = *capacity ? *capacity : 256;
    void *p;
    if (needed <= *capacity) return 1;
    while (n < needed) n *= 2;
    if (!(p = realloc(*items, n * size))) return 0;
    *items = p; *capacity = n;
    return 1;
}

frame_blend_t *frame_blend_create(void) {
    frame_blend_t *b = calloc(1, sizeof(frame_blend_t));
    if (b) { frame_blend_reset(b); b->screen[0] = 320; b->screen[1] = 240; }
    return b;
}

void frame_blend_screen(frame_blend_t *b, int32_t width, int32_t height) { b->screen[0] = width; b->screen[1] = height; }

static void free_kept(kept_t *k) {
    free(k->projections); free(k->runs); free(k->setups); free(k->jumped);
    free(k->motions); free(k->placed); free(k->polygons); free(k->corner_keys); free(k->corner_heads);
    free(k->corner_next); free(k->colours); free(k->packets); free(k->pages); free(k->coloured);
    free(k->textures); free(k->texture_windows); free(k->draw_modes);
}

void frame_blend_destroy(frame_blend_t *b) {
    unsigned i;
    if (!b) return;
    for (i = 0; i < KEPT_SLOTS; ++i) free_kept(&b->kept[i]);
    free_kept(&b->future);
    free(b->aux);
    free(b->looks); free(b->before); free(b->hidden); free(b->fan); free(b->continued); free(b->forward[0]); free(b->forward[1]);
    free(b->ahead[0]); free(b->ahead[1]); free(b->leftovers);
    free(b->corners); free(b->codes); free(b->vertices); free(b->keys); free(b->slots); free(b->moves); free(b->surfaces);
    free(b);
}

void frame_blend_reset(frame_blend_t *b) {
    unsigned i;
    for (i = 0; i < KEPT_SLOTS; ++i) b->kept[i].valid = 0;
    b->future.valid = 0;
    memset(&b->info, 0, sizeof(b->info));
    b->look_count = 0; b->leftover_count = 0;
    memset(b->writes, 0, sizeof(b->writes));
    b->revision = 0; b->window = b->mode = 0;
    b->area[0] = 0; b->area[1] = 1023u | 511u << 10;
}

const frame_blend_info_t *frame_blend_info(const frame_blend_t *b) { return &b->info; }

void frame_blend_straight(frame_blend_t *b, int on) { b->straight = on != 0; }
void frame_blend_cubic(frame_blend_t *b, int on) { b->cubic = on != 0; }
void frame_blend_bone_hook(frame_blend_t *b, frame_blend_bone_hook_t hook, void *context) {
    b->bone_hook = hook;
    b->bone_hook_context = context;
}

/* A continued packet must not sample a different texture or palette. Track
 * writes by VRAM tile, including render targets used as textures. A tile
 * touched outside the sampled area may reject a continuation conservatively. */
static void written(frame_blend_t *b, unsigned x, unsigned y, unsigned w, unsigned h) {
    unsigned i, j;
    ++b->revision;
    for (j = 0; j < h; j += 16 - ((y + j) & 15))
        for (i = 0; i < w; i += 16 - ((x + i) & 15))
            b->writes[((y + j) & 511) / 16][((x + i) & 1023) / 16] = b->revision;
}

void frame_blend_command(frame_blend_t *b, const uint32_t *words, unsigned count) {
    unsigned op, x, y, w, h;
    if (!count) return;
    op = words[0] >> 24;
    if (op == 0xe1) b->mode = words[0] & 0x3fffu;
    else if (op == 0xe2) b->window = words[0] & 0xfffffu;
    else if (op == 0xe3 || op == 0xe4) b->area[op - 0xe3] = words[0] & 0xfffffu;
    else if ((op >= 0x80 && op < 0xc0) || op == 2) {
        unsigned at = op < 0xa0 && op >= 0x80 ? 2 : 1;
        if (count <= at + 1) return;
        x = words[at] & 1023u; y = (words[at] >> 16) & 511u;
        w = ((words[at + 1] - 1) & 1023u) + 1;
        h = (((words[at + 1] >> 16) - 1) & 511u) + 1;
        if (op == 2) { x &= ~15u; w = ((words[at + 1] & 1023u) + 15) & ~15u; h = (words[at + 1] >> 16) & 511u; }
        written(b, x, y, w, h);
    } else if (op >= 0x20 && op < 0x80) {
        x = b->area[0] & 1023u; y = (b->area[0] >> 10) & 511u;
        w = b->area[1] & 1023u; h = (b->area[1] >> 10) & 511u;
        if (w >= x && h >= y) written(b, x, y, w - x + 1, h - y + 1);
    }
}

static uint64_t texture_revision(const frame_blend_t *b, const uint32_t *words) {
    unsigned op = words[0] >> 24, page, clut, x, y, w, i, j;
    unsigned u0 = 255, u1 = 0, v0 = 255, v1 = 0, at = 1;
    unsigned left = 255, right = 0, top = 255, bottom = 0, shift;
    uint64_t revision = 0;
    if (!(op & 4)) return 0;
    clut = words[2] >> 16;
    page = words[(op & 16) ? 5 : 4] >> 16;
    x = (page & 15) * 64; y = (page & 16) ? 256 : 0;
    w = (page & 0x100) ? 256 : (page & 0x80) ? 128 : 64;
    shift = w == 256 ? 0 : w == 128 ? 1 : 2;
    for (i = 0; i < ((op & 8) ? 4u : 3u); ++i) {
        unsigned u, v;
        if (i && (op & 16)) ++at;
        ++at;
        u = words[at] & 255u; v = (words[at++] >> 8) & 255u;
        if (u < u0) u0 = u;
        if (u > u1) u1 = u;
        if (v < v0) v0 = v;
        if (v > v1) v1 = v;
    }
    for (i = u0; i <= u1; ++i) {
        unsigned u = (i & ~((b->window & 31u) * 8)) | (((b->window >> 10) & b->window & 31u) * 8);
        if (u < left) left = u;
        if (u > right) right = u;
    }
    for (i = v0; i <= v1; ++i) {
        unsigned v = (i & ~(((b->window >> 5) & 31u) * 8)) | (((b->window >> 15) & (b->window >> 5) & 31u) * 8);
        if (v < top) top = v;
        if (v > bottom) bottom = v;
    }
    for (j = (y + top) / 16; j <= (y + bottom) / 16; ++j)
        for (i = (x + (left >> shift)) / 16; i <= (x + (right >> shift)) / 16; ++i) {
            uint64_t r = b->writes[j & 31][i & 63];
            if (r > revision) revision = r;
        }
    if (!(page & 0x100)) {
        x = (clut & 63) * 16; y = (clut >> 6) & 511;
        w = (page & 0x80) ? 256 : 16;
        for (i = 0; i < w; i += 16) {
            uint64_t r = b->writes[y / 16][((x + i) & 1023) / 16];
            if (r > revision) revision = r;
        }
    }
    return revision;
}

void frame_blend_packet(frame_blend_t *b, uint64_t serial, const uint32_t *packet) {
    unsigned op = packet[0] >> 24, corners = (op & 8) ? 4 : 3, i, k = 1;
    look_t *l;
    if (op < 0x20 || op >= 0x40) return;
    if (b->look_count && b->looks[b->look_count - 1].serial >= serial) b->look_count = 0;
    if (!grow((void **)&b->looks, &b->look_capacity, b->look_count + 1, sizeof(*b->looks))) return;
    l = &b->looks[b->look_count++];
    memset(l, 0, sizeof(*l));
    l->serial = serial; l->opcode = op;
    l->texture = texture_revision(b, packet); l->window = b->window; l->mode = b->mode & 0xe00u;
    for (i = 0; i < 12 && i < 1 + corners * (1u + ((op & 4) ? 1u : 0u)) + ((op & 16) ? corners - 1 : 0); ++i) l->words[i] = packet[i];
    l->colours[0] = packet[0] & 0xffffffu;
    for (i = 0; i < corners; ++i) {
        if (i && (op & 16)) l->colours[i] = packet[k++] & 0xffffffu;
        else if (i) l->colours[i] = l->colours[0];
        ++k;
        if (op & 4) {
            if (i == 1) l->page = packet[k] >> 16;
            ++k;
        }
    }
}

static int16_t low(uint32_t w) { return (int16_t)(uint16_t)(w & 0xffffu); }
static int16_t high(uint32_t w) { return (int16_t)(uint16_t)(w >> 16); }

static int facing(const uint32_t xy[4]) {
    int64_t area = (int64_t)(low(xy[1]) - low(xy[0])) * (high(xy[2]) - high(xy[0])) -
                   (int64_t)(high(xy[1]) - high(xy[0])) * (low(xy[2]) - low(xy[0]));
    return (area > 0) - (area < 0);
}
/* The GTE's arithmetic shift and saturation, as gte.c has them. */
static int64_t asr(int64_t n, unsigned bits) {
    return n >= 0 ? (int64_t)((uint64_t)n >> bits) : -1 - (int64_t)((uint64_t)(-1 - n) >> bits);
}
static int64_t saturate(int64_t n, int64_t low, int64_t high) { return n < low ? low : n > high ? high : n; }

/* Where the GTE puts a point under a setup in view space, (TR * 4096 + RT * V)
 * >> sf, for its input moved by a step (sign 1) or back by it (sign -1). */
static void stepped_view(const frame_identity_setup_t *s, const int16_t *input, const int32_t *step, int sign, int32_t view[3]) {
    unsigned i, k;
    for (i = 0; i < 3; ++i) {
        int64_t n = (int64_t)s->translation[i] * 4096;
        for (k = 0; k < 3; ++k) {
            uint32_t w = s->rotation[(i * 3 + k) / 2];
            n += (int64_t)((i * 3 + k) & 1 ? high(w) : low(w)) * ((int64_t)input[k] + sign * (int64_t)step[k]);
        }
        view[i] = (int32_t)(uint32_t)(uint64_t)asr(n, s->shift);
    }
}

uint32_t frame_blend_project(const int32_t view[3], int32_t ofx, int32_t ofy, uint32_t h, uint32_t shift, uint32_t lm) {
    /* RTPS: IR1-2 saturate MAC1-2; SZ3 is MAC3 at a fixed 12-bit shift. */
    int64_t ir1 = saturate(view[0], lm ? 0 : -32768, 32767), ir2 = saturate(view[1], lm ? 0 : -32768, 32767);
    int64_t depth = shift ? view[2] : asr(view[2], 12);
    uint32_t q = gte_divide(h & 65535u, (uint32_t)saturate(depth, 0, 65535));
    int64_t sx = saturate(asr((int64_t)q * ir1 + ofx, 16), -1024, 1023);
    int64_t sy = saturate(asr((int64_t)q * ir2 + ofy, 16), -1024, 1023);
    return ((uint32_t)sx & 65535u) | (uint32_t)sy << 16;
}

static kept_t *kept_at(frame_blend_t *b, unsigned age) { return &b->kept[(b->latest + KEPT_SLOTS - age) % KEPT_SLOTS]; }
static const kept_t *kept_seen(const frame_blend_t *b, unsigned age) { return &b->kept[(b->latest + KEPT_SLOTS - age) % KEPT_SLOTS]; }

static int keep(kept_t *k, const frame_identity_frame_t *f) {
    if (!grow((void **)&k->projections, &k->projection_capacity, f->projection_count, sizeof(*k->projections)) ||
        !grow((void **)&k->runs, &k->run_capacity, f->run_count, sizeof(*k->runs)) ||
        !grow((void **)&k->setups, &k->setup_capacity, f->setup_count, sizeof(*k->setups)) ||
        !grow((void **)&k->jumped, &k->jumped_capacity, f->run_count, sizeof(*k->jumped)) ||
        !grow((void **)&k->polygons, &k->polygon_capacity, f->polygon_count, sizeof(*k->polygons)) ||
        !grow((void **)&k->corner_next, &k->next_capacity, (size_t)f->polygon_count * 4, sizeof(*k->corner_next))) return 0;
    if (!grow((void **)&k->colours, &k->colour_capacity, f->polygon_count, sizeof(*k->colours)) ||
        !grow((void **)&k->pages, &k->page_capacity, f->polygon_count, sizeof(*k->pages)) ||
        !grow((void **)&k->coloured, &k->coloured_capacity, f->polygon_count, sizeof(*k->coloured)) ||
        !grow((void **)&k->packets, &k->packet_capacity, f->polygon_count, sizeof(*k->packets))) return 0;
    if (!grow((void **)&k->textures, &k->texture_capacity, f->polygon_count, sizeof(*k->textures)) ||
        !grow((void **)&k->texture_windows, &k->window_capacity, f->polygon_count, sizeof(*k->texture_windows)) ||
        !grow((void **)&k->draw_modes, &k->mode_capacity, f->polygon_count, sizeof(*k->draw_modes))) return 0;
    if (f->polygon_count) {
        memcpy(k->polygons, f->polygons, f->polygon_count * sizeof(*k->polygons));
        memset(k->coloured, 0, f->polygon_count);
    }
    k->polygon_count = f->polygon_count;
    if (f->run_count) memset(k->jumped, 0, f->run_count);
    if (f->projection_count) memcpy(k->projections, f->projections, f->projection_count * sizeof(*k->projections));
    if (f->run_count) memcpy(k->runs, f->runs, f->run_count * sizeof(*k->runs));
    if (f->setup_count) memcpy(k->setups, f->setups, f->setup_count * sizeof(*k->setups));
    k->projection_count = f->projection_count; k->run_count = f->run_count; k->setup_count = f->setup_count;
    k->number = f->number; k->tag = f->tag; k->valid = 1;
    return 1;
}

static int zero_translation(const kept_t *k, uint32_t run) {
    const int32_t *t;
    if (run >= k->run_count) return 0;
    t = k->setups[k->runs[run].setup].translation;
    return !t[0] && !t[1] && !t[2];
}

/* Terrain is identified in world space; a screen position can stand for
 * several distant points, and one point may occur in several blocks. */
static int terrain(const frame_blend_t *b, const frame_identity_polygon_t *q, unsigned age) {
    unsigned c;
    if (q->corners != 3 || !(kept_seen(b, age)->tag & FRAME_IDENTITY_POINTS)) return 0;
    for (c = 0; c < q->corners; ++c) {
        const kept_t *at;
        if (q->state[c] != FRAME_IDENTITY_LINKED || q->age[c] + age > 2 || q->projection[c] < 0) return 0;
        at = kept_seen(b, q->age[c] + age);
        if ((size_t)q->projection[c] >= at->projection_count || !zero_translation(at, at->projections[q->projection[c]].run))
            return 0;
    }
    return 1;
}

/* The step a frame's points moved by and, per run, the setup its paired
 * points stood under a game frame earlier, for its placed points. Every pair
 * of static terrain points agrees on step; animated sea vertices agree on
 * (dx, dz) while bobbing slightly in y. */
static int place_plan(kept_t *cur, const kept_t *prev, const frame_identity_frame_t *f) {
    size_t i;
    cur->stepped = 0;
    if (!grow((void **)&cur->placed, &cur->placed_capacity, cur->run_count, sizeof(*cur->placed))) return 0;
    for (i = 0; i < cur->run_count; ++i) cur->placed[i] = -1;
    if (!(cur->tag & FRAME_IDENTITY_POINTS) || !prev->valid || prev->number + 1 != cur->number) return 1;
    if (f && f->step_votes) {
        memcpy(cur->step, f->step, sizeof(cur->step));
        cur->stepped = 1;
    }
    for (i = 0; i < cur->projection_count; ++i) {
        const frame_identity_projection_t *p = &cur->projections[i], *o;
        int32_t d[3];
        unsigned k;
        if (p->previous < 0 || (size_t)p->previous >= prev->projection_count || !zero_translation(cur, p->run) ||
            cur->runs[p->run].previous >= 0) continue;
        o = &prev->projections[p->previous];
        if (!zero_translation(prev, o->run)) { cur->stepped = 0; return 1; }
        for (k = 0; k < 3; ++k) d[k] = p->input[k] - o->input[k];
        if (!cur->stepped) { memcpy(cur->step, d, sizeof(d)); cur->stepped = 1; }
        else if (d[0] != cur->step[0] || d[2] != cur->step[2] ||
                 d[1] - cur->step[1] < -32 || d[1] - cur->step[1] > 32) {
            cur->stepped = 0; return 1;
        }
        if (cur->placed[p->run] < 0) cur->placed[p->run] = (int32_t)prev->runs[o->run].setup;
    }
    return 1;
}

/* Newton's method, so that nothing depends on a math library. */
static double root(double x) {
    double r = x > 1 ? x : 1, n;
    unsigned i;
    if (x <= 0) return 0;
    for (i = 0; i < 2000; ++i) {
        n = 0.5 * (r + x / r);
        if (n >= r) break;
        r = n;
    }
    return r;
}

/* The weighted median of n values, reordering them. */
static double median(double *values, double *weights, size_t n) {
    double total = 0, seen = 0;
    size_t i;
    for (i = 0; i < n; ++i) total += weights[i];
    /* By selection: n is a few hundred runs at most. */
    while (n) {
        size_t best = 0;
        for (i = 1; i < n; ++i) if (values[i] < values[best]) best = i;
        seen += weights[best];
        if (seen * 2 >= total) return values[best];
        values[best] = values[n - 1]; weights[best] = weights[n - 1]; --n;
    }
    return 0;
}

/* How a transform run moves between the frame before and its own: its
 * matrix and translation in view units ((TR * 4096 + RT * V) >> sf is
 * t + m * V), at both ends. A run that turns is a rigid part: its vertices
 * are carried by its rotation and translation rather than each moving on a
 * straight line, which would draw a part that turns far shorter between
 * the two frames than at either. */
enum { MOTION_NONE, MOTION_LINE, MOTION_TURN };

/* cos(FRAME_BLEND_TURN_LIMIT / 2) */
#define TURN_COSINE 0.25881904510252074

enum { MOTION_CACHE = 4 };

typedef struct motion {
    uint8_t kind;
    int32_t parent;              /* the run whose transform carries this one's origin, or -1 */
    double m[2][3][3], t[2][3];  /* at both ends */
    double inverse[2][3][3];
    int invertible;
    double j[2][3];              /* with a parent, the origin in the parent's space */
    uint8_t relative;            /* it turns relative to its parent, not on its own */
    uint8_t settled;
    double base[3][3];           /* the rotation at the start, relative to the parent or not */
    double turn[4];              /* from the start to the end, a quaternion with w >= 0 */
    double qa[4], qb[4];         /* SQUAD cubic Bezier inner control quaternions in local turn space */
    double half_long[4];         /* half-turn quaternion when unwrapped > 150 deg */
    double t_m0[3], t_m1[3];     /* clamped Hermite/Catmull-Rom translation tangents */
    uint8_t cubic_rot;           /* 1: evaluate SQUAD cubic spline */
    uint8_t cubic_pos;           /* 1: evaluate clamped Hermite cubic translation */
    uint8_t unwrapped;           /* 1: >150 deg long-arc unwrapped via angular momentum */
    double stretch[2][3][3];     /* what the matrix holds besides its rotation */
    /* Evaluations, by alpha: num, den and the result. */
    uint32_t num[MOTION_CACHE], den[MOTION_CACHE];
    double at_m[MOTION_CACHE][3][3], at_t[MOTION_CACHE][3];
    unsigned next;
} motion_t;

static void matrix_multiply(double a[3][3], double b[3][3], double out[3][3]) {
    double o[3][3];
    unsigned i, j;
    for (i = 0; i < 3; ++i)
        for (j = 0; j < 3; ++j) o[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
    memcpy(out, o, sizeof(o));
}

static void matrix_apply(double m[3][3], const double v[3], double out[3]) {
    double o[3];
    unsigned i;
    for (i = 0; i < 3; ++i) o[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
    memcpy(out, o, sizeof(o));
}

static double matrix_determinant(double m[3][3]) {
    return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
}

/* The size of a matrix: the root mean square of its singular values. */
static double matrix_size(double m[3][3]) {
    double s = 0;
    unsigned i, j;
    for (i = 0; i < 3; ++i) for (j = 0; j < 3; ++j) s += m[i][j] * m[i][j];
    return root(s / 3);
}

/* The inverse of a matrix that is far from flat: 0 for one that flattens
 * space (a shadow squashed onto the floor, a part scaled to nothing), whose
 * rotation means nothing. */
static int matrix_inverse(double m[3][3], double out[3][3]) {
    double d = matrix_determinant(m), s = matrix_size(m);
    unsigned i, j;
    if (s <= 0 || !(d * d >= s * s * s * s * s * s * 0.01)) return 0;
    for (i = 0; i < 3; ++i)
        for (j = 0; j < 3; ++j) {
            unsigned a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, e = (i + 2) % 3;
            out[i][j] = (m[a][c] * m[b][e] - m[a][e] * m[b][c]) / d;
        }
    return 1;
}

/* M = Q P, Q a proper rotation and P what remains (scale, shear and, for a
 * mirrored M, the mirror), by Newton's iteration Q <- (Q + Q^-T) / 2, which
 * converges to the orthogonal factor of the polar decomposition. */
static int polar(double m[3][3], double q[3][3], double p[3][3]) {
    double x[3][3], y[3][3], s = matrix_size(m);
    unsigned i, j, k;
    if (s <= 0) return 0;
    for (i = 0; i < 3; ++i) for (j = 0; j < 3; ++j) x[i][j] = m[i][j] / s;
    for (k = 0; k < 64; ++k) {
        double change = 0;
        if (!matrix_inverse(x, y)) return 0;
        for (i = 0; i < 3; ++i)
            for (j = 0; j < 3; ++j) {
                double n = (x[i][j] + y[j][i]) / 2;
                change += (n - x[i][j]) * (n - x[i][j]);
                x[i][j] = n;
            }
        if (change < 1e-24) break;
    }
    /* A mirror is no rotation: keep it in P, the same at both ends or no turn. */
    if (matrix_determinant(x) < 0) for (i = 0; i < 3; ++i) for (j = 0; j < 3; ++j) x[i][j] = -x[i][j];
    memcpy(q, x, sizeof(x));
    for (i = 0; i < 3; ++i)
        for (j = 0; j < 3; ++j) p[i][j] = x[0][i] * m[0][j] + x[1][i] * m[1][j] + x[2][i] * m[2][j];
    return 1;
}

/* A rotation matrix as a unit quaternion w, x, y, z. */
static void quaternion(double m[3][3], double q[4]) {
    double t = m[0][0] + m[1][1] + m[2][2], s, n;
    unsigned i;
    if (t > 0) {
        s = root(t + 1) * 2;
        q[0] = s / 4; q[1] = (m[2][1] - m[1][2]) / s; q[2] = (m[0][2] - m[2][0]) / s; q[3] = (m[1][0] - m[0][1]) / s;
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        s = root(1 + m[0][0] - m[1][1] - m[2][2]) * 2;
        q[0] = (m[2][1] - m[1][2]) / s; q[1] = s / 4; q[2] = (m[0][1] + m[1][0]) / s; q[3] = (m[0][2] + m[2][0]) / s;
    } else if (m[1][1] > m[2][2]) {
        s = root(1 + m[1][1] - m[0][0] - m[2][2]) * 2;
        q[0] = (m[0][2] - m[2][0]) / s; q[1] = (m[0][1] + m[1][0]) / s; q[2] = s / 4; q[3] = (m[1][2] + m[2][1]) / s;
    } else {
        s = root(1 + m[2][2] - m[0][0] - m[1][1]) * 2;
        q[0] = (m[1][0] - m[0][1]) / s; q[1] = (m[0][2] + m[2][0]) / s; q[2] = (m[1][2] + m[2][1]) / s; q[3] = s / 4;
    }
    n = root(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    /* q and -q are one rotation; w >= 0 is the shorter way to it. */
    if (q[0] < 0) n = -n;
    for (i = 0; i < 4; ++i) q[i] /= n;
}

static void rotation(const double q[4], double m[3][3]) {
    double w = q[0], x = q[1], y = q[2], z = q[3];
    m[0][0] = 1 - 2 * (y * y + z * z); m[0][1] = 2 * (x * y - w * z); m[0][2] = 2 * (x * z + w * y);
    m[1][0] = 2 * (x * y + w * z); m[1][1] = 1 - 2 * (x * x + z * z); m[1][2] = 2 * (y * z - w * x);
    m[2][0] = 2 * (x * z - w * y); m[2][1] = 2 * (y * z + w * x); m[2][2] = 1 - 2 * (x * x + y * y);
}

static void normalize4(double q[4]) {
    double n = root(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    unsigned i;
    if (n > 0) for (i = 0; i < 4; ++i) q[i] /= n;
}

static void q_mul(const double a[4], const double b[4], double out[4]) {
    double o[4];
    o[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
    o[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
    o[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
    o[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
    memcpy(out, o, sizeof(o));
}

static void q_conj(const double a[4], double out[4]) {
    out[0] = a[0]; out[1] = -a[1]; out[2] = -a[2]; out[3] = -a[3];
}

/* The rotation a fraction a of the way along the arc from none to q (w >= 0),
 * at constant speed: the normalized sum of two unit quaternions lies halfway
 * between them on their arc, so halving the arc finds any fraction of it with
 * nothing but square roots. */
static void turn_by(const double q[4], double a, double out[4]) {
    double lo[4] = {1, 0, 0, 0}, hi[4], from = 0, to = 1, f;
    unsigned i, k;
    if (a <= 0) { out[0] = 1; out[1] = out[2] = out[3] = 0; return; }
    if (a >= 1) { memcpy(out, q, sizeof(hi)); return; }
    memcpy(hi, q, sizeof(hi));
    for (k = 0; k < 20; ++k) {
        double mid[4], at = (from + to) / 2;
        for (i = 0; i < 4; ++i) mid[i] = lo[i] + hi[i];
        normalize4(mid);
        if (a < at) { memcpy(hi, mid, sizeof(mid)); to = at; }
        else { memcpy(lo, mid, sizeof(mid)); from = at; }
    }
    f = to > from ? (a - from) / (to - from) : 0;
    for (i = 0; i < 4; ++i) out[i] = lo[i] + (hi[i] - lo[i]) * f;
    normalize4(out);
}

static void q_slerp(const double a[4], const double b[4], double t, double out[4]) {
    double bh[4], inv_a[4], delta[4], step[4], dot = 0;
    unsigned i;
    if (t <= 0) { memcpy(out, a, sizeof(bh)); return; }
    if (t >= 1) { memcpy(out, b, sizeof(bh)); return; }
    for (i = 0; i < 4; ++i) dot += a[i] * b[i];
    for (i = 0; i < 4; ++i) bh[i] = dot < 0 ? -b[i] : b[i];
    q_conj(a, inv_a);
    q_mul(inv_a, bh, delta);
    if (delta[0] < 0) for (i = 0; i < 4; ++i) delta[i] = -delta[i];
    turn_by(delta, t, step);
    q_mul(a, step, out);
    normalize4(out);
}

/* Spherical cubic De Casteljau (SQUAD-equivalent C1 cubic on S^3) from identity
 * to q1 via inner control quaternions qa and qb. Bit-exact at a=0 and a=1. */
static void squad_by(const double q1[4], const double qa[4], const double qb[4], double a, double out[4]) {
    double p0[4], p1[4], p2[4], r0[4], r1[4];
    if (a <= 0) { out[0] = 1; out[1] = out[2] = out[3] = 0; return; }
    if (a >= 1) { memcpy(out, q1, sizeof(p0)); return; }
    turn_by(qa, a, p0);
    q_slerp(qa, qb, a, p1);
    q_slerp(qb, q1, a, p2);
    q_slerp(p0, p1, a, r0);
    q_slerp(p1, p2, a, r1);
    q_slerp(r0, r1, a, out);
}

/* Clamped Fritsch-Carlson monotonic cubic tangent: preserves C1 velocity on
 * smooth curves while preventing overshoot on sudden impacts or stops. */
static double clamped_tangent(double prev_d, double next_d) {
    double avg, lim;
    if ((prev_d > 0 && next_d < 0) || (prev_d < 0 && next_d > 0)) return 0;
    avg = 0.5 * (prev_d + next_d);
    lim = 1.5 * (next_d >= 0 ? next_d : -next_d);
    if (avg > lim) avg = lim;
    if (avg < -lim) avg = -lim;
    return avg;
}

static double hermite_eval(double p0, double p1, double m0, double m1, double a) {
    double a2 = a * a, a3 = a2 * a;
    if (a <= 0) return p0;
    if (a >= 1) return p1;
    return (2 * a3 - 3 * a2 + 1) * p0 + (a3 - 2 * a2 + a) * m0 +
           (-2 * a3 + 3 * a2) * p1 + (a3 - a2) * m1;
}

/* A setup's matrix and translation in view units. */
static void setup_transform(const frame_identity_setup_t *s, double m[3][3], double t[3]) {
    double unit = s->shift ? 1.0 / 4096 : 1;
    int16_t r[9];
    unsigned i;
    for (i = 0; i < 9; ++i) r[i] = (int16_t)(uint16_t)(s->rotation[i / 2] >> (i % 2 * 16));
    for (i = 0; i < 9; ++i) m[i / 3][i % 3] = r[i] * unit;
    for (i = 0; i < 3; ++i) t[i] = (double)s->translation[i] * 4096 * unit;
}

static double distance(const double a[3], const double b[3]) {
    return root((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

/* Whether a's transform carries b's origin from one end to the other: b's
 * origin, put in a's space at one end, is where b's origin is at the other,
 * both ways, to within what the GTE's fixed point allows over that distance.
 * Then b hangs from a, as a bone from its parent, for this interval. */
static int carries(struct motion *a, struct motion *b, double *span) {
    double d[3], j[3], at[3];
    unsigned e, i;
    *span = distance(b->t[0], a->t[0]);
    for (e = 0; e < 2; ++e) {
        for (i = 0; i < 3; ++i) d[i] = b->t[e][i] - a->t[e][i];
        matrix_apply(a->inverse[e], d, j);
        matrix_apply(a->m[e ^ 1], j, at);
        for (i = 0; i < 3; ++i) at[i] += a->t[e ^ 1][i];
        if (distance(at, b->t[e ^ 1]) > 2 + *span / 100) return 0;
    }
    return 1;
}

/* How run i turns, once its parent's motion is known. Relative to its
 * parent, when it has one that turns, or on its own, whichever is the
 * smaller turn: the parts of a chain bend little at each joint, but a part
 * may also spin in place against what carries it (a weapon flipped in a
 * hand). A parent that moves on straight lines, whose matrix between the
 * ends is no rotation, carries nothing. */
/* Compute SQUAD cubic tangents and clamped Hermite translation tangents for a
 * turning run from its previous-frame motion and optional lookahead motion. */
static void motion_build_cubic(motion_t *mo, const motion_t *prev_mo, const double *next_t, const double *next_turn) {
    unsigned x;
    double d_cur[3], d_prev[3], d_next[3];
    int have_prev = prev_mo && prev_mo->kind == MOTION_TURN && !prev_mo->unwrapped;
    mo->cubic_rot = 0;
    mo->cubic_pos = 0;
    if (mo->kind != MOTION_TURN || mo->unwrapped) return;
    /* SQUAD control points qa (near identity) and qb (near turn). */
    if (have_prev || next_turn) {
        double qa[4], qb[4];
        turn_by(mo->turn, 1.0 / 3.0, qa);
        turn_by(mo->turn, 2.0 / 3.0, qb);
        if (have_prev && prev_mo->relative == mo->relative) {
            double axis_dot = prev_mo->turn[1] * mo->turn[1] +
                              prev_mo->turn[2] * mo->turn[2] +
                              prev_mo->turn[3] * mo->turn[3];
            double pnorm = root(prev_mo->turn[1] * prev_mo->turn[1] + prev_mo->turn[2] * prev_mo->turn[2] + prev_mo->turn[3] * prev_mo->turn[3]);
            double cnorm = root(mo->turn[1] * mo->turn[1] + mo->turn[2] * mo->turn[2] + mo->turn[3] * mo->turn[3]);
            if (pnorm > 1e-6 && cnorm > 1e-6 && axis_dot > 0.1 * pnorm * cnorm) {
                double mid[4];
                for (x = 0; x < 4; ++x) mid[x] = prev_mo->turn[x] + mo->turn[x];
                normalize4(mid);
                if (mid[0] < 0) for (x = 0; x < 4; ++x) mid[x] = -mid[x];
                turn_by(mid, 1.0 / 3.0, qa);
            }
        }
        if (next_turn) {
            double axis_dot = next_turn[1] * mo->turn[1] +
                              next_turn[2] * mo->turn[2] +
                              next_turn[3] * mo->turn[3];
            double nnorm = root(next_turn[1] * next_turn[1] + next_turn[2] * next_turn[2] + next_turn[3] * next_turn[3]);
            double cnorm = root(mo->turn[1] * mo->turn[1] + mo->turn[2] * mo->turn[2] + mo->turn[3] * mo->turn[3]);
            if (nnorm > 1e-6 && cnorm > 1e-6 && axis_dot > 0.1 * nnorm * cnorm) {
                double inv_n[4], q_back[4], mid[4];
                q_conj(next_turn, inv_n);
                q_mul(mo->turn, inv_n, q_back);
                if (q_back[0] < 0) for (x = 0; x < 4; ++x) q_back[x] = -q_back[x];
                mid[0] = q_back[0] + 1.0;
                mid[1] = q_back[1]; mid[2] = q_back[2]; mid[3] = q_back[3];
                normalize4(mid);
                q_slerp(mo->turn, mid, 1.0 / 3.0, qb);
            }
        }
        memcpy(mo->qa, qa, sizeof(qa));
        memcpy(mo->qb, qb, sizeof(qb));
        mo->cubic_rot = 1;
    }
    /* Clamped Hermite translation tangents (only for moving root runs). */
    if (mo->parent < 0 && (have_prev || next_t)) {
        double step_len = 0;
        for (x = 0; x < 3; ++x) {
            d_cur[x] = mo->t[1][x] - mo->t[0][x];
            step_len += d_cur[x] * d_cur[x];
        }
        if (step_len > 2.25) {
            for (x = 0; x < 3; ++x) {
                d_prev[x] = have_prev ? prev_mo->t[1][x] - prev_mo->t[0][x] : d_cur[x];
                d_next[x] = next_t ? next_t[x] - mo->t[1][x] : d_cur[x];
                mo->t_m0[x] = have_prev ? clamped_tangent(d_prev[x], d_cur[x]) : d_cur[x];
                mo->t_m1[x] = next_t ? clamped_tangent(d_cur[x], d_next[x]) : d_cur[x];
            }
            mo->cubic_pos = 1;
        }
    }
}

static void settle(frame_blend_t *b, kept_t *cur, const kept_t *prev, size_t i, unsigned depth) {
    motion_t *mo = &cur->motions[i];
    const motion_t *prev_mo = NULL;
    double best[4] = {-2, 0, 0, 0}, base[3][3], stretch[2][3][3];
    unsigned variant, e, x, y;
    if (mo->settled) return;
    mo->settled = 1;
    mo->unwrapped = 0; mo->cubic_rot = 0; mo->cubic_pos = 0;
    if (mo->kind != MOTION_TURN) return;
    if (prev && prev->valid && prev->motions && cur->runs[i].previous >= 0 &&
        (size_t)cur->runs[i].previous < prev->run_count)
        prev_mo = &prev->motions[cur->runs[i].previous];
    if (mo->parent >= 0) {
        if (depth < 64) settle(b, cur, prev, (size_t)mo->parent, depth + 1);
        if (depth >= 64 || cur->motions[mo->parent].kind != MOTION_TURN) mo->parent = -1;
    }
    mo->relative = 0;
    for (variant = 0; variant < (mo->parent >= 0 ? 2u : 1u); ++variant) {
        double local[2][3][3], rot[2][3][3], p[2][3][3], delta[3][3], turn[4];
        for (e = 0; e < 2; ++e) {
            if (variant) matrix_multiply(cur->motions[mo->parent].inverse[e], mo->m[e], local[e]);
            else memcpy(local[e], mo->m[e], sizeof(local[e]));
            if (!polar(local[e], rot[e], p[e])) break;
        }
        /* A mirror at one end and not the other is no turn. */
        if (e < 2 || (matrix_determinant(local[0]) < 0) != (matrix_determinant(local[1]) < 0)) continue;
        for (x = 0; x < 3; ++x)
            for (y = 0; y < 3; ++y) delta[x][y] = rot[0][0][x] * rot[1][0][y] + rot[0][1][x] * rot[1][1][y] + rot[0][2][x] * rot[1][2][y];
        quaternion(delta, turn);
        if (turn[0] <= best[0]) continue;
        memcpy(best, turn, sizeof(best)); memcpy(base, rot[0], sizeof(base)); memcpy(stretch, p, sizeof(stretch));
        mo->relative = (uint8_t)variant;
    }
    if (best[0] < -1) {
        ++b->info.runs_flat;
        mo->kind = MOTION_LINE; mo->parent = -1;
        return;
    }
    /* w is the cosine of half the angle. Past the 150-degree limit, linear
     * mode falls back to a straight line. In cubic/momentum mode (A+B), if the
     * previous frame was spinning fast along a consistent axis, unwrap the
     * rotation up to 240 degrees instead of collapsing a sword swing! */
    if (best[0] < TURN_COSINE) {
        int can_unwrap = 0;
        if (b->cubic && prev_mo && prev_mo->kind == MOTION_TURN && prev_mo->turn[0] < 0.965) {
            double pnorm = root(prev_mo->turn[1] * prev_mo->turn[1] + prev_mo->turn[2] * prev_mo->turn[2] + prev_mo->turn[3] * prev_mo->turn[3]);
            double cnorm = root(best[1] * best[1] + best[2] * best[2] + best[3] * best[3]);
            if (pnorm > 1e-6 && cnorm > 1e-6) {
                double align = (prev_mo->turn[1] * best[1] + prev_mo->turn[2] * best[2] + prev_mo->turn[3] * best[3]) / (pnorm * cnorm);
                if (align > 0.7) {
                    /* Same direction, just past 150 deg (150..180 deg): keep short arc. */
                    can_unwrap = 1;
                } else if (align < -0.7 && best[0] <= 0.5) {
                    /* Wrapped past 180 deg (180..240 deg): take complementary long arc via half_long. */
                    double cw = root((1.0 - best[0]) * 0.5);
                    double sw = root((1.0 + best[0]) * 0.5);
                    mo->half_long[0] = cw;
                    mo->half_long[1] = -(best[1] / cnorm) * sw;
                    mo->half_long[2] = -(best[2] / cnorm) * sw;
                    mo->half_long[3] = -(best[3] / cnorm) * sw;
                    normalize4(mo->half_long);
                    mo->unwrapped = 1;
                    can_unwrap = 1;
                }
            }
        }
        if (!can_unwrap) {
            ++b->info.runs_far;
            mo->kind = MOTION_LINE; mo->parent = -1;
            return;
        }
    }
    memcpy(mo->turn, best, sizeof(mo->turn)); memcpy(mo->base, base, sizeof(mo->base));
    memcpy(mo->stretch, stretch, sizeof(mo->stretch));
    if (mo->parent >= 0)
        for (e = 0; e < 2; ++e) {
            motion_t *a = &cur->motions[mo->parent];
            double d[3];
            for (x = 0; x < 3; ++x) d[x] = mo->t[e][x] - a->t[e][x];
            matrix_apply(a->inverse[e], d, mo->j[e]);
        }
    if (b->cubic) motion_build_cubic(mo, prev_mo, NULL, NULL);
}

/* How each run of cur that pairs with prev moves. A run whose matrix is a
 * rotation times anything that stays (scale, shear) turns: its rotation is
 * interpolated along the shorter arc and the rest linearly. A run hanging
 * from another (carries) turns relative to it, as a bone relative to its
 * parent, so a chain of parts that each swing far against the camera (a
 * whip, a limb) bends at each joint by a smaller angle and its joints stay
 * where both parts put them. Everything else moves on straight lines. */
static int motion_plan(frame_blend_t *b, kept_t *cur, const kept_t *prev) {
    size_t i, k;
    if (!grow((void **)&cur->motions, &cur->motion_capacity, cur->run_count, sizeof(*cur->motions))) return 0;
    for (i = 0; i < cur->run_count; ++i) {
        motion_t *mo = &cur->motions[i];
        const frame_identity_run_t *r = &cur->runs[i], *q;
        const frame_identity_setup_t *s1, *s0;
        mo->kind = MOTION_NONE; mo->parent = -1; mo->invertible = 0; mo->next = 0; mo->settled = 0;
        for (k = 0; k < MOTION_CACHE; ++k) mo->den[k] = 0;
        if (b->straight || cur->reason != FRAME_BLEND_KEPT || r->previous < 0 || (size_t)r->previous >= prev->run_count)
            continue;
        q = &prev->runs[r->previous];
        if (q->count != r->count || (size_t)q->first + q->count > prev->projection_count ||
            (size_t)r->first + r->count > cur->projection_count) continue;
        s1 = &cur->setups[r->setup]; s0 = &prev->setups[q->setup];
        mo->kind = MOTION_LINE;
        if (s1->shift != s0->shift) continue;
        /* The same vertices at both ends, or nothing rigid to follow. */
        for (k = 0; k < r->count; ++k)
            if (memcmp(cur->projections[r->first + k].input, prev->projections[q->first + k].input, sizeof(int16_t) * 3)) break;
        if (k < r->count) continue;
        setup_transform(s0, mo->m[0], mo->t[0]); setup_transform(s1, mo->m[1], mo->t[1]);
        mo->invertible = matrix_inverse(mo->m[0], mo->inverse[0]) && matrix_inverse(mo->m[1], mo->inverse[1]);
        if (mo->invertible) mo->kind = MOTION_TURN;
        else ++b->info.runs_flat;
    }
    /* Parents: the nearest run that carries this one's origin. */
    for (i = 0; i < cur->run_count; ++i) {
        motion_t *mo = &cur->motions[i];
        double best = 0, span;
        if (mo->kind != MOTION_TURN) continue;
        for (k = 0; k < cur->run_count; ++k) {
            motion_t *a = &cur->motions[k];
            if (k == i || a->kind != MOTION_TURN || cur->setups[cur->runs[k].setup].shift != cur->setups[cur->runs[i].setup].shift)
                continue;
            if (carries(a, mo, &span) && (mo->parent < 0 || span < best)) { mo->parent = (int32_t)k; best = span; }
        }
    }
    /* Runs that move together carry each other: break each loop once. */
    for (i = 0; i < cur->run_count; ++i) {
        int32_t at = cur->motions[i].parent;
        unsigned depth = 0;
        while (at >= 0 && (size_t)at != i && depth++ < 64) at = cur->motions[at].parent;
        if (at >= 0) cur->motions[i].parent = -1;
    }
    for (i = 0; i < cur->run_count; ++i) {
        settle(b, cur, prev, i, 0);
        if (cur->motions[i].kind == MOTION_TURN) {
            ++b->info.runs_turning;
            if (cur->motions[i].parent >= 0) ++b->info.runs_attached;
        }
    }
    return 1;
}

/* A run's matrix and translation at alpha = num / den. */
static void motion_at(const frame_blend_t *b, motion_t *motions, uint32_t run, uint8_t age,
                      uint32_t num, uint32_t den, double m[3][3], double t[3], unsigned depth) {
    motion_t *mo = &motions[run];
    double a = (double)num / den;
    unsigned k, x, y;
    for (k = 0; k < MOTION_CACHE; ++k)
        if (mo->den[k] == den && mo->num[k] == num) {
            memcpy(m, mo->at_m[k], sizeof(mo->at_m[k])); memcpy(t, mo->at_t[k], sizeof(mo->at_t[k]));
            return;
        }
    if (mo->kind != MOTION_TURN || depth > 64) {
        for (x = 0; x < 3; ++x) {
            for (y = 0; y < 3; ++y) m[x][y] = mo->m[0][x][y] + (mo->m[1][x][y] - mo->m[0][x][y]) * a;
            t[x] = mo->t[0][x] + (mo->t[1][x] - mo->t[0][x]) * a;
        }
    } else {
        double q[4], r[3][3], s[3][3], local[3][3];
        if (mo->unwrapped) {
            if (a <= 0.5) turn_by(mo->half_long, a * 2.0, q);
            else {
                double q2[4];
                turn_by(mo->half_long, (a - 0.5) * 2.0, q2);
                q_mul(mo->half_long, q2, q);
                normalize4(q);
            }
        } else if (mo->cubic_rot) {
            squad_by(mo->turn, mo->qa, mo->qb, a, q);
        } else {
            turn_by(mo->turn, a, q);
        }
        rotation(q, r);
        matrix_multiply(mo->base, r, r);
        for (x = 0; x < 3; ++x)
            for (y = 0; y < 3; ++y) s[x][y] = mo->stretch[0][x][y] + (mo->stretch[1][x][y] - mo->stretch[0][x][y]) * a;
        matrix_multiply(r, s, local);
        if (mo->parent >= 0) {
            double pm[3][3], pt[3], j[3];
            motion_at(b, motions, (uint32_t)mo->parent, age, num, den, pm, pt, depth + 1);
            for (x = 0; x < 3; ++x) j[x] = mo->j[0][x] + (mo->j[1][x] - mo->j[0][x]) * a;
            if (mo->relative) matrix_multiply(pm, local, m);
            else memcpy(m, local, sizeof(local));
            matrix_apply(pm, j, t);
            for (x = 0; x < 3; ++x) t[x] += pt[x];
        } else {
            memcpy(m, local, sizeof(local));
            if (mo->cubic_pos)
                for (x = 0; x < 3; ++x) t[x] = hermite_eval(mo->t[0][x], mo->t[1][x], mo->t_m0[x], mo->t_m1[x], a);
            else
                for (x = 0; x < 3; ++x) t[x] = mo->t[0][x] + (mo->t[1][x] - mo->t[0][x]) * a;
        }
    }
    if (b && b->bone_hook && num && num < den)
        (void)b->bone_hook(b->bone_hook_context, run, age, num, den, m, t);
    k = mo->next++ % MOTION_CACHE;
    mo->num[k] = num; mo->den[k] = den;
    memcpy(mo->at_m[k], m, sizeof(mo->at_m[k])); memcpy(mo->at_t[k], t, sizeof(mo->at_t[k]));
}

/* Where a vertex of a turning run stands at alpha, in view space. The GTE
 * shifts MAC right, rounding down, so a part that stands still stands where
 * the game put it at every fraction, and not a unit beside it every other
 * picture; the margin takes up what rebuilding its matrix in doubles costs,
 * far less than the 1/4096 of a unit MAC holds. */
static void turned(const frame_blend_t *b, motion_t *motions, const vertex_t *v, uint32_t num, uint32_t den, int32_t view[3]) {
    double m[3][3], t[3], in[3] = {v->input[0], v->input[1], v->input[2]}, out[3];
    unsigned x;
    motion_at(b, motions, (uint32_t)v->run, v->age, num, den, m, t, 0);
    matrix_apply(m, in, out);
    for (x = 0; x < 3; ++x) {
        double at = out[x] + t[x] + 1e-6;
        int64_t n = (int64_t)at;
        if ((double)n > at) --n;
        view[x] = (int32_t)(n > INT32_MAX ? INT32_MAX : n < INT32_MIN ? INT32_MIN : n);
    }
}

/* The cut measures, over each run paired with the frame before: how far its
 * centre moved in view space over its depth (move), and how far it stands
 * from where it would be had it kept the velocity it had one frame earlier
 * (change; the whole move when that is unknown). Vertex-weighted medians,
 * in thousandths. A camera that swoops close past a model moves its runs by
 * several times their depth each frame, but steadily; a cut moves almost
 * every run by a large part of its depth at once, and nothing before it
 * predicts that. */
static int cut_measure(frame_blend_t *b, kept_t *cur, const kept_t *prev, const kept_t *older,
                       uint32_t *move, uint32_t *change) {
    size_t i, n = 0, size = cur->run_count * 4;
    /* The frame before needs pairs of its own, cut or not: after a cut the
     * velocity is the jump, which predicts nothing, and the frame is held if
     * it moves far again. */
    int velocity = older->valid && older->number + 1 == prev->number &&
                   (prev->reason == FRAME_BLEND_KEPT || prev->reason == FRAME_BLEND_CUT);
    double *moves, *changes, *weights, *weights2;
    *move = *change = 0;
    if (!grow((void **)&b->moves, &b->move_capacity, size, sizeof(*b->moves))) return 0;
    moves = b->moves; changes = moves + cur->run_count;
    weights = changes + cur->run_count; weights2 = weights + cur->run_count;
    for (i = 0; i < cur->run_count; ++i) {
        const frame_identity_run_t *r = &cur->runs[i], *q, *o = NULL;
        double c[3] = {0, 0, 0}, d[3] = {0, 0, 0}, e[3] = {0, 0, 0}, z, dd = 0, ee = 0;
        uint32_t k, a;
        if (r->previous < 0 || (size_t)r->previous >= prev->run_count) continue;
        q = &prev->runs[r->previous];
        if (q->count != r->count || (size_t)q->first + q->count > prev->projection_count) continue;
        if (velocity && q->previous >= 0 && (size_t)q->previous < older->run_count) {
            o = &older->runs[q->previous];
            if (o->count != r->count || (size_t)o->first + o->count > older->projection_count) o = NULL;
        }
        for (k = 0; k < r->count; ++k)
            for (a = 0; a < 3; ++a) {
                c[a] += cur->projections[r->first + k].view[a];
                d[a] += prev->projections[q->first + k].view[a];
                if (o) e[a] += older->projections[o->first + k].view[a];
            }
        for (a = 0; a < 3; ++a) {
            c[a] /= r->count; d[a] /= r->count; e[a] /= r->count;
            dd += (c[a] - d[a]) * (c[a] - d[a]);
            if (o) ee += (2 * d[a] - e[a] - c[a]) * (2 * d[a] - e[a] - c[a]);
        }
        z = c[2] > d[2] ? c[2] : d[2];
        if (z < 64) z = 64;
        moves[n] = root(dd) / z; changes[n] = o ? root(ee) / z : moves[n]; weights[n] = weights2[n] = r->count;
        /* The same rule for the run alone: a model that is somewhere else at
         * once (an attacker put in front of the camera) while the scene
         * around it moves on. */
        cur->jumped[i] = moves[n] * 1000 >= FRAME_BLEND_CUT_MOVE && changes[n] * 2 >= moves[n];
        ++n;
    }
    if (!n) return 1;
    *move = (uint32_t)(median(moves, weights, n) * 1000 + 0.5);
    *change = (uint32_t)(median(changes, weights2, n) * 1000 + 0.5);
    return 1;
}

static uint32_t screen_move(frame_blend_t *b, const kept_t *cur, const kept_t *prev) {
    uint64_t n = 0, seen = 0;
    size_t i;
    uint32_t d;
    memset(b->histogram, 0, sizeof(b->histogram));
    for (i = 0; i < cur->projection_count; ++i) {
        int32_t p = cur->projections[i].previous;
        uint32_t x, y;
        if (p < 0 || (size_t)p >= prev->projection_count) continue;
        x = (uint32_t)abs(low(cur->projections[i].sxy) - low(prev->projections[p].sxy));
        y = (uint32_t)abs(high(cur->projections[i].sxy) - high(prev->projections[p].sxy));
        d = x > y ? x : y;
        ++b->histogram[d < 2047 ? d : 2047];
        ++n;
    }
    for (d = 0; d < 2048 && n; ++d) if ((seen += b->histogram[d]) * 2 >= n) return d;
    return 0;
}

static size_t table_slot(const frame_blend_t *b, uint64_t key) {
    size_t i = (size_t)(((key * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (b->table_capacity - 1));
    while (b->slots[i] >= 0 && b->keys[i] != key) i = (i + 1) & (b->table_capacity - 1);
    return i;
}

static int table_reset(frame_blend_t *b, size_t entries) {
    size_t n = 64;
    while (n < entries * 2) n *= 2;
    if (n > b->table_capacity) {
        uint64_t *keys = realloc(b->keys, n * sizeof(*keys));
        int32_t *slots;
        if (!keys) return 0;
        b->keys = keys;
        if (!(slots = realloc(b->slots, n * sizeof(*slots)))) return 0;
        b->slots = slots; b->table_capacity = n;
    }
    memset(b->slots, 0xff, b->table_capacity * sizeof(*b->slots));
    return 1;
}

/* The vertex at a packet position of a surface, made if there is none. */
static int32_t vertex_at(frame_blend_t *b, uint32_t xy, uint32_t surface) {
    uint64_t key = xy | (uint64_t)surface << 32;
    size_t i = table_slot(b, key);
    if (b->slots[i] >= 0) return b->slots[i];
    if (!grow((void **)&b->vertices, &b->vertex_capacity, b->vertex_count + 1, sizeof(*b->vertices))) return -1;
    memset(&b->vertices[b->vertex_count], 0, sizeof(*b->vertices));
    b->vertices[b->vertex_count].pinned = -1; /* not yet given ends */
    b->keys[i] = key; b->slots[i] = (int32_t)b->vertex_count;
    return (int32_t)b->vertex_count++;
}


static uint32_t surface_of(int32_t *surfaces, uint32_t i) {
    uint32_t root = i, next;
    while ((uint32_t)surfaces[root] != root) root = (uint32_t)surfaces[root];
    while ((uint32_t)surfaces[i] != root) { next = (uint32_t)surfaces[i]; surfaces[i] = (int32_t)root; i = next; }
    return root;
}

static int is_3d(const frame_identity_polygon_t *q) {
    unsigned c;
    for (c = 0; c < q->corners; ++c) if (q->state[c] != FRAME_IDENTITY_NO_PROJECTION) return 1;
    return 0;
}

/* 3D polygons that share an edge, both its ends at the same packet positions,
 * are one surface. Only along an edge can a moving polygon open a gap against
 * a held one; two surfaces that meet at a single position, often by chance
 * (an effect's corner on a vertex of the floor), do not hold each other. */
static int surfaces(frame_blend_t *b, const frame_identity_frame_t *f) {
    static const unsigned triangle[3][2] = {{0, 1}, {1, 2}, {2, 0}}, quad[4][2] = {{0, 1}, {1, 3}, {3, 2}, {2, 0}};
    uint32_t i, e;
    if (!grow((void **)&b->surfaces, &b->surface_capacity, f->polygon_count, sizeof(*b->surfaces)) ||
        !table_reset(b, (size_t)f->polygon_count * 4)) return 0;
    for (i = 0; i < f->polygon_count; ++i) b->surfaces[i] = (int32_t)i;
    for (i = 0; i < f->polygon_count; ++i) {
        const frame_identity_polygon_t *q = &f->polygons[i];
        if (!is_3d(q)) continue;
        for (e = 0; e < q->corners; ++e) {
            uint32_t p = q->xy[q->corners == 4 ? quad[e][0] : triangle[e][0]], r = q->xy[q->corners == 4 ? quad[e][1] : triangle[e][1]];
            uint64_t key = p < r ? (uint64_t)p << 32 | r : (uint64_t)r << 32 | p;
            size_t slot;
            if (p == r) continue;
            slot = table_slot(b, key);
            if (b->slots[slot] < 0) { b->keys[slot] = key; b->slots[slot] = (int32_t)i; }
            else {
                uint32_t x = surface_of(b->surfaces, i), y = surface_of(b->surfaces, (uint32_t)b->slots[slot]);
                if (x != y) b->surfaces[x > y ? x : y] = (int32_t)(x < y ? x : y);
            }
        }
    }
    return table_reset(b, (size_t)f->polygon_count * 4);
}

static int near_plane(const int32_t view[3], const frame_identity_setup_t *s) {
    int64_t depth = saturate(s->shift ? view[2] : asr(view[2], 12), 0, 65535);
    return (int64_t)(s->h & 65535u) >= depth * 2;
}

/* Why a 3D corner cannot move by itself. */
enum { ENDS_OK, ENDS_SERVICE, ENDS_PROJECTION, ENDS_RESET, ENDS_JUMP };

/* The two ends of a linked corner, or why there are none to trust. */
static unsigned ends(frame_blend_t *b, const frame_identity_polygon_t *q, unsigned c, vertex_t *v) {
    const kept_t *at, *before;
    const frame_identity_projection_t *p;
    const frame_identity_setup_t *sp, *so;
    int32_t oview[3];
    uint32_t osxy;
    if (q->state[c] == FRAME_IDENTITY_NO_HISTORY || q->state[c] == FRAME_IDENTITY_EXCLUDED_CORNER) return ENDS_RESET;
    if (q->state[c] != FRAME_IDENTITY_LINKED) return ENDS_SERVICE;
    if (q->age[c] > 1) return ENDS_RESET;
    at = kept_at(b, q->age[c]); before = kept_at(b, q->age[c] + 1u);
    if (!at->valid || at->reason != FRAME_BLEND_KEPT || !before->valid || at->number != before->number + 1)
        return ENDS_RESET;
    if (q->projection[c] < 0 || (size_t)q->projection[c] >= at->projection_count) return ENDS_PROJECTION;
    p = &at->projections[q->projection[c]];
    if (p->run >= at->run_count) return ENDS_PROJECTION;
    if (at->jumped[p->run] && p->previous >= 0) return ENDS_JUMP;
    sp = &at->setups[at->runs[p->run].setup];
    if (p->previous == FRAME_IDENTITY_PLACED) {
        /* A point the frame before has no record of stood at its input less
         * the step, under the setup the run's paired points stood under: what
         * the GTE would have given for it then. */
        if (!at->stepped || at->placed[p->run] < 0 || (size_t)at->placed[p->run] >= before->setup_count) return ENDS_PROJECTION;
        so = &before->setups[at->placed[p->run]];
        stepped_view(so, p->input, at->step, -1, oview);
        osxy = frame_blend_project(oview, so->ofx, so->ofy, so->h, so->shift, so->lm);
    } else {
        const frame_identity_projection_t *o;
        if (p->previous < 0 || (size_t)p->previous >= before->projection_count) return ENDS_PROJECTION;
        o = &before->projections[p->previous];
        if (o->run >= before->run_count) return ENDS_PROJECTION;
        so = &before->setups[before->runs[o->run].setup];
        /* Both ends must be what the GTE's equations give for them: a MAC
         * that wrapped is not followed. */
        if (frame_blend_project(o->view, so->ofx, so->ofy, so->h, so->shift, so->lm) != o->sxy) return ENDS_PROJECTION;
        memcpy(oview, o->view, sizeof(oview)); osxy = o->sxy;
    }
    if (sp->shift != so->shift || sp->lm != so->lm) return ENDS_PROJECTION;
    /* At or behind the camera plane the GTE's division saturates and its
     * projection is no longer a perspective one: nothing between such an end
     * and the other is a place the vertex passed. */
    if (near_plane(p->view, sp) || near_plane(oview, so)) return ENDS_PROJECTION;
    /* Nor is a packet word other than the projection's. */
    if (q->xy[c] != p->sxy || frame_blend_project(p->view, sp->ofx, sp->ofy, sp->h, sp->shift, sp->lm) != p->sxy)
        return ENDS_PROJECTION;
    memcpy(v->view[0], oview, sizeof(oview)); memcpy(v->view[1], p->view, sizeof(p->view));
    v->ofx[0] = so->ofx; v->ofy[0] = so->ofy; v->h[0] = so->h; v->sxy[0] = osxy;
    v->ofx[1] = sp->ofx; v->ofy[1] = sp->ofy; v->h[1] = sp->h; v->sxy[1] = p->sxy;
    v->shift = sp->shift; v->lm = sp->lm;
    v->pinned = 0;
    v->run = -1;
    if (p->run < at->run_count && at->motions[p->run].kind == MOTION_TURN) {
        uint32_t k;
        v->run = (int32_t)p->run; v->age = q->age[c];
        memcpy(v->input, p->input, sizeof(v->input));
        /* A straight line between two ends in front of the camera stays in
         * front; an arc may not. */
        for (k = 1; k < 4 && v->run >= 0; ++k) {
            int32_t view[3];
            int64_t h = (int64_t)(v->h[0] & 65535u) + ((int64_t)(v->h[1] & 65535u) - (int64_t)(v->h[0] & 65535u)) * k / 4;
            turned(b, at->motions, v, k, 4, view);
            if (h >= saturate(v->shift ? view[2] : asr(view[2], 12), 0, 65535) * 2) v->run = -1;
        }
    }
    return ENDS_OK;
}

/* The index of a kept frame's polygons by linked corner. */
static uint64_t corner_key(unsigned c, unsigned age, int32_t projection) {
    return (uint64_t)c << 40 | (uint64_t)age << 32 | (uint32_t)projection;
}

static size_t corner_slot(const kept_t *k, uint64_t key) {
    size_t i = (size_t)(((key * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (k->corner_capacity - 1));
    while (k->corner_heads[i] >= 0 && k->corner_keys[i] != key) i = (i + 1) & (k->corner_capacity - 1);
    return i;
}

static int index_corners(kept_t *k) {
    size_t n = 64, i;
    unsigned c;
    while (n < k->polygon_count * 8) n *= 2;
    if (n > k->corner_capacity) {
        uint64_t *keys = realloc(k->corner_keys, n * sizeof(*keys));
        int32_t *heads;
        if (!keys) return 0;
        k->corner_keys = keys;
        if (!(heads = realloc(k->corner_heads, n * sizeof(*heads)))) return 0;
        k->corner_heads = heads; k->corner_capacity = n;
    }
    memset(k->corner_heads, 0xff, k->corner_capacity * sizeof(*k->corner_heads));
    /* Backwards, so that each chain runs in drawing order. */
    for (i = k->polygon_count; i-- > 0;)
        for (c = 0; c < k->polygons[i].corners; ++c) {
            const frame_identity_polygon_t *q = &k->polygons[i];
            uint64_t key;
            size_t slot;
            k->corner_next[i * 4 + c] = -1;
            if (q->state[c] != FRAME_IDENTITY_LINKED) continue;
            key = corner_key(c, q->age[c], q->projection[c]);
            slot = corner_slot(k, key);
            k->corner_next[i * 4 + c] = k->corner_heads[slot];
            k->corner_keys[slot] = key; k->corner_heads[slot] = (int32_t)i;
        }
    return 1;
}

/* Where a linked corner's projection stood a game frame earlier, by index in
 * that frame's projections, or -1. */
static int32_t pair_of(frame_blend_t *b, const frame_identity_polygon_t *q, unsigned c) {
    const kept_t *at;
    if (q->state[c] != FRAME_IDENTITY_LINKED || q->age[c] > 1) return -1;
    at = kept_at(b, q->age[c]);
    if (!at->valid || q->projection[c] < 0 || (size_t)q->projection[c] >= at->projection_count) return -1;
    return at->projections[q->projection[c]].previous < 0 ? -1 : at->projections[q->projection[c]].previous;
}

/* The polygon the game drew a game frame earlier as this one: in the frame
 * before, with the same command, whose linked corners are, corner by corner,
 * the pairs of this one's. The game draws a model's polygons from the same
 * list every frame, so that is the same polygon. -1 if there is none, or if
 * several that differ where this one's corners are not linked. */
static int32_t predecessor(frame_blend_t *b, const frame_identity_polygon_t *q) {
    const kept_t *cur = kept_at(b, 0), *prev = kept_at(b, 1);
    int32_t found = -1, at = -1, pair;
    unsigned c, first = 4;
    if (!prev->valid || prev->number + 1 != cur->number || !prev->corner_capacity) return -1;
    for (c = 0; c < q->corners && first == 4; ++c) if (pair_of(b, q, c) >= 0) first = c;
    if (first == 4) return -1;
    pair = pair_of(b, q, first);
    at = prev->corner_heads[corner_slot(prev, corner_key(first, q->age[first], pair))];
    for (; at >= 0; at = prev->corner_next[(size_t)at * 4 + first]) {
        const frame_identity_polygon_t *r = &prev->polygons[at];
        unsigned same = r->opcode == q->opcode && r->corners == q->corners;
        for (c = 0; c < q->corners && same; ++c) {
            if (q->state[c] != FRAME_IDENTITY_LINKED) continue;
            same = r->state[c] == FRAME_IDENTITY_LINKED && r->age[c] == q->age[c] && r->projection[c] == pair_of(b, q, c);
        }
        if (!same) continue;
        if (found >= 0) {
            for (c = 0; c < q->corners; ++c) if (prev->polygons[found].xy[c] != r->xy[c]) return -1;
            continue;
        }
        found = at;
    }
    return found;
}

/* Corners the service held as ambiguous, several projections at their
 * position that stood apart before (parts that cross on screen, a coiled
 * chain drawn small), resolved by the same polygon a game frame earlier: its
 * packet word there is where the vertex stood, so the projection at this
 * position whose pair stood exactly there is the vertex. Several that did,
 * all stood together then and now, and are one vertex. */
static void resolve(frame_blend_t *b, kept_t *cur) {
    size_t i, k;
    unsigned c, n;
    for (i = 0; i < cur->polygon_count; ++i) {
        frame_identity_polygon_t *q = &cur->polygons[i];
        const frame_identity_polygon_t *r;
        const kept_t *at, *before;
        int32_t from;
        unsigned age = 2, ambiguous = 0;
        for (c = 0; c < q->corners; ++c) {
            if (q->state[c] == FRAME_IDENTITY_AMBIGUOUS) ++ambiguous;
            else if (q->state[c] == FRAME_IDENTITY_LINKED) age = q->age[c];
        }
        if (!ambiguous || age > 1 || (from = predecessor(b, q)) < 0) continue;
        r = &kept_at(b, 1)->polygons[from];
        at = kept_at(b, age); before = kept_at(b, age + 1);
        if (!at->valid || !before->valid || at->number != before->number + 1) continue;
        for (c = 0; c < q->corners; ++c) {
            int32_t chosen = -1;
            if (q->state[c] != FRAME_IDENTITY_AMBIGUOUS) continue;
            for (k = 0, n = 0; k < at->projection_count; ++k) {
                const frame_identity_projection_t *p = &at->projections[k];
                unsigned d;
                if (p->sxy != q->xy[c] || p->previous < 0 || (size_t)p->previous >= before->projection_count ||
                    before->projections[p->previous].sxy != r->xy[c]) continue;
                ++n;
                /* Prefer the run of the polygon's other corners. */
                for (d = 0; d < q->corners; ++d)
                    if (q->state[d] == FRAME_IDENTITY_LINKED && at->projections[q->projection[d]].run == p->run) chosen = (int32_t)k;
                if (chosen < 0 && n == 1) chosen = (int32_t)k;
            }
            if (chosen < 0) continue;
            q->state[c] = FRAME_IDENTITY_LINKED; q->age[c] = (uint8_t)age; q->projection[c] = chosen;
            ++b->info.corners_resolved;
        }
    }
    /* Enhanced battle disambiguation (cubic mode only): on small articulated
     * PS1 character models (e.g. Squall jumping/slashing), front/back vertices
     * of the same rigid bone often project onto the same integer pixel while
     * standing 2..4 px apart in the previous frame. Leaving them ambiguous pins
     * half the character at t=1 while adjacent limbs interpolate, splitting the
     * body. Resolve any tight same-bone (or tight seam) cluster by choosing the
     * candidate closest in 3D to the polygon's other linked corners. */
    if (b->cubic && (cur->tag & 0xffffu) == 3u) {
        unsigned pass;
        for (pass = 0; pass < 2; ++pass) {
            for (i = 0; i < cur->polygon_count; ++i) {
                frame_identity_polygon_t *q = &cur->polygons[i];
                const kept_t *at, *before;
                unsigned age = 2, ambiguous = 0, d;
                int32_t pref_run = -1;
                for (c = 0; c < q->corners; ++c) {
                    if (q->state[c] == FRAME_IDENTITY_AMBIGUOUS || q->state[c] == FRAME_IDENTITY_UNPAIRED) ++ambiguous;
                    else if (q->state[c] == FRAME_IDENTITY_LINKED) age = q->age[c];
                }
                if (!ambiguous) continue;
                if (age > 1) {
                    /* All corners ambiguous: pick age 1 (battle default) or 0
                     * where every corner has a paired projection. */
                    unsigned try_a;
                    for (try_a = 1; try_a <= 2; ++try_a) {
                        unsigned cand_age = try_a == 1 ? 1u : 0u;
                        const kept_t *ka = kept_at(b, cand_age), *kb = kept_at(b, cand_age + 1u);
                        unsigned ok = 0;
                        if (!ka->valid || !kb->valid || ka->number != kb->number + 1) continue;
                        for (c = 0; c < q->corners; ++c) {
                            for (k = 0; k < ka->projection_count; ++k) {
                                if (ka->projections[k].sxy == q->xy[c] && ka->projections[k].previous >= 0) {
                                    ++ok;
                                    break;
                                }
                            }
                        }
                        if (ok == q->corners) { age = cand_age; break; }
                    }
                }
                if (age > 1) continue;
                at = kept_at(b, age); before = kept_at(b, age + 1u);
                if (!at->valid || !before->valid || at->number != before->number + 1) continue;
                for (d = 0; d < q->corners; ++d) {
                    if (q->state[d] == FRAME_IDENTITY_LINKED && q->age[d] == age && q->projection[d] >= 0 &&
                        (size_t)q->projection[d] < at->projection_count) {
                        pref_run = (int32_t)at->projections[q->projection[d]].run;
                        break;
                    }
                }
                if (pref_run < 0) {
                    /* All corners are ambiguous/unpaired (e.g. a blade or hair
                     * polygon overlapping an explosion): find the unique paired
                     * bone run that contains every corner of this polygon. */
                    int32_t found_run = -1;
                    int multi = 0;
                    for (k = 0; k < at->projection_count && !multi; ++k) {
                        const frame_identity_projection_t *p = &at->projections[k];
                        unsigned all_ok = 1;
                        if (p->sxy != q->xy[0] || p->previous < 0 ||
                            (size_t)p->previous >= before->projection_count) continue;
                        if ((int32_t)p->run == found_run) continue;
                        for (d = 1; d < q->corners && all_ok; ++d) {
                            size_t k2;
                            all_ok = 0;
                            for (k2 = 0; k2 < at->projection_count; ++k2) {
                                const frame_identity_projection_t *p2 = &at->projections[k2];
                                if (p2->sxy == q->xy[d] && p2->run == p->run && p2->previous >= 0 &&
                                    (size_t)p2->previous < before->projection_count) {
                                    all_ok = 1;
                                    break;
                                }
                            }
                        }
                        if (all_ok) {
                            if (found_run < 0) found_run = (int32_t)p->run;
                            else multi = 1;
                        }
                    }
                    if (found_run >= 0 && !multi) pref_run = found_run;
                }
                for (c = 0; c < q->corners; ++c) {
                    int32_t chosen = -1;
                    int64_t best_dist = INT64_MAX;
                    int minx = INT32_MAX, maxx = INT32_MIN, miny = INT32_MAX, maxy = INT32_MIN;
                    unsigned found_n = 0;
                    int use_pref;
                    if (q->state[c] != FRAME_IDENTITY_AMBIGUOUS && q->state[c] != FRAME_IDENTITY_UNPAIRED) continue;
                    /* For UNPAIRED corners (e.g. an unpaired fireball vertex
                     * colliding on-screen with Squall's gunblade/head), ONLY
                     * recover via the polygon's own paired bone run (pref_run). */
                    for (use_pref = (pref_run >= 0 ? 1 : 0);
                         use_pref >= (q->state[c] == FRAME_IDENTITY_UNPAIRED ? 1 : 0) && chosen < 0; --use_pref) {
                        minx = INT32_MAX; maxx = INT32_MIN; miny = INT32_MAX; maxy = INT32_MIN;
                        found_n = 0;
                        best_dist = INT64_MAX;
                        for (k = 0; k < at->projection_count; ++k) {
                            const frame_identity_projection_t *p = &at->projections[k];
                            uint32_t psxy;
                            int px, py;
                            if (p->sxy != q->xy[c] || p->previous < 0 ||
                                (size_t)p->previous >= before->projection_count) continue;
                            if (use_pref && (int32_t)p->run != pref_run) continue;
                            psxy = before->projections[p->previous].sxy;
                            px = low(psxy); py = high(psxy);
                            if (px < minx) minx = px;
                            if (px > maxx) maxx = px;
                            if (py < miny) miny = py;
                            if (py > maxy) maxy = py;
                            ++found_n;
                        }
                        if (!found_n || maxx - minx > (use_pref ? 6 : 4) || maxy - miny > (use_pref ? 6 : 4)) continue;
                        for (k = 0; k < at->projection_count; ++k) {
                            const frame_identity_projection_t *p = &at->projections[k];
                            int64_t dist = 0;
                            unsigned refs = 0;
                            if (p->sxy != q->xy[c] || p->previous < 0 ||
                                (size_t)p->previous >= before->projection_count) continue;
                            if (use_pref && (int32_t)p->run != pref_run) continue;
                            for (d = 0; d < q->corners; ++d) {
                                const frame_identity_projection_t *r;
                                unsigned a;
                                if (d == c || q->state[d] != FRAME_IDENTITY_LINKED || q->age[d] != age ||
                                    q->projection[d] < 0 || (size_t)q->projection[d] >= at->projection_count) continue;
                                r = &at->projections[q->projection[d]];
                                for (a = 0; a < 3; ++a) {
                                    int64_t diff = (p->run == r->run)
                                        ? ((int64_t)p->input[a] - r->input[a])
                                        : ((int64_t)p->view[a] - r->view[a]);
                                    dist += diff * diff;
                                }
                                ++refs;
                            }
                            if (!refs) { chosen = (int32_t)k; break; }
                            if (dist < best_dist) { best_dist = dist; chosen = (int32_t)k; }
                        }
                    }
                    if (chosen < 0) continue;
                    q->state[c] = FRAME_IDENTITY_LINKED; q->age[c] = (uint8_t)age; q->projection[c] = chosen;
                    if (pref_run < 0) pref_run = (int32_t)at->projections[chosen].run;
                    ++b->info.corners_resolved;
                }
            }
        }
    }
}

/* The packets of a frame's polygons, by serial; older ones are dropped. */
static void attach_looks(frame_blend_t *b, kept_t *k, const frame_identity_frame_t *f) {
    size_t i, kept = 0;
    for (i = 0; i < b->look_count; ++i) {
        const look_t *l = &b->looks[i];
        uint64_t at = l->serial - f->first_polygon;
        if (l->serial >= f->first_polygon && at < f->polygon_count) {
            if (f->polygons[at].opcode != l->opcode) continue;
            memcpy(k->colours[at], l->colours, sizeof(l->colours));
            memcpy(k->packets[at], l->words, sizeof(l->words));
            k->pages[at] = l->page; k->coloured[at] = 1;
            k->textures[at] = l->texture; k->texture_windows[at] = l->window; k->draw_modes[at] = l->mode;
        } else if (l->serial >= f->first_polygon + f->polygon_count) b->looks[kept++] = *l;
    }
    b->look_count = kept;
}

/* Whether the GPU draws any of a polygon: it skips a triangle whose corners
 * lie 1024 or more apart across or 512 or more down, as polygons with a
 * corner far off screen, where the GTE clamps it, are. */
static int drawn(const frame_identity_polygon_t *q) {
    unsigned t, k;
    for (t = 0; t + 3 <= q->corners; ++t) {
        int l = 1 << 20, r = -(1 << 20), top = 1 << 20, bottom = -(1 << 20);
        for (k = t; k < t + 3; ++k) {
            int x = (int)(q->xy[k] & 1023u) - (int)(q->xy[k] & 1024u), y = (int)((q->xy[k] >> 16) & 1023u) - (int)((q->xy[k] >> 16) & 1024u);
            l = x < l ? x : l; r = x > r ? x : r; top = y < top ? y : top; bottom = y > bottom ? y : bottom;
        }
        if (r - l < 1024 && bottom - top < 512) return 1;
    }
    return 0;
}

/* A vertex from a projection of the frame from to where its point stands a
 * game frame later, in at, which did not project it: on the world map the CPU
 * projects only the terrain it draws, and the point stands at its input plus
 * the step, under the setup at projected the rest of its run under (ahead, by
 * run of from). */
static int stepped_ahead(const kept_t *at, const kept_t *from, const int32_t *ahead, int32_t projection, vertex_t *v) {
    const frame_identity_projection_t *o;
    const frame_identity_setup_t *so, *sp;
    int32_t view[3];
    if (!at->stepped || at->reason != FRAME_BLEND_KEPT || projection < 0 || (size_t)projection >= from->projection_count) return 0;
    o = &from->projections[projection];
    if (o->run >= from->run_count || ahead[o->run] < 0 || (size_t)ahead[o->run] >= at->setup_count) return 0;
    so = &from->setups[from->runs[o->run].setup]; sp = &at->setups[ahead[o->run]];
    if (sp->shift != so->shift || sp->lm != so->lm ||
        frame_blend_project(o->view, so->ofx, so->ofy, so->h, so->shift, so->lm) != o->sxy) return 0;
    stepped_view(sp, o->input, at->step, 1, view);
    if (near_plane(view, sp) || near_plane(o->view, so)) return 0;
    memset(v, 0, sizeof(*v));
    memcpy(v->view[0], o->view, sizeof(view)); memcpy(v->view[1], view, sizeof(view));
    v->ofx[0] = so->ofx; v->ofy[0] = so->ofy; v->h[0] = so->h; v->sxy[0] = o->sxy;
    v->ofx[1] = sp->ofx; v->ofy[1] = sp->ofy; v->h[1] = sp->h;
    v->sxy[1] = frame_blend_project(view, sp->ofx, sp->ofy, sp->h, sp->shift, sp->lm);
    v->shift = sp->shift; v->lm = sp->lm;
    v->run = -1;
    return 1;
}

/* An outgoing corner needs its projection in the older frame, not a pair
 * with the frame before that. A newly arrived point may have been held then
 * and still be an unambiguous endpoint for the interval being presented. */
static void outgoing_corners(const frame_blend_t *b, frame_identity_polygon_t *q) {
    unsigned c, d, age = 2;
    const kept_t *from;
    if (!(kept_seen(b, 1)->tag & FRAME_IDENTITY_POINTS)) return;
    for (c = 0; c < q->corners; ++c)
        if (q->state[c] == FRAME_IDENTITY_LINKED && q->age[c] < age) age = q->age[c];
    if (age > 1) return;
    from = kept_seen(b, age + 1);
    for (c = 0; c < q->corners; ++c) {
        int32_t chosen = -1;
        int64_t best = INT64_MAX, second = INT64_MAX;
        size_t i;
        if (q->state[c] != FRAME_IDENTITY_UNPAIRED && q->state[c] != FRAME_IDENTITY_AMBIGUOUS) continue;
        for (i = 0; i < from->projection_count; ++i) {
            const frame_identity_projection_t *p = &from->projections[i];
            int64_t near = INT64_MAX;
            if (p->sxy != q->xy[c] || !zero_translation(from, p->run)) continue;
            if (chosen >= 0 && !memcmp(p->input, from->projections[chosen].input, sizeof(p->input)) &&
                !memcmp(p->view, from->projections[chosen].view, sizeof(p->view))) continue;
            for (d = 0; d < q->corners; ++d) {
                const frame_identity_projection_t *r;
                int64_t distance = 0;
                unsigned a;
                if (d == c || q->state[d] != FRAME_IDENTITY_LINKED || q->age[d] != age || q->projection[d] < 0) continue;
                r = &from->projections[q->projection[d]];
                for (a = 0; a < 3; ++a) {
                    int64_t delta = (int64_t)p->input[a] - r->input[a];
                    distance += delta * delta;
                }
                if (distance < near) near = distance;
            }
            if (near < best) { second = best; best = near; chosen = (int32_t)i; }
            else if (near < second) second = near;
        }
        if (chosen < 0 || (second != INT64_MAX && best * 4 >= second)) continue;
        q->projection[c] = chosen; q->age[c] = (uint8_t)age; q->state[c] = FRAME_IDENTITY_LINKED;
    }
}

/* Polygons of the frame before that the latest frame no longer draws because
 * they left the screen: on a fast camera move, what the older picture had at
 * the edge, which the newer one culls. Between the two they are drawn first,
 * beneath everything, moved by their vertices' own motion, which their
 * projections a game frame later give: the game projects a model's vertices
 * before it culls its polygons. Only polygons whose every corner is, a game
 * frame later, beyond one edge of the screen: anything still on it that the
 * game no longer draws went for another reason (hidden, or a polygon held,
 * which a ghost of would show). The world map's terrain is the exception: the
 * CPU no longer projects what it stops drawing at the screen's edge, so its
 * points stand where the step puts them, and a polygon of it with a corner off
 * the screen a game frame later is drawn beneath too: there is nothing beneath
 * the terrain but the clear colour. Interior terrain is the union of the two
 * frames' triangles, each visible only while it keeps its drawn winding.
 * The older packet keeps its texture coordinates and shading: it has no
 * newer sample to blend with. A rewritten texture or changed drawing state
 * cannot supply that look, so only the existing edge rule applies then. */
/* Extrapolate an opaque battle polygon corner from prev into cur using its
 * paired rigid MOTION_TURN run when the PS1 battle engine culled the vertex
 * (off-screen or behind the near plane) in cur. */
static int battle_ahead(const kept_t *at, const kept_t *from, const int32_t *run_fwd,
                        int32_t proj, int32_t sw, int32_t sh, vertex_t *v, int *frustum) {
    const frame_identity_projection_t *o;
    const frame_identity_setup_t *so, *sp;
    const motion_t *mo;
    int32_t cur_run, view1[3];
    double in[3], out[3];
    unsigned x;
    if (!at->valid || !from->valid || !at->motions || proj < 0 || (size_t)proj >= from->projection_count) return 0;
    o = &from->projections[proj];
    if (o->run >= from->run_count) return 0;
    cur_run = run_fwd[o->run];
    if (cur_run < 0 || (size_t)cur_run >= at->run_count) return 0;
    mo = &at->motions[cur_run];
    if (mo->kind != MOTION_TURN) return 0;
    so = &from->setups[from->runs[o->run].setup];
    sp = &at->setups[at->runs[cur_run].setup];
    if (sp->shift != so->shift || sp->lm != so->lm) return 0;
    {
        int64_t z0 = so->shift ? o->view[2] : asr(o->view[2], 12);
        if (z0 <= 16) return 0;
    }
    for (x = 0; x < 3; ++x) in[x] = (double)o->input[x];
    for (x = 0; x < 3; ++x)
        out[x] = mo->m[1][x][0] * in[0] + mo->m[1][x][1] * in[1] + mo->m[1][x][2] * in[2];
    for (x = 0; x < 3; ++x) {
        double p = out[x] + mo->t[1][x];
        if (p < -2147483000.0 || p > 2147483000.0) return 0;
        view1[x] = (int32_t)(p >= 0 ? p + 0.5 : p - 0.5);
    }
    memset(v, 0, sizeof(*v));
    memcpy(v->view[0], o->view, sizeof(v->view[0]));
    memcpy(v->view[1], view1, sizeof(v->view[1]));
    v->ofx[0] = so->ofx; v->ofy[0] = so->ofy; v->h[0] = so->h; v->sxy[0] = o->sxy;
    v->ofx[1] = sp->ofx; v->ofy[1] = sp->ofy; v->h[1] = sp->h;
    v->sxy[1] = frame_blend_project(view1, sp->ofx, sp->ofy, sp->h, sp->shift, sp->lm);
    v->shift = sp->shift; v->lm = sp->lm;
    v->run = -1;
    if (near_plane(view1, sp) ||
        low(v->sxy[1]) < 0 || low(v->sxy[1]) >= sw ||
        high(v->sxy[1]) < 0 || high(v->sxy[1]) >= sh - 12)
        *frustum = 1;
    /* Keep the leftover off-screen trajectory valid as long as view0 is in
     * front of the camera; if view1 crosses behind the camera (z1 <= 16),
     * extrapolate along the screen edge instead of flipping sign. */
    {
        int64_t z1 = sp->shift ? view1[2] : asr(view1[2], 12);
        if (z1 <= 16) {
            int64_t z0 = so->shift ? o->view[2] : asr(o->view[2], 12);
            double scale = (double)(z0 - 16) / (double)(z0 - z1);
            if (scale < 0.0) scale = 0.0;
            if (scale > 1.0) scale = 1.0;
            for (x = 0; x < 3; ++x)
                v->view[1][x] = (int32_t)(o->view[x] + (view1[x] - o->view[x]) * scale);
            v->sxy[1] = frame_blend_project(v->view[1], sp->ofx, sp->ofy, sp->h, sp->shift, sp->lm);
        }
    }
    return 1;
}

static int leftovers(frame_blend_t *b, kept_t *cur) {
    kept_t *prev = kept_at(b, 1);
    size_t i, k;
    unsigned c, a;
    int32_t *run_fwd[2] = {NULL, NULL};
    uint32_t *ter_poly = NULL;
    int64_t *ter_z = NULL;
    size_t ter_count = 0;
    int is_battle_cubic = b->cubic && (cur->tag & 0xffffu) == 3u;
    int is_world_cubic = b->cubic && cur->stepped;
    b->leftover_count = 0;
    if (!prev->valid || prev->number + 1 != cur->number || cur->reason == FRAME_BLEND_NO_HISTORY) return 1;
    if (!grow((void **)&b->continued, &b->continued_capacity, prev->polygon_count, sizeof(*b->continued))) return 0;
    if (prev->polygon_count) memset(b->continued, 0, prev->polygon_count);
    for (i = 0; i < cur->polygon_count; ++i) {
        int32_t r = predecessor(b, &cur->polygons[i]);
        if (r >= 0) {
            int pinned_edge = 0;
            if (is_battle_cubic && !(cur->polygons[i].opcode & 2) && b->corners[i][0] >= 0) {
                if (b->hidden[i]) {
                    /* A battle polygon that grew >= 512px tall in cur is
                     * skipped by the PS1 GPU (hidden), so its visible prev
                     * predecessor must still emit a moving beneath leftover. */
                    pinned_edge = 1;
                } else {
                    int any_pin = 0, near_edge = 0;
                    for (c = 0; c < cur->polygons[i].corners; ++c) {
                        int x = low(cur->polygons[i].xy[c]), y = high(cur->polygons[i].xy[c]);
                        if (b->vertices[b->corners[i][c]].pinned) any_pin = 1;
                        if (x <= 8 || x >= b->screen[0] - 8 || y <= 8 || y >= b->screen[1] - 24) near_edge = 1;
                    }
                    if (any_pin && near_edge) pinned_edge = 1;
                }
            }
            if (!pinned_edge) b->continued[r] = 1;
        }
    }
    /* Where each projection of the two frames before stands a game frame
     * later, and for runs of points moved by a step, the setup they stand
     * under then. */
    for (a = 0; a < 2; ++a) {
        const kept_t *at = kept_at(b, a), *from = kept_at(b, a + 1);
        if (!grow((void **)&b->forward[a], &b->forward_capacity[a], from->projection_count + 1, sizeof(*b->forward[a])) ||
            !grow((void **)&b->ahead[a], &b->ahead_capacity[a], from->run_count + 1, sizeof(*b->ahead[a]))) {
            free(run_fwd[0]); free(run_fwd[1]);
            return 0;
        }
        for (k = 0; k < from->projection_count; ++k) b->forward[a][k] = -1;
        for (k = 0; k < from->run_count; ++k) b->ahead[a][k] = -1;
        if (is_battle_cubic && from->run_count) {
            run_fwd[a] = malloc(from->run_count * sizeof(*run_fwd[a]));
            if (!run_fwd[a]) { free(run_fwd[0]); free(run_fwd[1]); return 0; }
            for (k = 0; k < from->run_count; ++k) run_fwd[a][k] = -1;
        }
        if (!at->valid || !from->valid || at->number != from->number + 1) continue;
        if (run_fwd[a]) {
            for (k = 0; k < at->run_count; ++k) {
                int32_t pr = at->runs[k].previous;
                if (pr >= 0 && (size_t)pr < from->run_count && run_fwd[a][pr] < 0)
                    run_fwd[a][pr] = (int32_t)k;
            }
        }
        for (k = 0; k < at->projection_count; ++k) {
            const frame_identity_projection_t *p = &at->projections[k];
            int32_t o = p->previous;
            if (o < 0 || (size_t)o >= from->projection_count) continue;
            b->forward[a][o] = (int32_t)k;
            if (at->stepped && from->projections[o].run < from->run_count && p->run < at->run_count &&
                b->ahead[a][from->projections[o].run] < 0 && zero_translation(at, p->run) &&
                zero_translation(from, from->projections[o].run))
                b->ahead[a][from->projections[o].run] = (int32_t)at->runs[p->run].setup;
        }
        /* When an entire world-map terrain block leaves the screen, none of its
         * projections appear in at, leaving b->ahead[a][run] == -1. If every
         * paired terrain run in from agreed on one world camera setup in at,
         * reuse that setup for culled zero-translation terrain runs too. */
        if (b->cubic && at->stepped) {
            int32_t common = -1;
            int unique = 1;
            for (k = 0; k < from->run_count && unique; ++k) {
                int32_t s = b->ahead[a][k];
                if (s < 0 || (size_t)s >= at->setup_count) continue;
                if (common < 0) common = s;
                else if (memcmp(&at->setups[common], &at->setups[s], sizeof(at->setups[0]))) unique = 0;
            }
            if (common >= 0 && unique) {
                for (k = 0; k < from->run_count; ++k)
                    if (b->ahead[a][k] < 0 && zero_translation(from, (uint32_t)k))
                        b->ahead[a][k] = common;
            }
        }
    }
    /* On the world map (cubic), build a back-to-front depth profile of cur's
     * terrain polygons so outgoing screen-edge terrain leftovers (e.g. a
     * foreground canyon cliff leaving the screen edge) can be injected at their
     * true 3D depth instead of at polygon 0 underneath the sky dome and distant
     * background terrain. */
    if (is_world_cubic && cur->polygon_count) {
        ter_poly = malloc(cur->polygon_count * sizeof(*ter_poly));
        ter_z = malloc(cur->polygon_count * sizeof(*ter_z));
        if (ter_poly && ter_z) {
            for (i = 0; i < cur->polygon_count; ++i) {
                const frame_identity_polygon_t *cq = &cur->polygons[i];
                int64_t zsum = 0;
                unsigned zcnt = 0;
                if (b->corners[i][0] < 0 || b->hidden[i] || !terrain(b, cq, 0)) continue;
                for (c = 0; c < cq->corners; ++c) {
                    const vertex_t *v = &b->vertices[b->corners[i][c]];
                    int64_t z0, z1;
                    if (v->pinned || v->floating) continue;
                    z0 = v->shift ? v->view[0][2] : asr(v->view[0][2], 12);
                    z1 = v->shift ? v->view[1][2] : asr(v->view[1][2], 12);
                    zsum += (z0 + z1) / 2;
                    ++zcnt;
                }
                if (zcnt == cq->corners) {
                    ter_poly[ter_count] = (uint32_t)i;
                    ter_z[ter_count] = zsum / (int64_t)zcnt;
                    ++ter_count;
                }
            }
        } else {
            free(ter_poly); free(ter_z); ter_poly = NULL; ter_z = NULL;
        }
    }
    for (i = 0; i < prev->polygon_count; ++i) {
        frame_identity_polygon_t q = prev->polygons[i];
        int32_t x0 = INT32_MAX, x1 = INT32_MIN, y0 = INT32_MAX, y1 = INT32_MIN;
        vertex_t ahead[4];
        unsigned stepped = 0;
        int world, battle_frustum = 0;
        leftover_t *l;
        if (b->continued[i] || !prev->coloured[i] || !drawn(&q)) continue;
        outgoing_corners(b, &q);
        world = terrain(b, &q, 1);
        if (world && ((q.opcode & 2) ||
            (!is_world_cubic && (prev->texture_windows[i] != b->window ||
                                 prev->draw_modes[i] != (b->mode & 0xe00u))) ||
            prev->textures[i] != texture_revision(b, prev->packets[i]))) world = 0;
        for (c = 0; c < q.corners; ++c) {
            int32_t p;
            const kept_t *at;
            if (q.state[c] != FRAME_IDENTITY_LINKED || q.age[c] > 1 || q.projection[c] < 0) break;
            at = kept_at(b, q.age[c]);
            if ((p = b->forward[q.age[c]][q.projection[c]]) >= 0) {
                /* The corner as the latest frame would link it. */
                frame_identity_polygon_t probe = q;
                vertex_t tv;
                probe.projection[c] = p; probe.xy[c] = at->projections[p].sxy;
                if (is_battle_cubic && !(q.opcode & 2) && run_fwd[q.age[c]] &&
                    ends(b, &probe, c, &tv) != ENDS_OK &&
                    battle_ahead(at, kept_at(b, q.age[c] + 1u), run_fwd[q.age[c]], q.projection[c],
                                 b->screen[0], b->screen[1], &ahead[c], &battle_frustum)) {
                    q.xy[c] = ahead[c].sxy[1];
                    stepped |= 1u << c;
                } else {
                    q.projection[c] = p; q.xy[c] = at->projections[p].sxy;
                }
            } else if (stepped_ahead(at, kept_at(b, q.age[c] + 1u), b->ahead[q.age[c]], q.projection[c], &ahead[c])) {
                q.xy[c] = ahead[c].sxy[1];
                stepped |= 1u << c;
            } else if (is_battle_cubic && !(q.opcode & 2) && run_fwd[q.age[c]] &&
                       battle_ahead(at, kept_at(b, q.age[c] + 1u), run_fwd[q.age[c]], q.projection[c],
                                    b->screen[0], b->screen[1], &ahead[c], &battle_frustum)) {
                q.xy[c] = ahead[c].sxy[1];
                stepped |= 1u << c;
            } else break;
            x0 = low(q.xy[c]) < x0 ? low(q.xy[c]) : x0; x1 = low(q.xy[c]) > x1 ? low(q.xy[c]) : x1;
            y0 = high(q.xy[c]) < y0 ? high(q.xy[c]) : y0; y1 = high(q.xy[c]) > y1 ? high(q.xy[c]) : y1;
        }
        if (c < q.corners) continue;
        {
            int outgoing_edge = (x1 < 0 || y1 < 0 || x0 >= b->screen[0] || y0 >= b->screen[1]) ||
                                (stepped && (x0 < 0 || y0 < 0 || x1 >= b->screen[0] || y1 >= b->screen[1]));
            int battle_edge = is_battle_cubic && !(q.opcode & 2) &&
                              (battle_frustum ||
                               ((x0 < 0 || y0 < 0 || x1 >= b->screen[0] || y1 >= b->screen[1] - 12) &&
                                (x1 - x0 < 960 && y1 - y0 < 720)));
            if (!world && !battle_edge && !outgoing_edge) continue;
            if (!grow((void **)&b->leftovers, &b->leftover_capacity, b->leftover_count + 1, sizeof(*b->leftovers)) ||
                !grow((void **)&b->vertices, &b->vertex_capacity, b->vertex_count + q.corners, sizeof(*b->vertices))) {
                free(run_fwd[0]); free(run_fwd[1]);
                free(ter_poly); free(ter_z);
                return 0;
            }
            l = &b->leftovers[b->leftover_count];
            memset(l, 0, sizeof(*l));
            for (c = 0; c < q.corners; ++c) {
                vertex_t *v = &b->vertices[b->vertex_count + c];
                memset(v, 0, sizeof(*v));
                if (stepped & (1u << c)) *v = ahead[c];
                else if (ends(b, &q, c, v) != ENDS_OK) break;
                l->vertex[c] = (int32_t)(b->vertex_count + c);
            }
            if (c < q.corners) continue;
            memcpy(l->words, prev->packets[i], sizeof(l->words));
            l->facing = (world || battle_edge) ? facing(prev->polygons[i].xy) : 0;
            l->draw_mode = 0xe1000000u | prev->draw_modes[i];
            l->texture_window = 0xe2000000u | prev->texture_windows[i];
            l->before_polygon = 0;
            if (is_world_cubic && world && outgoing_edge && ter_count > 0) {
                int64_t zsum = 0;
                for (c = 0; c < q.corners; ++c) {
                    const vertex_t *v = &b->vertices[l->vertex[c]];
                    int64_t z0 = v->shift ? v->view[0][2] : asr(v->view[0][2], 12);
                    int64_t z1 = v->shift ? v->view[1][2] : asr(v->view[1][2], 12);
                    zsum += (z0 + z1) / 2;
                }
                zsum /= (int64_t)q.corners;
                /* Find the first cur terrain polygon at or closer than zsum
                 * (so this culled cliff/terrain triangle draws AFTER the sky
                 * dome and distant terrain, and BEFORE closer terrain/models/HUD). */
                l->before_polygon = ter_poly[ter_count - 1];
                for (k = 0; k < ter_count; ++k) {
                    if (ter_z[k] <= zsum) {
                        l->before_polygon = ter_poly[k];
                        break;
                    }
                }
            }
        }
        b->vertex_count += q.corners;
        ++b->leftover_count;
    }
    /* Stable insertion sort by before_polygon so frame_present can scan
     * leftovers in O(1) amortized time per polygon while preserving prev's
     * back-to-front painter's order for ties. */
    if (is_world_cubic && b->leftover_count > 1) {
        for (i = 1; i < b->leftover_count; ++i) {
            leftover_t key = b->leftovers[i];
            size_t j = i;
            if (b->leftovers[i - 1].before_polygon <= key.before_polygon) continue;
            while (j > 0 && b->leftovers[j - 1].before_polygon > key.before_polygon) {
                b->leftovers[j] = b->leftovers[j - 1];
                --j;
            }
            b->leftovers[j] = key;
        }
    }
    free(run_fwd[0]); free(run_fwd[1]);
    free(ter_poly); free(ter_z);
    b->info.leftovers = (uint32_t)b->leftover_count;
    return 1;
}

/* Whether a vertex that follows its neighbours can: every polygon using it
 * uses it as its one unpaired corner, it has three neighbours or more, none
 * held, and they all move alike (their moves on screen within 2 pixels and a
 * quarter of their mean of it): a unit that moves together, as a shadow's
 * ring under a model. Its own start is then its end less that mean. A vertex
 * that cannot is held, and with it every polygon that used it. */
static void follow(frame_blend_t *b, const kept_t *cur) {
    size_t i;
    unsigned c, k;
    for (i = 0; i < b->vertex_count; ++i) {
        vertex_t *w = &b->vertices[i];
        int32_t mx = 0, my = 0, spread = 0;
        if (!w->fans) continue;
        if (w->pinned > 0) { w->floating = 0; continue; }
        if (w->fans == w->uses && w->neighbour_count >= 3) {
            for (k = 0; k < w->neighbour_count; ++k) {
                const vertex_t *n = &b->vertices[w->neighbours[k]];
                if (n->pinned || n->floating) break;
                mx += low(n->sxy[1]) - low(n->sxy[0]); my += high(n->sxy[1]) - high(n->sxy[0]);
            }
            if (k == w->neighbour_count) {
                mx /= (int32_t)k; my /= (int32_t)k;
                for (k = 0; k < w->neighbour_count; ++k) {
                    const vertex_t *n = &b->vertices[w->neighbours[k]];
                    int32_t dx = abs(low(n->sxy[1]) - low(n->sxy[0]) - mx), dy = abs(high(n->sxy[1]) - high(n->sxy[0]) - my);
                    spread = dx > spread ? dx : spread; spread = dy > spread ? dy : spread;
                }
                if (spread * 4 <= 8 + (abs(mx) > abs(my) ? abs(mx) : abs(my))) {
                    w->floating = 1; w->pinned = 0; w->run = -1;
                    w->sxy[0] = (uint32_t)(uint16_t)(low(w->sxy[1]) - mx) | (uint32_t)(uint16_t)(high(w->sxy[1]) - my) << 16;
                    continue;
                }
            }
        }
        w->floating = 0; w->pinned = 1;
    }
    for (i = 0; i < cur->polygon_count; ++i) {
        if (b->fan[i] > 3 || b->hidden[i] || b->vertices[b->corners[i][b->fan[i]]].floating) continue;
        for (c = 0; c < cur->polygons[i].corners; ++c) b->vertices[b->corners[i][c]].pinned = 1;
    }
}

static int same_tex_uv_clut(const uint32_t *a, const uint32_t *b, unsigned op, unsigned corners) {
    unsigned c, k = 1;
    if (!(op & 4)) return 1;
    for (c = 0; c < corners; ++c) {
        if (c && (op & 16)) ++k;
        ++k; /* skip xy */
        if (a[k] != b[k]) return 0;
        ++k;
    }
    return 1;
}

/* Battle 2D HUD (ATB/HP bars, translating cursors/trigger/damage sprites) and
 * unlinked semi-transparent battle FX (ribbon strip-shift, particle clusters,
 * and residual FX tagging for Vulkan optical flow). Runs only when cubic mode
 * is enabled on battle frames (mode 3). */
static void battle_aux_plan(frame_blend_t *b, const kept_t *cur, const kept_t *prev) {
    size_t i, j;
    unsigned c;
    uint8_t *used;
    if (!cur->polygon_count) return;
    memset(b->aux, 0, cur->polygon_count * sizeof(*b->aux));
    if (!b->cubic || (cur->tag & 0xffffu) != 3u ||
        !prev->valid || prev->number + 1 != cur->number ||
        cur->reason != FRAME_BLEND_KEPT || !prev->polygon_count)
        return;
    used = calloc(prev->polygon_count, 1);
    if (!used) return;
    for (i = 0; i < cur->polygon_count; ++i) {
        const frame_identity_polygon_t *q = &cur->polygons[i];
        int three_d = b->corners[i][0] >= 0;
        int all_moving = 0;
        if (three_d && !b->hidden[i]) {
            all_moving = 1;
            for (c = 0; c < q->corners; ++c)
                if (b->vertices[b->corners[i][c]].pinned) { all_moving = 0; break; }
        }
        if (all_moving) continue;
        /* 1. 2D Battle HUD: untextured monotonic bars (ATB/HP) and rigidly
         * translating sprites/quads with exact UV+CLUT match (cursors, trigger
         * bar, damage digits) so distinct glyphs never slide into each other. */
        if (!three_d && q->corners == 4) {
            int qx[4], qy[4], qminx = 32767, qmaxx = -32768, qminy = 32767, qmaxy = -32768;
            int is_tex = (q->opcode & 4) != 0;
            int best_j = -1, best_d = 25, second_d = 10000;
            for (c = 0; c < 4; ++c) {
                qx[c] = low(q->xy[c]); qy[c] = high(q->xy[c]);
                if (qx[c] < qminx) qminx = qx[c];
                if (qx[c] > qmaxx) qmaxx = qx[c];
                if (qy[c] < qminy) qminy = qy[c];
                if (qy[c] > qmaxy) qmaxy = qy[c];
            }
            for (j = 0; j < prev->polygon_count; ++j) {
                const frame_identity_polygon_t *r = &prev->polygons[j];
                int rx[4], ry[4], rminx = 32767, rmaxx = -32768, rminy = 32767, rmaxy = -32768;
                int d = 0;
                if (used[j] || r->opcode != q->opcode || r->corners != 4) continue;
                if (!cur->coloured[i] || !prev->coloured[j]) continue;
                if (is_tex) {
                    if (cur->pages[i] != prev->pages[j] ||
                        !same_tex_uv_clut(cur->packets[i], prev->packets[j], q->opcode, 4)) continue;
                } else {
                    if (memcmp(cur->colours[i], prev->colours[j], sizeof(cur->colours[i])) != 0) continue;
                }
                for (c = 0; c < 4; ++c) {
                    rx[c] = low(r->xy[c]); ry[c] = high(r->xy[c]);
                    if (rx[c] < rminx) rminx = rx[c];
                    if (rx[c] > rmaxx) rmaxx = rx[c];
                    if (ry[c] < rminy) rminy = ry[c];
                    if (ry[c] > rmaxy) rmaxy = ry[c];
                }
                if (!is_tex && !(q->opcode & 2) && qminy == rminy && qmaxy == rmaxy && qmaxy - qminy <= 10 &&
                    ((qminx == rminx) != (qmaxx == rmaxx))) {
                    /* Monotonic horizontal opaque bar anchored on left or right edge. */
                    d = abs(qminx - rminx) + abs(qmaxx - rmaxx);
                } else if (qmaxx - qminx == rmaxx - rminx && qmaxy - qminy == rmaxy - rminy &&
                           qmaxx - qminx <= 48 && qmaxy - qminy <= 48) {
                    /* Rigidly translating UI sprite / cursor / damage digit. */
                    int dx = qx[0] - rx[0], dy = qy[0] - ry[0];
                    int dist = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
                    int rigid = dist > 0 && dist < 25;
                    for (c = 1; c < 4 && rigid; ++c)
                        if (qx[c] - rx[c] != dx || qy[c] - ry[c] != dy) rigid = 0;
                    if (rigid) d = dist;
                }
                if (d > 0 && d < best_d) { second_d = best_d; best_d = d; best_j = (int)j; }
                else if (d > 0 && d < second_d) second_d = d;
            }
            if (best_j >= 0 && best_d * 2 <= second_d) {
                used[best_j] = 1;
                b->aux[i].kind = AUX_2D_HUD;
                b->aux[i].corners = 4;
                memcpy(b->aux[i].xy0, prev->polygons[best_j].xy, sizeof(b->aux[i].xy0));
                memcpy(b->aux[i].xy1, q->xy, sizeof(b->aux[i].xy1));
                continue;
            }
            if (!(q->opcode & 2)) continue;
            /* Static translucent battle UI windows (bottom-screen opaque-like
             * rectangles) stay crisp and are never treated as spell FX. */
            if (!is_tex && qmaxy >= b->screen[1] - 80 && (qmaxx - qminx) >= 60 && (qmaxy - qminy) >= 32)
                continue;
        }
        /* 2. Semi-transparent unlinked 2D battle FX particles: only match small
         * isolated 2D sprites/particles (!three_d, radius <= 40) with matching
         * size/color/UV and rigid translation. Never run strip-shift ribbon
         * heuristics or centroid matching on 3D FX meshes (swirling GF clouds,
         * lightning) or full-width 2D scanline wipes, which scrambles them. */
        if (!three_d && (q->opcode & 2) && !b->hidden[i]) {
            int qcx = 0, qcy = 0, qrad = 0, best_j = -1, second_d = 10000, best_d = 25;
            int is_tex = (q->opcode & 4) != 0;
            /* 15-bit direct-color framebuffer feedback quads (e.g. battle-entry
             * radial zoom swirl strips, tpage depth >= 2) stay exact and go to
             * Component C optical-flow morphing instead of particle shifting. */
            if (is_tex && cur->coloured[i] && (((cur->pages[i] >> 7) & 3u) >= 2u)) {
                b->aux[i].kind = AUX_FX_FLASH;
                b->aux[i].corners = (uint8_t)q->corners;
                continue;
            }
            for (c = 0; c < q->corners; ++c) { qcx += low(q->xy[c]); qcy += high(q->xy[c]); }
            qcx /= (int)q->corners; qcy /= (int)q->corners;
            for (c = 0; c < q->corners; ++c) {
                int d = abs(low(q->xy[c]) - qcx) + abs(high(q->xy[c]) - qcy);
                if (d > qrad) qrad = d;
            }
            if (qrad > 0 && qrad <= 40) {
                for (j = 0; j < prev->polygon_count; ++j) {
                    const frame_identity_polygon_t *r = &prev->polygons[j];
                    int rcx = 0, rcy = 0, rrad = 0, d;
                    int dx, dy, rigid;
                    if (used[j] || r->opcode != q->opcode || r->corners != q->corners) continue;
                    if (!cur->coloured[i] || !prev->coloured[j]) continue;
                    if (is_tex) {
                        if (cur->pages[i] != prev->pages[j]) continue;
                        if (!same_tex_uv_clut(cur->packets[i], prev->packets[j], q->opcode, q->corners)) continue;
                    } else {
                        if (memcmp(cur->colours[i], prev->colours[j], sizeof(cur->colours[i])) != 0) continue;
                    }
                    for (c = 0; c < r->corners; ++c) { rcx += low(r->xy[c]); rcy += high(r->xy[c]); }
                    rcx /= (int)r->corners; rcy /= (int)r->corners;
                    for (c = 0; c < r->corners; ++c) {
                        int rd = abs(low(r->xy[c]) - rcx) + abs(high(r->xy[c]) - rcy);
                        if (rd > rrad) rrad = rd;
                    }
                    if (abs(qrad - rrad) > 4) continue;
                    dx = qcx - rcx; dy = qcy - rcy;
                    d = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
                    if (d <= 0 || d >= best_d) continue;
                    rigid = 1;
                    for (c = 0; c < q->corners && rigid; ++c) {
                        int cdx = (low(q->xy[c]) - low(r->xy[c])) - dx;
                        int cdy = (high(q->xy[c]) - high(r->xy[c])) - dy;
                        if (abs(cdx) > 4 || abs(cdy) > 4) rigid = 0;
                    }
                    if (!rigid) continue;
                    if (d < best_d) { second_d = best_d; best_d = d; best_j = (int)j; }
                    else if (d < second_d) second_d = d;
                }
            }
            if (best_j >= 0 && best_d * 2 <= second_d + 2) {
                used[best_j] = 1;
                b->aux[i].kind = AUX_FX_PARTICLE;
                b->aux[i].corners = (uint8_t)q->corners;
                memcpy(b->aux[i].xy0, prev->polygons[best_j].xy, sizeof(b->aux[i].xy0));
                memcpy(b->aux[i].xy1, q->xy, sizeof(b->aux[i].xy1));
            } else if (cur->coloured[i] && qrad <= 120) {
                b->aux[i].kind = AUX_FX_FLASH;
                b->aux[i].corners = (uint8_t)q->corners;
            }
        }
    }
    free(used);
}

int frame_blend_add(frame_blend_t *b, const frame_identity_frame_t *f) {
    kept_t *cur, *prev;
    frame_blend_info_t *info = &b->info;
    uint32_t i, c;
    int changed;
    b->latest = (b->latest + 1) % KEPT_SLOTS;
    b->future.valid = 0;
    cur = kept_at(b, 0); prev = kept_at(b, 1);
    memset(info, 0, sizeof(*info));
    info->number = f->number; info->vblank = f->vblank;
    info->first_polygon = f->first_polygon;
    b->vertex_count = 0;
    if (!keep(cur, f) || !grow((void **)&b->corners, &b->corner_capacity, f->polygon_count, sizeof(*b->corners)) ||
        !grow((void **)&b->codes, &b->code_capacity, f->polygon_count, sizeof(*b->codes)) ||
        !grow((void **)&b->hidden, &b->hidden_capacity, f->polygon_count, sizeof(*b->hidden)) ||
        !grow((void **)&b->fan, &b->fan_capacity, f->polygon_count, sizeof(*b->fan)) ||
        !grow((void **)&b->aux, &b->aux_capacity, f->polygon_count + 1, sizeof(*b->aux)) ||
        !surfaces(b, f)) {
        cur->valid = 0;
        return 0;
    }
    attach_looks(b, cur, f);
    if (!place_plan(cur, prev, f)) { cur->valid = 0; return 0; }
    if (f->flags & (FRAME_IDENTITY_RESET | FRAME_IDENTITY_OVERFLOW)) cur->reason = FRAME_BLEND_NO_HISTORY;
    else if (f->flags & FRAME_IDENTITY_EXCLUDED) cur->reason = FRAME_BLEND_EXCLUDED;
    else if (!prev->valid || prev->number + 1 != f->number) cur->reason = FRAME_BLEND_NO_HISTORY;
    else if (prev->tag != f->tag) cur->reason = FRAME_BLEND_SCENE;
    else {
        if (!cut_measure(b, cur, prev, kept_at(b, 2), &info->move, &info->change)) { cur->valid = 0; return 0; }
        info->screen_move = screen_move(b, cur, prev);
        cur->reason = (info->move >= FRAME_BLEND_CUT_MOVE ||
                       (info->screen_move >= FRAME_BLEND_CUT_SCREEN && info->move >= FRAME_BLEND_CUT_NEAR)) &&
                      info->change * 2 >= info->move ? FRAME_BLEND_CUT : FRAME_BLEND_KEPT;
    }
    info->reason = cur->reason;
    if (!motion_plan(b, cur, prev)) { cur->valid = 0; return 0; }
    resolve(b, cur);
    if (!index_corners(cur) || !grow((void **)&b->before, &b->before_capacity, f->polygon_count, sizeof(*b->before))) {
        cur->valid = 0;
        return 0;
    }
    for (i = 0; i < f->polygon_count; ++i) {
        const frame_identity_polygon_t *q = &cur->polygons[i];
        b->before[i] = -1;
        for (c = 0; c < q->corners; ++c) if (q->state[c] != FRAME_IDENTITY_LINKED) break;
        if (c == q->corners && cur->coloured[i]) b->before[i] = predecessor(b, q);
        if (b->before[i] >= 0 && memcmp(prev->colours[b->before[i]], cur->colours[i], sizeof(cur->colours[i])))
            ++info->polygons_recoloured;
    }
    /* Every position of a 3D surface is one vertex. A corner that cannot move
     * pins its position; so do projections that share a position now but
     * stood apart before, which are not one vertex. */
    for (i = 0; i < f->polygon_count; ++i) {
        const frame_identity_polygon_t *q = &cur->polygons[i];
        vertex_t v[4];
        unsigned good = 0, three_d = 0;
        memset(v, 0, sizeof(v));
        for (c = 0; c < 4; ++c) b->corners[i][c] = -1;
        for (c = 0; c < q->corners; ++c) {
            if (q->state[c] != FRAME_IDENTITY_NO_PROJECTION) three_d = 1;
            b->codes[i][c] = (uint8_t)ends(b, q, c, &v[c]);
            if (b->codes[i][c] == ENDS_OK) ++good;
        }
        b->hidden[i] = 0; b->fan[i] = 4;
        if (!three_d) continue;
        /* What the GPU does not draw holds nothing: a polygon with a corner
         * clamped far off screen would otherwise hold its neighbours, and
         * through them, by the rule below, a whole floor. */
        b->hidden[i] = (uint8_t)!drawn(q);
        if (good + 1 == q->corners)
            for (c = 0; c < q->corners; ++c)
                if (b->codes[i][c] != ENDS_OK && q->state[c] == FRAME_IDENTITY_UNPAIRED) b->fan[i] = (uint8_t)c;
        for (c = 0; c < q->corners; ++c) {
            int32_t at = vertex_at(b, q->xy[c], surface_of(b->surfaces, i));
            vertex_t *w;
            if (at < 0) { cur->valid = 0; return 0; }
            b->corners[i][c] = at;
            w = &b->vertices[at];
            ++w->uses;
            if (c == b->fan[i]) { ++w->fans; w->sxy[1] = q->xy[c]; }
            else if (good + (b->fan[i] < 4) != q->corners) { if (!b->hidden[i]) w->pinned = 1; }
            else if (w->pinned < 0) {
                /* Its path; what polygons use it stays. */
                vertex_t keep = *w;
                *w = v[c];
                w->uses = keep.uses; w->fans = keep.fans; w->neighbour_count = keep.neighbour_count;
                memcpy(w->neighbours, keep.neighbours, sizeof(w->neighbours));
            } else if (!w->pinned && (abs(low(w->sxy[0]) - low(v[c].sxy[0])) > 1 ||
                                      abs(high(w->sxy[0]) - high(v[c].sxy[0])) > 1)) {
                if (b->cubic && (cur->stepped || (cur->tag & 0xffffu) == 3u)) {
                    /* On the world map (foreground cliffs over background) and
                     * in battle (overlapping articulated character limbs/faces),
                     * two distinct vertices often project onto the same integer
                     * pixel (x, y) while moving along different paths. Give the
                     * second vertex its own entry instead of pinning and
                     * freezing/splitting the mesh! */
                    if (!grow((void **)&b->vertices, &b->vertex_capacity, b->vertex_count + 1, sizeof(*b->vertices))) {
                        cur->valid = 0; return 0;
                    }
                    b->corners[i][c] = (int32_t)b->vertex_count;
                    b->vertices[b->vertex_count] = v[c];
                    b->vertices[b->vertex_count].uses = 1;
                    ++b->vertex_count;
                } else {
                    w->pinned = 1;
                }
            }
        }
        if (b->fan[i] < 4) {
            vertex_t *w = &b->vertices[b->corners[i][b->fan[i]]];
            for (c = 0; c < q->corners; ++c) {
                unsigned k;
                if (c == b->fan[i]) continue;
                for (k = 0; k < w->neighbour_count && w->neighbours[k] != b->corners[i][c]; ++k) {}
                if (k == w->neighbour_count && k < 12) w->neighbours[w->neighbour_count++] = b->corners[i][c];
            }
        }
    }
    follow(b, cur);
    /* A polygon with corners held and corners that move far would stretch:
     * hold it whole, and with it every position of its surface it shares, until
     * none is left. In cubic mode on the world map (cur->stepped) and in battle
     * (mode 3), first let any isolated pinned vertex follow its moving
     * neighbours, then run one synchronous (non-cascading) contagion pass so a
     * single unpaired vertex can never freeze 500+ terrain triangles or split
     * an articulated character weapon/limb in two. */
    if (b->cubic && (cur->stepped || (cur->tag & 0xffffu) == 3u) && b->vertex_count) {
        uint8_t *next_pin = calloc(b->vertex_count, 1);
        /* Recover isolated pinned world-map terrain vertices from their moving
         * polygon neighbours so turning the camera never leaves torn/frozen
         * patches in the terrain mesh. */
        for (i = 0; i < f->polygon_count; ++i) {
            const frame_identity_polygon_t *q = &cur->polygons[i];
            unsigned pinned_c = 4, pinned_n = 0, moving_n = 0;
            if (b->corners[i][0] < 0 || b->hidden[i]) continue;
            for (c = 0; c < q->corners; ++c) {
                const vertex_t *w = &b->vertices[b->corners[i][c]];
                if (w->pinned) { ++pinned_n; pinned_c = c; }
                else if (!w->floating) ++moving_n;
            }
            if (pinned_n == 1 && moving_n >= 2) {
                vertex_t *w = &b->vertices[b->corners[i][pinned_c]];
                unsigned k;
                w->sxy[1] = q->xy[pinned_c];
                for (c = 0; c < q->corners; ++c) {
                    if (c == pinned_c) continue;
                    for (k = 0; k < w->neighbour_count && w->neighbours[k] != b->corners[i][c]; ++k) {}
                    if (k == w->neighbour_count && k < 12) w->neighbours[w->neighbour_count++] = b->corners[i][c];
                }
            }
        }
        for (i = 0; i < b->vertex_count; ++i) {
            vertex_t *w = &b->vertices[i];
            int32_t mx = 0, my = 0;
            int32_t minx = INT32_MAX, maxx = INT32_MIN, miny = INT32_MAX, maxy = INT32_MIN;
            int32_t keep_n[12];
            unsigned k, good_n = 0;
            if (!w->pinned || w->neighbour_count < 2) continue;
            for (k = 0; k < w->neighbour_count; ++k) {
                const vertex_t *n = &b->vertices[w->neighbours[k]];
                int32_t dx, dy;
                if (n->pinned || n->floating) continue;
                dx = low(n->sxy[1]) - low(n->sxy[0]);
                dy = high(n->sxy[1]) - high(n->sxy[0]);
                mx += dx; my += dy;
                if (dx < minx) minx = dx;
                if (dx > maxx) maxx = dx;
                if (dy < miny) miny = dy;
                if (dy > maxy) maxy = dy;
                keep_n[good_n++] = w->neighbours[k];
            }
            if (good_n >= 2) {
                int32_t avgx = mx / (int32_t)good_n, avgy = my / (int32_t)good_n;
                int32_t sx = maxx - minx, sy = maxy - miny;
                /* Only float when neighbours move coherently (prevents
                 * stretching across foreground-cliff / background seams), and
                 * keep only the non-pinned, non-floating neighbours so place()
                 * never recurses or dilutes the average with pinned vertices. */
                if (sx * 4 <= 8 + abs(avgx) && sy * 4 <= 8 + abs(avgy)) {
                    w->floating = 1; w->pinned = 0; w->run = -1;
                    w->neighbour_count = (uint8_t)good_n;
                    memcpy(w->neighbours, keep_n, good_n * sizeof(keep_n[0]));
                    w->sxy[0] = (uint32_t)(uint16_t)(low(w->sxy[1]) - avgx) |
                                (uint32_t)(uint16_t)(high(w->sxy[1]) - avgy) << 16;
                }
            }
        }
        if (next_pin) {
            for (i = 0; i < f->polygon_count; ++i) {
                const frame_identity_polygon_t *q = &cur->polygons[i];
                unsigned held = 0, far = 0;
                if (b->corners[i][0] < 0 || b->hidden[i]) continue;
                for (c = 0; c < q->corners; ++c) {
                    const vertex_t *w = &b->vertices[b->corners[i][c]];
                    if (w->pinned) ++held;
                    else if (abs(low(w->sxy[1]) - low(w->sxy[0])) > FRAME_BLEND_STRETCH ||
                             abs(high(w->sxy[1]) - high(w->sxy[0])) > FRAME_BLEND_STRETCH) ++far;
                }
                if (!held || !far) continue;
                for (c = 0; c < q->corners; ++c) next_pin[b->corners[i][c]] = 1;
            }
            for (i = 0; i < b->vertex_count; ++i)
                if (next_pin[i]) { b->vertices[i].pinned = 1; b->vertices[i].floating = 0; }
            free(next_pin);
            follow(b, cur);
        }
    } else {
        for (changed = 1; changed;) {
            changed = 0;
            for (i = 0; i < f->polygon_count; ++i) {
                const frame_identity_polygon_t *q = &cur->polygons[i];
                unsigned held = 0, far = 0;
                if (b->corners[i][0] < 0 || b->hidden[i]) continue;
                for (c = 0; c < q->corners; ++c) {
                    const vertex_t *w = &b->vertices[b->corners[i][c]];
                    if (w->pinned) ++held;
                    else if (abs(low(w->sxy[1]) - low(w->sxy[0])) > FRAME_BLEND_STRETCH ||
                             abs(high(w->sxy[1]) - high(w->sxy[0])) > FRAME_BLEND_STRETCH) ++far;
                }
                if (!held || !far) continue;
                for (c = 0; c < q->corners; ++c) b->vertices[b->corners[i][c]].pinned = 1;
                changed = 1;
            }
            if (changed) follow(b, cur);
        }
    }
    for (i = 0; i < f->polygon_count; ++i) {
        const frame_identity_polygon_t *q = &cur->polygons[i];
        unsigned moving = 0;
        if (b->corners[i][0] < 0) continue;
        ++info->polygons_3d; info->corners_3d += q->corners;
        for (c = 0; c < q->corners; ++c) {
            if (!b->vertices[b->corners[i][c]].pinned && !b->hidden[i]) { ++moving; continue; }
            switch (b->codes[i][c]) {
            case ENDS_OK: ++info->held_neighbour; break;
            case ENDS_SERVICE: ++info->held_service; break;
            case ENDS_PROJECTION: ++info->held_projection; break;
            case ENDS_JUMP: ++info->held_jump; break;
            default: ++info->held_reset; break;
            }
        }
        for (c = 0; c < q->corners; ++c)
            if (!b->vertices[b->corners[i][c]].pinned && b->vertices[b->corners[i][c]].floating && !b->hidden[i]) ++info->corners_following;
        info->corners_moving += moving;
        if (moving == q->corners) ++info->polygons_moving;
        for (c = 0; c < q->corners; ++c)
            if (!b->vertices[b->corners[i][c]].pinned && !b->hidden[i] && b->vertices[b->corners[i][c]].run >= 0) ++info->corners_turning;
    }
    info->polygon_count = f->polygon_count;
    battle_aux_plan(b, cur, prev);
    if (!leftovers(b, cur)) { cur->valid = 0; return 0; }
    return 1;
}

/* Integer interpolation that gives each end exactly. */
static int32_t between(int32_t a, int32_t b, uint32_t num, uint32_t den) {
    int64_t d = ((int64_t)b - a) * num;
    return (int32_t)(a + (d >= 0 ? (d + den / 2) / den : -((-d + den / 2) / (int64_t)den)));
}

/* How far a point lies from the segment between two others, squared. */
static double off_line(double x, double y, double ax, double ay, double bx, double by) {
    double dx = bx - ax, dy = by - ay, l = dx * dx + dy * dy, t = 0;
    if (l > 0) { t = ((x - ax) * dx + (y - ay) * dy) / l; t = t < 0 ? 0 : t > 1 ? 1 : t; }
    dx = x - (ax + t * dx); dy = y - (ay + t * dy);
    return dx * dx + dy * dy;
}

static int saturated(const vertex_t *v, uint32_t xy) {
    unsigned e, a;
    for (e = 0; e < 2; ++e)
        for (a = 0; a < 2; ++a)
            if (v->view[e][a] > 32767 || v->view[e][a] < (v->lm ? 0 : -32768)) return 1;
    return low(xy) <= -1024 || low(xy) >= 1023 || high(xy) <= -1024 || high(xy) >= 1023 ||
           low(v->sxy[0]) <= -1024 || low(v->sxy[0]) >= 1023 || high(v->sxy[0]) <= -1024 || high(v->sxy[0]) >= 1023 ||
           low(v->sxy[1]) <= -1024 || low(v->sxy[1]) >= 1023 || high(v->sxy[1]) <= -1024 || high(v->sxy[1]) >= 1023;
}

/* Where a vertex stands at alpha: its view-space position, projected again. */
static uint32_t place(const frame_blend_t *b, const vertex_t *v, uint32_t num, uint32_t den, int32_t view[3]) {
    unsigned a;
    if (v->floating) {
        int32_t x = 0, y = 0, n = v->neighbour_count;
        view[0] = view[1] = view[2] = 0;
        if (num == den) return v->sxy[1];
        for (a = 0; a < v->neighbour_count; ++a) {
            const vertex_t *w = &b->vertices[v->neighbours[a]];
            int32_t at[3];
            uint32_t xy = w->pinned ? w->sxy[1] : place(b, w, num, den, at);
            x += low(xy) - low(w->sxy[1]); y += high(xy) - high(w->sxy[1]);
        }
        x = low(v->sxy[1]) + (x >= 0 ? (x + n / 2) / n : -((-x + n / 2) / n));
        y = high(v->sxy[1]) + (y >= 0 ? (y + n / 2) / n : -((-y + n / 2) / n));
        return (uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16;
    }
    if (v->run >= 0 && num && num < den) turned(b, kept_seen(b, v->age)->motions, v, num, den, view);
    else for (a = 0; a < 3; ++a) view[a] = between(v->view[0][a], v->view[1][a], num, den);
    return frame_blend_project(view, between(v->ofx[0], v->ofx[1], num, den), between(v->ofy[0], v->ofy[1], num, den),
                               (uint32_t)between((int32_t)v->h[0], (int32_t)v->h[1], num, den), v->shift, v->lm);
}

/* The GTE's projection before it drops the fraction: SX and SY as
 * frame_blend_project gives them, plus the part of a pixel the division left. */
static void project_exact(const int32_t view[3], int32_t ofx, int32_t ofy, uint32_t h, uint32_t shift, uint32_t lm, double out[2]) {
    int64_t ir1 = saturate(view[0], lm ? 0 : -32768, 32767), ir2 = saturate(view[1], lm ? 0 : -32768, 32767);
    int64_t depth = shift ? view[2] : asr(view[2], 12);
    uint32_t q = gte_divide(h & 65535u, (uint32_t)saturate(depth, 0, 65535));
    double sx = ((double)q * (double)ir1 + ofx) / 65536.0, sy = ((double)q * (double)ir2 + ofy) / 65536.0;
    out[0] = sx < -1024 ? -1024 : sx > 1023 ? 1023 : sx;
    out[1] = sy < -1024 ? -1024 : sy > 1023 ? 1023 : sy;
}

/* Where place() puts a vertex, to a fraction of a pixel. The game draws each
 * end at the whole pixel the GTE's division rounds down to; the fraction it
 * dropped at each end is taken off in proportion, so that alpha 0 and 1 are
 * still exactly the game's pixels and the motion between them is even. */
static void place_exact(const frame_blend_t *b, const vertex_t *v, uint32_t num, uint32_t den, double out[2]) {
    double a = (double)num / den, e[2][2];
    int32_t view[3];
    unsigned k;
    if (v->floating) {
        double x = 0, y = 0;
        for (k = 0; k < v->neighbour_count; ++k) {
            const vertex_t *w = &b->vertices[v->neighbours[k]];
            double at[2];
            if (w->pinned) continue;
            place_exact(b, w, num, den, at);
            x += at[0] - low(w->sxy[1]); y += at[1] - high(w->sxy[1]);
        }
        out[0] = low(v->sxy[1]) + (v->neighbour_count ? x / v->neighbour_count : 0);
        out[1] = high(v->sxy[1]) + (v->neighbour_count ? y / v->neighbour_count : 0);
        return;
    }
    (void)place(b, v, num, den, view);
    project_exact(view, between(v->ofx[0], v->ofx[1], num, den), between(v->ofy[0], v->ofy[1], num, den),
                  (uint32_t)between((int32_t)v->h[0], (int32_t)v->h[1], num, den), v->shift, v->lm, out);
    for (k = 0; k < 2; ++k) {
        project_exact(v->view[k], v->ofx[k], v->ofy[k], v->h[k], v->shift, v->lm, e[k]);
        e[k][0] -= low(v->sxy[k]); e[k][1] -= high(v->sxy[k]);
    }
    out[0] -= e[0][0] + (e[1][0] - e[0][0]) * a;
    out[1] -= e[0][1] + (e[1][1] - e[0][1]) * a;
}

unsigned frame_blend_fractions(const frame_blend_t *b, uint64_t serial, uint32_t num, uint32_t den, float xy[4][2]) {
    uint64_t i = serial - b->info.first_polygon;
    unsigned c, mask = 0;
    if (serial < b->info.first_polygon || i >= b->info.polygon_count || !den || num > den || b->hidden[i]) return 0;
    if (b->cubic && b->aux && b->aux[i].kind >= AUX_2D_HUD && b->aux[i].kind <= AUX_FX_PARTICLE) {
        double a = (double)num / den;
        for (c = 0; c < b->aux[i].corners; ++c) {
            xy[c][0] = (float)(low(b->aux[i].xy0[c]) + (low(b->aux[i].xy1[c]) - low(b->aux[i].xy0[c])) * a);
            xy[c][1] = (float)(high(b->aux[i].xy0[c]) + (high(b->aux[i].xy1[c]) - high(b->aux[i].xy0[c])) * a);
            mask |= 1u << c;
        }
        return mask;
    }
    for (c = 0; c < 4 && b->corners[i][c] >= 0; ++c) {
        const vertex_t *v = &b->vertices[b->corners[i][c]];
        double at[2];
        if (v->pinned) continue;
        if (num && num < den) place_exact(b, v, num, den, at);
        else {
            /* The ends are the game's own pixels, exactly. */
            int32_t view[3];
            uint32_t whole = place(b, v, num, den, view);
            at[0] = low(whole); at[1] = high(whole);
        }
        xy[c][0] = (float)at[0]; xy[c][1] = (float)at[1];
        mask |= 1u << c;
    }
    return mask;
}

unsigned frame_blend_precise(const frame_blend_t *b, uint64_t serial, uint32_t num, uint32_t den, float xy[4][2], float depth[4]) {
    uint64_t i = serial - b->info.first_polygon;
    unsigned c, mask = 0;
    if (serial < b->info.first_polygon || i >= b->info.polygon_count || !den || num > den || b->hidden[i]) return 0;
    for (c = 0; c < 4 && b->corners[i][c] >= 0; ++c) {
        const vertex_t *v = &b->vertices[b->corners[i][c]];
        int32_t view[3];
        int64_t z;
        double at[2];
        if (v->pinned || v->floating) continue;
        (void)place(b, v, num, den, view);
        project_exact(view, between(v->ofx[0], v->ofx[1], num, den), between(v->ofy[0], v->ofy[1], num, den),
                      (uint32_t)between((int32_t)v->h[0], (int32_t)v->h[1], num, den), v->shift, v->lm, at);
        /* SZ as the GTE takes it, before it saturates. */
        z = v->shift ? view[2] : asr(view[2], 12);
        xy[c][0] = (float)at[0]; xy[c][1] = (float)at[1];
        depth[c] = z > 0 && z <= 65535 ? (float)z : 0;
        mask |= 1u << c;
    }
    return mask;
}

unsigned frame_blend_leftovers(const frame_blend_t *b) { return (unsigned)b->leftover_count; }

unsigned frame_blend_leftover(const frame_blend_t *b, unsigned index, uint32_t num, uint32_t den, uint32_t words[12]) {
    const leftover_t *l;
    unsigned op, corners, c, k = 1, n;
    uint32_t xy[4];
    if (index >= b->leftover_count || !den || num >= den) return 0;
    l = &b->leftovers[index];
    op = l->words[0] >> 24; corners = (op & 8) ? 4 : 3;
    n = 1 + corners * (1u + ((op & 4) ? 1u : 0u)) + ((op & 16) ? corners - 1 : 0);
    memcpy(words, l->words, sizeof(l->words));
    for (c = 0; c < corners; ++c) {
        const vertex_t *v = &b->vertices[l->vertex[c]];
        int32_t view[3];
        if (c && (op & 16)) ++k;
        words[k++] = xy[c] = place(b, v, num, den, view);
        if (l->facing) {
            int64_t z = v->shift ? view[2] : asr(view[2], 12);
            if (b->cubic && (kept_seen(b, 0)->tag & 0xffffu) == 3u) {
                if (z <= 16) return 0;
            } else {
                int64_t h = (int64_t)(between((int32_t)v->h[0], (int32_t)v->h[1], num, den) & 65535u);
                if (h >= saturate(z, 0, 65535) * 2) return 0;
            }
        }
        if (op & 4) ++k;
    }
    if (l->facing && facing(xy) != l->facing) return 0;
    return n;
}

unsigned frame_blend_leftover_precise(const frame_blend_t *b, unsigned index, uint32_t num, uint32_t den,
                                      float xy[4][2], float depth[4]) {
    const leftover_t *l;
    unsigned c, corners;
    if (index >= b->leftover_count || !den || num >= den) return 0;
    l = &b->leftovers[index];
    corners = (l->words[0] & 0x08000000u) ? 4 : 3;
    for (c = 0; c < corners; ++c) {
        const vertex_t *v = &b->vertices[l->vertex[c]];
        int32_t view[3];
        int64_t z;
        double at[2];
        (void)place(b, v, num, den, view);
        project_exact(view, between(v->ofx[0], v->ofx[1], num, den), between(v->ofy[0], v->ofy[1], num, den),
                      (uint32_t)between((int32_t)v->h[0], (int32_t)v->h[1], num, den), v->shift, v->lm, at);
        z = v->shift ? view[2] : asr(view[2], 12);
        xy[c][0] = (float)at[0]; xy[c][1] = (float)at[1];
        depth[c] = z > 0 && z <= 65535 ? (float)z : 0;
    }
    return (1u << corners) - 1;
}

uint32_t frame_blend_leftover_order(const frame_blend_t *b, unsigned index,
                                    uint32_t *draw_mode, uint32_t *texture_window) {
    if (!b || index >= b->leftover_count) return 0;
    if (draw_mode) *draw_mode = b->leftovers[index].draw_mode;
    if (texture_window) *texture_window = b->leftovers[index].texture_window;
    return b->leftovers[index].before_polygon;
}

/* Incoming terrain is the other half of the same mesh: its newest packet
 * does not make its back face visible earlier in the interval. */
int frame_blend_visible(const frame_blend_t *b, uint64_t serial, uint32_t num, uint32_t den) {
    uint64_t i = serial - b->info.first_polygon;
    const frame_identity_polygon_t *q;
    uint32_t xy[4];
    if (serial < b->info.first_polygon || i >= b->info.polygon_count || !den || num >= den) return 1;
    q = &kept_seen(b, 0)->polygons[i];
    if (!terrain(b, q, 0)) return 1;
    memcpy(xy, q->xy, sizeof(xy));
    frame_blend_polygon(b, serial, num, den, xy, NULL);
    return facing(xy) == facing(q->xy);
}

unsigned frame_blend_polygon(const frame_blend_t *b, uint64_t serial, uint32_t num, uint32_t den,
                             uint32_t xy[4], frame_blend_check_t *check) {
    uint64_t i = serial - b->info.first_polygon;
    unsigned c, mask = 0, corners = 0;
    int32_t at[4][3];
    const vertex_t *vs[4];
    if (serial < b->info.first_polygon || i >= b->info.polygon_count || !den || num > den || b->hidden[i]) return 0;
    if (b->cubic && b->aux && b->aux[i].kind >= AUX_2D_HUD && b->aux[i].kind <= AUX_FX_PARTICLE) {
        for (c = 0; c < b->aux[i].corners; ++c) {
            int32_t x = between(low(b->aux[i].xy0[c]), low(b->aux[i].xy1[c]), num, den);
            int32_t y = between(high(b->aux[i].xy0[c]), high(b->aux[i].xy1[c]), num, den);
            xy[c] = ((uint32_t)x & 65535u) | (uint32_t)y << 16;
            mask |= 1u << c;
        }
        return mask;
    }
    for (c = 0; c < 4; ++c) {
        const vertex_t *v;
        int32_t *view = at[c];
        unsigned a;
        if (b->corners[i][c] < 0) break;
        ++corners;
        v = vs[c] = &b->vertices[b->corners[i][c]];
        if (v->pinned) continue;
        mask |= 1u << c;
        xy[c] = place(b, v, num, den, view);
        if (!check || v->floating || saturated(v, xy[c])) continue;
        /* A straight line in view space is a straight line on screen, unless
         * the GTE saturates IR or SXY on the way: far off screen, where its
         * own frames are not on a line either. A corner that turns with its
         * part leaves that line, but by no more than an arc of at most half a
         * turn between its ends leaves its chord, plus its turn about its own
         * part's origin. */
        {
            double x = low(xy[c]), y = high(xy[c]), x0 = low(v->sxy[0]), y0 = high(v->sxy[0]), x1 = low(v->sxy[1]), y1 = high(v->sxy[1]);
            double limit = 2;
            if (v->run >= 0) {
                const kept_t *k = kept_seen(b, v->age);
                double reach = 0, depth = v->shift ? v->view[1][2] : v->view[1][2] / 4096.0;
                int32_t r = v->run;
                unsigned n = 0;
                /* Its farthest distance from the origin of a part that carries
                 * it, on screen at the end. */
                for (; r >= 0 && n < 64; r = k->motions[r].parent, ++n) {
                    double d = 0;
                    for (a = 0; a < 3; ++a) d += (v->view[1][a] - k->motions[r].t[1][a]) * (v->view[1][a] - k->motions[r].t[1][a]);
                    if (d > reach) reach = d;
                }
                if (depth > 0) reach = root(reach) * (v->h[1] & 65535u) / depth;
                limit += root((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0)) / 2 + reach;
            }
            if (off_line(x, y, x0, y0, x1, y1) > limit * limit) ++check->stray;
        }
    }
    for (c = 0; c < corners; ++c) if (vs[c]->floating) break;
    if (check && mask && mask == (1u << corners) - 1 && c == corners) {
        /* A part neither shrinks nor grows between its two ends: each edge in
         * view space stays within a tenth of its lengths at the two ends. */
        static const unsigned triangle[3][2] = {{0, 1}, {1, 2}, {2, 0}}, quad[4][2] = {{0, 1}, {1, 3}, {3, 2}, {2, 0}};
        unsigned e, resized = 0;
        ++check->polygons;
        for (e = 0; e < corners; ++e) {
            unsigned u = corners == 4 ? quad[e][0] : triangle[e][0], w = corners == 4 ? quad[e][1] : triangle[e][1], a;
            double l = 0, l0 = 0, l1 = 0, lo, hi;
            for (a = 0; a < 3; ++a) {
                double d = (double)at[u][a] - at[w][a], d0 = (double)vs[u]->view[0][a] - vs[w]->view[0][a],
                       d1 = (double)vs[u]->view[1][a] - vs[w]->view[1][a];
                l += d * d; l0 += d0 * d0; l1 += d1 * d1;
            }
            l = root(l); l0 = root(l0); l1 = root(l1);
            lo = l0 < l1 ? l0 : l1; hi = l0 < l1 ? l1 : l0;
            if (l < lo * 0.9 - 2 || l > hi * 1.1 + 2) resized = 1;
        }
        check->resized += resized;
    }
    return mask;
}

unsigned frame_blend_colours(const frame_blend_t *b, uint64_t serial, uint32_t num, uint32_t den, uint32_t colours[4]) {
    const kept_t *cur = kept_seen(b, 0), *prev = kept_seen(b, 1);
    uint64_t i = serial - b->info.first_polygon;
    const uint32_t *from, *to;
    unsigned c, a, mask = 0, op;
    if (serial < b->info.first_polygon || i >= b->info.polygon_count || !den || num > den) return 0;
    /* Unmatched semi-transparent battle FX keep their full recorded colour so
     * steady auras/beams never strobe at 15 Hz; Vulkan's residual optical-flow
     * morph layer handles their smooth temporal transitions instead. */
    if (b->before[i] < 0 ||
        cur->polygons[i].age[0] > 1 || kept_seen(b, cur->polygons[i].age[0])->reason != FRAME_BLEND_KEPT) return 0;
    op = cur->polygons[i].opcode;
    from = prev->colours[b->before[i]]; to = cur->colours[i];
    /* Raw textures ignore the colour; a change of blending mode between the
     * two (semi-transparency on a textured polygon) cannot be drawn between. */
    if (!prev->coloured[b->before[i]] || ((op & 4) && ((op & 1) || ((prev->pages[b->before[i]] ^ cur->pages[i]) & 0x60u))))
        return 0;
    for (c = 0; c < cur->polygons[i].corners; ++c) {
        uint32_t out = 0;
        if (from[c] == to[c]) { colours[c] = to[c]; continue; }
        for (a = 0; a < 24; a += 8)
            out |= (uint32_t)between((int32_t)((from[c] >> a) & 255u), (int32_t)((to[c] >> a) & 255u), num, den) << a;
        colours[c] = out;
        mask |= 1u << c;
    }
    return mask;
}

/* Endpoint ground covers faces that neither endpoint submitted. Keep the
 * packet's material state; presentation restores its state after this pass. */
unsigned frame_blend_ground(const frame_blend_t *b, unsigned i, uint32_t num, uint32_t den, uint32_t words[14]) {
    const kept_t *k = kept_seen(b, 0);
    unsigned n;
    if (!num || !den || num >= den || b->info.reason != FRAME_BLEND_KEPT ||
        i >= k->polygon_count || !k->coloured[i] || !(k->tag & FRAME_IDENTITY_POINTS) ||
        (k->polygons[i].opcode & 2)) return 0;
    /* Triangles and quads, flat or Gouraud, textured or untextured use the
     * same net. Model translations and translucent faces cannot be ground. */
    const frame_identity_polygon_t *q = &k->polygons[i];
    if (q->corners != 3 && q->corners != 4) return 0;
    for (unsigned c = 0; c < q->corners; ++c) {
        if (q->state[c] != FRAME_IDENTITY_LINKED || q->age[c] > 2 || q->projection[c] < 0) return 0;
        const kept_t *at = kept_seen(b, q->age[c]);
        if ((size_t)q->projection[c] >= at->projection_count ||
            !zero_translation(at, at->projections[q->projection[c]].run)) return 0;
    }
    words[0] = 0xe1000000u | k->draw_modes[i];
    words[1] = 0xe2000000u | k->texture_windows[i];
    n = 1 + q->corners * (1 + !!(q->opcode & 4)) + (q->corners - 1) * !!(q->opcode & 16);
    memcpy(words + 2, k->packets[i], n * sizeof(*words));
    return n + 2;
}

/* Speculative lookahead (Component A): supply frame N+1 so active SQUAD and
 * Hermite splines receive exact future tangents (qb, t_m1) with zero added lag. */
int frame_blend_lookahead(frame_blend_t *b, const frame_identity_frame_t *future) {
    kept_t *cur, *prev;
    size_t i, j, k;
    if (!b) return 0;
    if (!future) { b->future.valid = 0; return 1; }
    if (!b->cubic) return 1;
    cur = kept_at(b, 0); prev = kept_at(b, 1);
    if (!cur->valid || cur->reason != FRAME_BLEND_KEPT || !cur->motions) return 1;
    if (!keep(&b->future, future)) { b->future.valid = 0; return 0; }
    for (i = 0; i < cur->run_count; ++i) {
        motion_t *mo = &cur->motions[i];
        const motion_t *prev_mo = NULL;
        const frame_identity_run_t *r = &cur->runs[i];
        int32_t fut_idx = -1;
        double fm[3][3], ft[3], rot0[3][3], p0[3][3], rot1[3][3], p1[3][3], delta[3][3], next_turn[4];
        unsigned x, y;
        if (mo->kind != MOTION_TURN || mo->unwrapped || mo->relative) continue;
        /* Match run i in cur to a unique run with identical key in future. */
        for (j = 0; j < b->future.run_count; ++j) {
            const frame_identity_run_t *fr = &b->future.runs[j];
            if (fr->key != r->key || fr->count != r->count) continue;
            if (fr->previous == (int32_t)i) { fut_idx = (int32_t)j; break; }
            if (fut_idx < 0) fut_idx = (int32_t)j;
            else { fut_idx = -1; break; }
        }
        if (fut_idx < 0) continue;
        setup_transform(&b->future.setups[b->future.runs[fut_idx].setup], fm, ft);
        if (!polar(mo->m[1], rot0, p0) || !polar(fm, rot1, p1)) continue;
        if ((matrix_determinant(mo->m[1]) < 0) != (matrix_determinant(fm) < 0)) continue;
        for (x = 0; x < 3; ++x)
            for (y = 0; y < 3; ++y)
                delta[x][y] = rot0[0][x] * rot1[0][y] + rot0[1][x] * rot1[1][y] + rot0[2][x] * rot1[2][y];
        quaternion(delta, next_turn);
        if (next_turn[0] < TURN_COSINE) continue;
        if (prev && prev->valid && prev->motions && r->previous >= 0 && (size_t)r->previous < prev->run_count)
            prev_mo = &prev->motions[r->previous];
        motion_build_cubic(mo, prev_mo, ft, next_turn);
        for (k = 0; k < MOTION_CACHE; ++k) mo->den[k] = 0;
    }
    return 1;
}

int frame_blend_bone_at(const frame_blend_t *b, uint32_t run, uint8_t age,
                        uint32_t num, uint32_t den, float m[3][3], float t[3]) {
    const kept_t *k;
    double dm[3][3], dt[3];
    unsigned x, y;
    if (!b || !den || num > den || age >= KEPT_SLOTS) return 0;
    k = kept_seen(b, age);
    if (!k->valid || !k->motions || run >= k->run_count || k->motions[run].kind == MOTION_NONE) return 0;
    motion_at(b, k->motions, run, age, num, den, dm, dt, 0);
    for (x = 0; x < 3; ++x) {
        for (y = 0; y < 3; ++y) m[x][y] = (float)dm[x][y];
        t[x] = (float)dt[x];
    }
    return 1;
}

int frame_blend_is_residual(const frame_blend_t *b, uint64_t serial) {
    uint64_t i;
    unsigned c;
    const kept_t *cur;
    const frame_identity_polygon_t *q;
    if (!b || serial < b->info.first_polygon) return 0;
    i = serial - b->info.first_polygon;
    if (i >= b->info.polygon_count || b->hidden[i]) return 0;
    cur = kept_seen(b, 0);
    if (!cur->valid || (cur->tag & 0xffffu) != 3u) return 0;
    q = &cur->polygons[i];
    /* Never tag 3D projected meshes (characters, bosses, GF storm clouds,
     * wings, floors) for 2D image-space optical flow: coarse bounding rects
     * over 3D clouds/actors produce hard rectangular seams and background
     * ghosting. */
    if (b->corners[i][0] >= 0) return 0;
    /* Cleanly-tracked 2D HUD or particles are NOT residual. */
    if (b->cubic && b->aux) {
        if (b->aux[i].kind == AUX_FX_FLASH) return 1;
        if (b->aux[i].kind >= AUX_2D_HUD && b->aux[i].kind <= AUX_FX_PARTICLE) return 0;
    }
    /* Non-projected semi-transparent 2D battle FX billboards, excluding
     * bottom-screen battle UI windows and full-screen transition wipes. */
    if (q->opcode & 2u) {
        int x0 = low(q->xy[0]), x1 = x0, y0 = high(q->xy[0]), y1 = y0;
        for (c = 1; c < q->corners; ++c) {
            int x = low(q->xy[c]), y = high(q->xy[c]);
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
        if (!(q->opcode & 4u) && b->screen[1] > 0) {
            if (y0 >= (b->screen[1] * 65) / 100 && (x1 - x0) >= 48) return 0;
            if ((x1 - x0) >= 160 && (y1 - y0) <= 4) return 0;
        }
        return (x1 - x0) <= 240 && (y1 - y0) <= 180;
    }
    return 0;
}
