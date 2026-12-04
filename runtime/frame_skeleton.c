#include "frame_skeleton.h"
#include <stdlib.h>
#include <string.h>

enum {
    SKEL_MAX_RUNS = 512,
    SKEL_HIST_SLOTS = 2,
    SKEL_SPRING_TABLE = 1024
};

typedef struct {
    uint64_t key;
    uint32_t used;
    double prev_t[3];
    double vel[3];
    double accel[3];
    double spring_pos[3];
    double spring_vel[3];
    uint64_t last_frame;
} spring_entry_t;

typedef struct {
    int32_t parent;
    uint8_t child_count;
    uint8_t is_leaf;
    uint8_t is_root;
    uint8_t active;
    uint64_t key;
    double t[3];
    double spring_delta[3];    /* rotational sway / follow-through offset in view units */
    double breath_amp;         /* subtle vertical breathing amplitude in view units */
} bone_info_t;

struct frame_skeleton {
    int secondary_enabled;
    frame_battle_telemetry_t telemetry;
    int have_telemetry;
    uint64_t frame_counter;
    /* Per-age (0=cur, 1=prev) bone metadata for active runs. */
    bone_info_t *bones[SKEL_HIST_SLOTS];
    size_t bone_count[SKEL_HIST_SLOTS];
    size_t bone_capacity[SKEL_HIST_SLOTS];
    unsigned latest;
    /* Persistent spring-damper states keyed by run model-space hash. */
    spring_entry_t springs[SKEL_SPRING_TABLE];
    frame_skeleton_stats_t stats;
};

static double skel_root(double x) {
    double r = x > 1 ? x : 1, n;
    unsigned i;
    if (x <= 0) return 0;
    for (i = 0; i < 64; ++i) {
        n = 0.5 * (r + x / r);
        if (n >= r) break;
        r = n;
    }
    return r;
}

static double skel_clamp(double v, double lo, double hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

/* Smooth deterministic sine approximation on [0, 1) phase, zero libm. */
static double skel_sin_phase(double phase) {
    double p = phase - (double)(int64_t)phase;
    double x, s;
    if (p < 0) p += 1.0;
    /* Map [0,1) -> [-1, 1] triangle-like parabolic sine (Bhaskara / quadratic). */
    if (p < 0.5) {
        x = p * 4.0 - 1.0; /* [-1, 1] */
        s = 1.0 - x * x;
    } else {
        x = (p - 0.5) * 4.0 - 1.0;
        s = -(1.0 - x * x);
    }
    return s;
}

static spring_entry_t *spring_find(frame_skeleton_t *sk, uint64_t key, int create) {
    size_t slot = (size_t)((key * UINT64_C(0x9e3779b97f4a7c15)) >> 54) & (SKEL_SPRING_TABLE - 1);
    size_t i, empty = SKEL_SPRING_TABLE, oldest = slot;
    uint64_t oldest_frame = UINT64_MAX;
    for (i = 0; i < 16; ++i) {
        size_t at = (slot + i) & (SKEL_SPRING_TABLE - 1);
        spring_entry_t *e = &sk->springs[at];
        if (e->used && e->key == key) return e;
        if (!e->used && empty == SKEL_SPRING_TABLE) empty = at;
        if (e->used && e->last_frame < oldest_frame) { oldest_frame = e->last_frame; oldest = at; }
    }
    if (!create) return NULL;
    {
        spring_entry_t *e = &sk->springs[empty < SKEL_SPRING_TABLE ? empty : oldest];
        memset(e, 0, sizeof(*e));
        e->key = key;
        e->used = 1;
        return e;
    }
}

static void setup_origin(const frame_identity_setup_t *s, double t[3]) {
    double unit = s->shift ? 1.0 : 4096.0;
    unsigned k;
    for (k = 0; k < 3; ++k) t[k] = (double)s->translation[k] * unit;
}

static double dist3(const double a[3], const double b[3]) {
    double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return skel_root(dx * dx + dy * dy + dz * dz);
}

frame_skeleton_t *frame_skeleton_create(void) {
    frame_skeleton_t *sk = calloc(1, sizeof(*sk));
    if (sk) sk->secondary_enabled = 1;
    return sk;
}

void frame_skeleton_destroy(frame_skeleton_t *sk) {
    unsigned i;
    if (!sk) return;
    for (i = 0; i < SKEL_HIST_SLOTS; ++i) free(sk->bones[i]);
    free(sk);
}

void frame_skeleton_reset(frame_skeleton_t *sk) {
    unsigned i;
    if (!sk) return;
    for (i = 0; i < SKEL_HIST_SLOTS; ++i) sk->bone_count[i] = 0;
    memset(sk->springs, 0, sizeof(sk->springs));
    sk->have_telemetry = 0;
    sk->stats.actors = sk->stats.bones = sk->stats.leaf_bones = 0;
}

void frame_skeleton_secondary(frame_skeleton_t *sk, int on) {
    if (sk) sk->secondary_enabled = on != 0;
}

void frame_skeleton_telemetry(frame_skeleton_t *sk, const frame_battle_telemetry_t *t) {
    if (!sk || !t) return;
    sk->telemetry = *t;
    sk->have_telemetry = 1;
}

int frame_skeleton_update(frame_skeleton_t *sk, const frame_identity_frame_t *f) {
    size_t i, j;
    unsigned k;
    bone_info_t *cur;
    int is_battle;
    if (!sk || !f) return 0;
    sk->latest = (sk->latest + 1) % SKEL_HIST_SLOTS;
    ++sk->frame_counter;
    ++sk->stats.frames;
    is_battle = ((f->tag & 0xffffu) == 3u) || (sk->have_telemetry && sk->telemetry.mode == 3u);
    if (f->run_count > sk->bone_capacity[sk->latest]) {
        size_t cap = f->run_count < 64 ? 64 : f->run_count * 2;
        bone_info_t *p = realloc(sk->bones[sk->latest], cap * sizeof(*p));
        if (!p) { sk->bone_count[sk->latest] = 0; return 0; }
        sk->bones[sk->latest] = p;
        sk->bone_capacity[sk->latest] = cap;
    }
    cur = sk->bones[sk->latest];
    sk->bone_count[sk->latest] = f->run_count;
    if (!f->run_count) return 1;
    memset(cur, 0, f->run_count * sizeof(*cur));

    /* 1. Extract bone origins and cluster nearby bones into persistent trees. */
    for (i = 0; i < f->run_count; ++i) {
        const frame_identity_run_t *r = &f->runs[i];
        cur[i].parent = -1;
        cur[i].key = r->key;
        if (r->setup < f->setup_count && r->previous >= 0) {
            const frame_identity_setup_t *s = &f->setups[r->setup];
            /* Ignore zero-translation terrain runs. */
            if (s->translation[0] || s->translation[1] || s->translation[2]) {
                setup_origin(s, cur[i].t);
                cur[i].active = 1;
            }
        }
    }

    /* Infer parent-child links inside each actor cluster: a bone's parent is
     * the nearest earlier active run within typical PS1 limb distance (<= 220
     * view units, weighted by draw order). */
    for (i = 0; i < f->run_count; ++i) {
        double best = 220.0;
        if (!cur[i].active) continue;
        for (j = i; j-- > 0 && i - j <= 24;) {
            double d;
            if (!cur[j].active) continue;
            d = dist3(cur[i].t, cur[j].t);
            if (d > 0.5 && d < best) { best = d; cur[i].parent = (int32_t)j; }
        }
        if (cur[i].parent >= 0) ++cur[cur[i].parent].child_count;
    }

    /* 2. Classify roots & terminal leaf bones, and step critically-damped
     * spring-damper physics on leaf bones driven by bone acceleration! */
    sk->stats.actors = 0;
    sk->stats.bones = 0;
    sk->stats.leaf_bones = 0;
    for (i = 0; i < f->run_count; ++i) {
        spring_entry_t *sp;
        double speed2 = 0;
        if (!cur[i].active) continue;
        ++sk->stats.bones;
        if (cur[i].parent < 0) {
            cur[i].is_root = 1;
            if (cur[i].child_count >= 1) ++sk->stats.actors;
        } else if (cur[i].child_count == 0) {
            cur[i].is_leaf = 1;
            ++sk->stats.leaf_bones;
        }
        sp = spring_find(sk, cur[i].key, 1);
        if (!sp) continue;
        if (sp->last_frame + 1 == sk->frame_counter) {
            double new_vel[3];
            for (k = 0; k < 3; ++k) {
                new_vel[k] = cur[i].t[k] - sp->prev_t[k];
                sp->accel[k] = new_vel[k] - sp->vel[k];
                sp->vel[k] = new_vel[k];
                speed2 += new_vel[k] * new_vel[k];
            }
            if (cur[i].is_leaf) {
                /* Critically-damped 2nd-order spring-damper driven by inertial
                 * reaction (-accel * gain), clamped for clean joint integrity. */
                const double stiffness = 0.28, damping = 0.72, gain = 0.18;
                for (k = 0; k < 3; ++k) {
                    double force = -sp->accel[k] * gain - stiffness * sp->spring_pos[k] - damping * sp->spring_vel[k];
                    sp->spring_vel[k] = skel_clamp(sp->spring_vel[k] + force, -12.0, 12.0);
                    sp->spring_pos[k] = skel_clamp(sp->spring_pos[k] + sp->spring_vel[k], -14.0, 14.0);
                    cur[i].spring_delta[k] = sp->spring_pos[k];
                }
            }
        } else {
            for (k = 0; k < 3; ++k) {
                sp->vel[k] = sp->accel[k] = sp->spring_pos[k] = sp->spring_vel[k] = 0;
            }
        }
        for (k = 0; k < 3; ++k) sp->prev_t[k] = cur[i].t[k];
        sp->last_frame = sk->frame_counter;

        /* Subtle 60Hz idle breathing on stationary battle roots/torsos. */
        if (is_battle && cur[i].is_root && cur[i].child_count >= 1 && speed2 < 4.0) {
            double depth = cur[i].t[2] > 64.0 ? cur[i].t[2] : 64.0;
            cur[i].breath_amp = skel_clamp(depth * 0.0018, 0.5, 4.0);
        }
    }
    return 1;
}

int frame_skeleton_bone_hook(void *context, uint32_t run, uint8_t age,
                             uint32_t num, uint32_t den,
                             double m[3][3], double t[3]) {
    frame_skeleton_t *sk = context;
    unsigned slot, x, y;
    const bone_info_t *b;
    double a, env;
    if (!sk || !sk->secondary_enabled || !den || num == 0 || num >= den || age >= SKEL_HIST_SLOTS)
        return 0;
    slot = (sk->latest + SKEL_HIST_SLOTS - age) % SKEL_HIST_SLOTS;
    if (run >= sk->bone_count[slot]) return 0;
    b = &sk->bones[slot][run];
    if (!b->active) return 0;
    a = (double)num / (double)den;
    /* Smooth zero-at-endpoints bridge envelope: guarantees pixel-exact frames
     * at alpha=0 and alpha=1 while adding organic life in between. */
    env = 4.0 * a * (1.0 - a);
    if (b->is_leaf) {
        double mag = b->spring_delta[0] * b->spring_delta[0] +
                     b->spring_delta[1] * b->spring_delta[1] +
                     b->spring_delta[2] * b->spring_delta[2];
        if (mag > 1e-4) {
            /* Pure orthonormal rotation around the anchored joint origin t[3]:
             * keeps limbs, weapons, and hair welded to their parent joint with
             * zero stretching or seam detachment. */
            double wx = skel_clamp(-b->spring_delta[1] * 0.008, -0.07, 0.07) * env;
            double wy = skel_clamp( b->spring_delta[0] * 0.008, -0.07, 0.07) * env;
            double wz = skel_clamp((b->spring_delta[0] - b->spring_delta[2]) * 0.004, -0.05, 0.05) * env;
            double qw = 1.0, qx = wx * 0.5, qy = wy * 0.5, qz = wz * 0.5;
            double inv = skel_root(qw * qw + qx * qx + qy * qy + qz * qz);
            double r[3][3], out[3][3];
            if (inv > 1e-9) {
                qw /= inv; qx /= inv; qy /= inv; qz /= inv;
                r[0][0] = 1.0 - 2.0 * (qy * qy + qz * qz);
                r[0][1] = 2.0 * (qx * qy - qw * qz);
                r[0][2] = 2.0 * (qx * qz + qw * qy);
                r[1][0] = 2.0 * (qx * qy + qw * qz);
                r[1][1] = 1.0 - 2.0 * (qx * qx + qz * qz);
                r[1][2] = 2.0 * (qy * qz - qw * qx);
                r[2][0] = 2.0 * (qx * qz - qw * qy);
                r[2][1] = 2.0 * (qy * qz + qw * qx);
                r[2][2] = 1.0 - 2.0 * (qx * qx + qy * qy);
                for (x = 0; x < 3; ++x)
                    for (y = 0; y < 3; ++y)
                        out[x][y] = r[x][0] * m[0][y] + r[x][1] * m[1][y] + r[x][2] * m[2][y];
                memcpy(m, out, sizeof(out));
                ++sk->stats.secondary_applied;
                return 1;
            }
        }
    }
    if (b->breath_amp > 0.0) {
        double phase = ((double)sk->frame_counter + a) / 28.0;
        t[1] += skel_sin_phase(phase) * b->breath_amp * env;
        ++sk->stats.secondary_applied;
        return 1;
    }
    return 0;
}

frame_skeleton_stats_t frame_skeleton_stats(const frame_skeleton_t *sk) {
    frame_skeleton_stats_t z;
    memset(&z, 0, sizeof(z));
    return sk ? sk->stats : z;
}
