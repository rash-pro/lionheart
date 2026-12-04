#ifndef FF8_FRAME_SKELETON_H
#define FF8_FRAME_SKELETON_H
/* Battle Skeleton X-Ray & Procedural Secondary Motion (Component B):
 * Combines read-only battle RAM actor telemetry with persistent multi-frame
 * GTE skeleton clustering to provide:
 *   1. Persistent actor/bone hierarchy tracking (root, limb, terminal/leaf),
 *   2. Critically-damped spring-damper follow-through on terminal/leaf bones
 *      (hair, chains, ribbons, capes, weapon tips) driven by parent acceleration,
 *   3. Subtle 60/144Hz micro-breathing on stationary battle torsos,
 *   4. Smooth interpolated bone matrices fed into both PS1 polygons (via
 *      frame_blend_bone_hook) and HD 3D .glb models (hd_models.cpp).
 *
 * Strictly presentation-only: never writes to guest RAM (100% RA-safe). */
#include <stdint.h>
#include "frame_identity.h"

typedef struct frame_skeleton frame_skeleton_t;

typedef struct {
    uint16_t mode;             /* FF8_MODE (3 = battle) */
    uint8_t active_party;      /* active party slots (0..3) */
    uint8_t active_enemies;    /* active enemy slots (0..4) */
    uint16_t party_atb[3];     /* read-only ATB gauges for phase/readiness */
    uint16_t party_hp[3];      /* read-only current HP */
} frame_battle_telemetry_t;

typedef struct {
    uint64_t frames;
    uint32_t actors;
    uint32_t bones;
    uint32_t leaf_bones;
    uint64_t secondary_applied;
} frame_skeleton_stats_t;

frame_skeleton_t *frame_skeleton_create(void);
void frame_skeleton_destroy(frame_skeleton_t *);
void frame_skeleton_reset(frame_skeleton_t *);

/* Enable or disable procedural secondary motion (default: enabled). */
void frame_skeleton_secondary(frame_skeleton_t *, int on);

/* Supply read-only battle RAM telemetry for the upcoming frame. */
void frame_skeleton_telemetry(frame_skeleton_t *, const frame_battle_telemetry_t *);

/* Ingest an identity frame, update persistent skeleton hierarchy & bone
 * kinematics (velocity, acceleration, spring-damper states). */
int frame_skeleton_update(frame_skeleton_t *, const frame_identity_frame_t *);

/* Bone transform hook compatible with frame_blend_bone_hook_t: applies
 * secondary spring-damper follow-through and battle micro-breathing cleanly
 * inside 0 < alpha < 1 while leaving exact endpoints untouched. */
int frame_skeleton_bone_hook(void *context, uint32_t run, uint8_t age,
                             uint32_t num, uint32_t den,
                             double m[3][3], double t[3]);

frame_skeleton_stats_t frame_skeleton_stats(const frame_skeleton_t *);

#endif
