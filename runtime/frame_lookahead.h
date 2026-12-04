#ifndef FF8_FRAME_LOOKAHEAD_H
#define FF8_FRAME_LOOKAHEAD_H
/* Speculative Shadow-CPU Lookahead (Component A):
 * Runs an isolated, read-only shadow clone of the guest CPU + HW forward by
 * one game frame (typically 4 VBlanks in FF8 battle) to capture:
 *   1. The exact upcoming frame interval (eliminating 4/5/6 VBlank holds/skips),
 *   2. Frame N+1's GTE transform runs & projections, fed into frame_blend_lookahead
 *      so SQUAD cubic rotation splines and Hermite translation splines receive
 *      exact future tangents with zero added presentation latency.
 *
 * Strictly presentation-only: never writes to the real guest cpu_t/hw/RAM,
 * never touches host audio/CD-ROM/memory-card I/O, and aborts cleanly on any
 * unsafe boundary or budget limit (100% RetroAchievements-safe). */
#include <stddef.h>
#include <stdint.h>
#include "cpu.h"
#include "frame_identity.h"

typedef struct frame_lookahead frame_lookahead_t;

typedef struct {
    uint64_t attempts;
    uint64_t hits;
    uint64_t aborts;
    uint64_t invalidations;
    uint64_t last_interval;
    uint64_t last_projections;
} frame_lookahead_stats_t;

frame_lookahead_t *frame_lookahead_create(void);
void frame_lookahead_destroy(frame_lookahead_t *);

/* Reset cached speculation (e.g., on input change, scene switch, or state load). */
void frame_lookahead_invalidate(frame_lookahead_t *);

/* Returns 1 if real_cpu is at a clean boundary safe to snapshot & speculate. */
int frame_lookahead_can_speculate(const cpu_t *real_cpu);

/* Snapshot real_cpu (read-only) and speculatively execute the shadow clone
 * forward up to max_vblanks (e.g., 6) and max_instructions (e.g., 3000000)
 * until the shadow GPU changes GP1(05h) display start.
 * Returns 1 when a complete future frame (N+1) was captured, 0 if aborted or
 * skipped (leaving real_cpu completely untouched in all cases). */
int frame_lookahead_speculate(frame_lookahead_t *, const cpu_t *real_cpu,
                              uint64_t frame_number, uint32_t tag,
                              unsigned max_vblanks, uint64_t max_instructions);

/* The captured future frame (valid after a successful speculate() until the
 * next speculate() or invalidate()), or NULL when none is valid. */
const frame_identity_frame_t *frame_lookahead_frame(const frame_lookahead_t *);

/* Exact VBlanks elapsed in the shadow until the next display-start swap (0 if
 * no valid prediction). */
uint64_t frame_lookahead_interval(const frame_lookahead_t *);

frame_lookahead_stats_t frame_lookahead_stats(const frame_lookahead_t *);

#endif
