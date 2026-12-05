#ifndef FF8_FRAME_BLEND_H
#define FF8_FRAME_BLEND_H
/* Frame blending: where each polygon of a game frame stands at a fraction
 * between that frame and the one before, from what the frame identity service
 * says about them (docs/frame-blend.md).
 *
 * A polygon corner the service linked to a projection moves from where that
 * projection's vertex stood in the frame before to where it stands now. Its
 * view-space position (the GTE's MAC1-3) is interpolated, along its transform
 * run's turn where the run is a rigid part that turns and on a straight line
 * otherwise, and projected again with the GTE's own equations, so a vertex
 * shared by several polygons gets one position and nothing cracks, and the
 * two ends of the interval are exactly the screen positions the game
 * computed. Colours follow the same polygon a game frame earlier. Everything else stays where
 * the newer frame has it: corners of polygons with any corner held, and every
 * corner at the position of such a corner on a polygon joined to it by shared
 * edges, so that a moving polygon never leaves a gap against a held one; and
 * whole polygons that would otherwise stretch between held corners and
 * corners that move far.
 *
 * A frame gives no history to blend from after the service's own resets
 * (the first frame, a gap, an overflow, a restored state), in excluded
 * scenes, when the scene changes, and at camera cuts: frames where most of the
 * paired vertices jumped in view space by a large part of their depth, in a
 * way their motion before did not predict. A transform run that does so by
 * itself is held alone. */
#include <stdint.h>
#include "frame_identity.h"

/* Why a frame has nothing to blend from. */
enum {
    FRAME_BLEND_KEPT = 0,     /* blended */
    FRAME_BLEND_NO_HISTORY,   /* the service gave it none, or the frame before was not seen */
    FRAME_BLEND_EXCLUDED,     /* an excluded scene */
    FRAME_BLEND_SCENE,        /* the host's classification changed */
    FRAME_BLEND_CUT,          /* most paired vertices jumped: a camera cut */
    FRAME_BLEND_REASONS
};

/* A polygon whose held corners would stay while others move more than this
 * many pixels over the interval is held whole: it would visibly stretch. */
enum { FRAME_BLEND_STRETCH = 8 };

/* A run that turns farther than this many degrees between two game frames
 * moves on straight lines: near half a turn, which way it went is a guess. */
enum { FRAME_BLEND_TURN_LIMIT = 150 };

/* A camera cut: paired runs moved, at the vertex-weighted median, at least
 * FRAME_BLEND_CUT_MOVE / 1000 of their depth in view space, and at least half
 * of that move is not what the velocity they had one frame earlier predicts.
 * With few runs this also holds a single part that jumps that far, which is
 * the safe side. A cut to a distant shot moves runs little against the depth
 * they have after it, but far on screen: a frame whose paired projections
 * moved a median of FRAME_BLEND_CUT_SCREEN pixels or more is a cut from
 * FRAME_BLEND_CUT_NEAR / 1000 of their depth on, under the same rule for the
 * change. */
enum { FRAME_BLEND_CUT_MOVE = 300, FRAME_BLEND_CUT_SCREEN = 32, FRAME_BLEND_CUT_NEAR = 100 };

typedef struct {
    uint64_t number, vblank;      /* the identity frame's */
    uint64_t first_polygon;
    uint32_t polygon_count;
    uint32_t reason;              /* FRAME_BLEND_KEPT or why not */
    uint32_t move, change;        /* the cut measures in thousandths, 0 without pairs */
    /* The median screen move of paired projections in pixels (the larger
     * axis), the measure frame identity's summary counts jumps by. */
    uint32_t screen_move;
    /* Polygons with a corner at a projection (3D), their corners, the corners
     * that move and the polygons whose every corner moves. */
    uint32_t polygons_3d, corners_3d, corners_moving, polygons_moving;
    /* 3D corners kept at the newer frame: held by the service; linked, but
     * with ends the GTE's equations do not give again or at the camera plane,
     * where its division saturates; linked, but in a
     * polygon with a held corner or at the position of one (or of a corner
     * that stood elsewhere before); in a frame without history; or in a
     * transform run that jumped by itself, by the cut rule applied to it alone. */
    uint32_t held_service, held_projection, held_neighbour, held_reset, held_jump;
    /* Moving corners that follow their run's rotation rather than a straight
     * line; runs paired with the frame before that turn (of them, those that
     * hang from another run), whose matrix flattens space or mirrors at one
     * end only, and that turn farther than FRAME_BLEND_TURN_LIMIT. */
    uint32_t corners_turning, runs_turning, runs_attached, runs_flat, runs_far;
    /* Corners the service held as ambiguous that the same polygon a game
     * frame earlier resolved. */
    uint32_t corners_resolved;
    /* Polygons whose colours change from the same polygon a game frame
     * earlier (blended where frame_blend_colours allows). */
    uint32_t polygons_recoloured;
    /* Polygons of the frame before drawn between the two because the latest
     * culled them at the edge of the screen (frame_blend_leftover). */
    uint32_t leftovers;
    /* Moving corners projected anew each frame that follow the polygons
     * around them (a shadow's centre). */
    uint32_t corners_following;
} frame_blend_info_t;

typedef struct frame_blend frame_blend_t;

frame_blend_t *frame_blend_create(void);
void frame_blend_destroy(frame_blend_t *);
/* Forget everything: the next frame has no history. */
void frame_blend_reset(frame_blend_t *);
/* Each identity frame in order, as the service delivers it. Returns 0 if out
 * of memory, after which the frame is not blended. */
int frame_blend_add(frame_blend_t *, const frame_identity_frame_t *);
/* What the latest frame added gives. */
const frame_blend_info_t *frame_blend_info(const frame_blend_t *);

/* Checks on what frame_blend_polygon draws, added up over calls. */
typedef struct {
    /* Corners off their path by more than two pixels where the GTE saturates
     * nothing: a corner on a straight line off the line between its ends, a
     * corner that turns farther from that line than an arc of at most half a
     * turn and its turn about its part's origin allow. Something drawn
     * visibly wrong. */
    unsigned stray;
    /* Polygons whose every corner moves, and of them those with an edge, in
     * view space, more than a tenth shorter or longer than at both ends: a
     * part that shrinks or grows between two frames that agree on its size. */
    unsigned polygons, resized;
} frame_blend_check_t;

/* A polygon of the latest frame, by serial, at alpha = num / den (0 is the
 * frame before, den the latest): writes the packet words of its corners to xy
 * and returns a mask of the corners that move. 0 when it stays as recorded.
 * check, if given, adds up what it finds drawn wrong. */
unsigned frame_blend_polygon(const frame_blend_t *, uint64_t serial, uint32_t num, uint32_t den,
                             uint32_t xy[4], frame_blend_check_t *check);

/* Whether terrain faces the viewer at this fraction. Other geometry and
 * alpha 1 keep the recorded visibility. */
int frame_blend_visible(const frame_blend_t *, uint64_t serial, uint32_t num, uint32_t den);

/* The corners frame_blend_polygon moves, to a fraction of a pixel, for a
 * renderer that draws finer than the PlayStation's pixels: the same mask, and
 * positions that differ from its whole pixels by less than one. Both ends of
 * the interval are still the game's own pixels. */
unsigned frame_blend_fractions(const frame_blend_t *, uint64_t serial, uint32_t num, uint32_t den, float xy[4][2]);

/* The same corners where the GTE's equations put them before the division
 * drops the fraction, at every alpha, the ends included: what PGXP records
 * of a projection. depth is each one's SZ (0 where the GTE would saturate
 * it). Corners that follow the polygons around them (a shadow's centre)
 * have no projection of their own and are left out of the mask. */
unsigned frame_blend_precise(const frame_blend_t *, uint64_t serial, uint32_t num, uint32_t den, float xy[4][2], float depth[4]);

/* Each polygon packet the GPU executes, by the serial frame identity counts
 * (docs/frame-identity.md), before the identity frame that holds it: what
 * blending knows of a polygon's look. */
void frame_blend_packet(frame_blend_t *, uint64_t serial, const uint32_t *packet);
/* Commands in guest order, for texture and palette write tracking. */
void frame_blend_command(frame_blend_t *, const uint32_t *packet, unsigned count);

/* The corner colours of a polygon of the latest frame at alpha = num / den,
 * between those of the same polygon a game frame earlier and its own: a
 * polygon whose every corner is linked, drawn by the same command, with the
 * same semi-transparency where it is textured. Writes 24-bit colours to
 * colours (one per corner; a flat polygon's are all its one colour) and
 * returns a mask of those that differ from the latest frame's; 0 when its
 * colours stay as recorded. */
unsigned frame_blend_colours(const frame_blend_t *, uint64_t serial, uint32_t num, uint32_t den, uint32_t colours[4]);

/* Current opaque terrain at its recorded positions, with material state. */
unsigned frame_blend_ground(const frame_blend_t *, unsigned index, uint32_t num, uint32_t den, uint32_t words[14]);

/* What the frame before drew at the edge of the screen and the latest frame
 * no longer draws, having moved it off the screen: a fast camera move would
 * otherwise uncover the background there between the two. Between them
 * (0 < num < den) these polygons are drawn first, beneath the latest frame's,
 * where their vertices' own motion puts them. frame_blend_leftover writes
 * leftover index's packet at alpha to words and returns its length in words,
 * 0 at the ends. The screen is width by height in packet coordinates
 * (320 by 240 unless set). */
unsigned frame_blend_leftovers(const frame_blend_t *);
unsigned frame_blend_leftover(const frame_blend_t *, unsigned index, uint32_t num, uint32_t den, uint32_t words[12]);
/* Culled corners have linked projections too: retain their precision and
 * depth until they leave the screen, as frame_blend_precise does. */
unsigned frame_blend_leftover_precise(const frame_blend_t *, unsigned index, uint32_t num, uint32_t den,
                                     float xy[4][2], float depth[4]);
/* Polygon index in the current frame before which leftover index should be
 * drawn: 0 means beneath the whole frame; > 0 means right before that
 * polygon (depth-ordered outgoing world-map terrain). If draw_mode /
 * texture_window are non-NULL, writes the leftover's saved GP0(E1) / GP0(E2). */
uint32_t frame_blend_leftover_order(const frame_blend_t *, unsigned index,
                                    uint32_t *draw_mode, uint32_t *texture_window);
void frame_blend_screen(frame_blend_t *, int32_t width, int32_t height);

/* Move every corner on a straight line in view space, as before runs turned
 * (for comparison); takes effect from the next frame added. */
void frame_blend_straight(frame_blend_t *, int);

/* Enable A+B+C enhanced blending: 4-point cubic SQUAD rotation splines,
 * centripetal Catmull-Rom translation splines with overshoot clamping,
 * angular-momentum unwrapping past 150 degrees, and battle 2D HUD / FX
 * ribbon & particle tracking. Endpoints (alpha 0 and 1) remain bit-exact. */
void frame_blend_cubic(frame_blend_t *, int on);

/* Optional speculative lookahead frame (N+1) from the Shadow-CPU engine (A):
 * supplies exact future tangents to SQUAD/Catmull-Rom splines for the active
 * interval. Pass NULL to clear lookahead. */
int frame_blend_lookahead(frame_blend_t *, const frame_identity_frame_t *future);

/* Attach an optional external skeleton/secondary-motion provider (Component B)
 * that refines or overrides bone transforms at sub-frame fractions. */
typedef int (*frame_blend_bone_hook_t)(void *context, uint32_t run, uint8_t age,
                                       uint32_t num, uint32_t den,
                                       double m[3][3], double t[3]);
void frame_blend_bone_hook(frame_blend_t *, frame_blend_bone_hook_t hook, void *context);

/* Query the interpolated transform matrix (rotation/scale + translation in
 * view units) of a transform run at alpha = num / den, for HD 3D model
 * skinning. Returns 1 if the run has an active transform, 0 otherwise. */
int frame_blend_bone_at(const frame_blend_t *, uint32_t run, uint8_t age,
                        uint32_t num, uint32_t den, float m[3][3], float t[3]);

/* Returns 1 if polygon serial is an unlinked/held battle FX polygon (magic,
 * summon, CPU particle) suited for Vulkan's residual optical-flow layer (C). */
int frame_blend_is_residual(const frame_blend_t *, uint64_t serial);

/* SXY as the GTE gives it for a view-space position (MAC1-3) under a setup's
 * OFX, OFY, H, sf and lm. */
uint32_t frame_blend_project(const int32_t view[3], int32_t ofx, int32_t ofy, uint32_t h, uint32_t shift, uint32_t lm);
#endif
