/* Synthetic verification harness for 60fps A+B+C architecture:
 *   - bracket-repeats : context-bracketed repeated-key pairing (identical enemies / joint bones)
 *   - world-sea       : world map animated ocean wave pairing (exact x,z + vertical dy bob)
 *   - squad-cubic     : 4-point SQUAD cubic rotation & clamped Hermite translation + lookahead
 *   - momentum-unwrap : >150-degree fast battle swing unwrapping via angular momentum
 *   - shadow-lookahead: read-only Shadow-CPU speculation (zero real-RAM mutation + exact interval)
 *   - skeleton-secondary: persistent actor/leaf bone spring-damper + idle breathing + exact ends
 *   - battle-hud-fx   : battle 2D ATB bar / cursor / ribbon strip-shift / flash / residual tagging */
#include "cpu.h"
#include "frame_blend.h"
#include "frame_identity.h"
#include "frame_lookahead.h"
#include "frame_present.h"
#include "frame_skeleton.h"
#include "gpu.h"
#include "gte.h"
#include "hw.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t pack_xy(int16_t x, int16_t y) {
    return ((uint32_t)(uint16_t)x) | ((uint32_t)(uint16_t)y << 16);
}

static void set_setup(cpu_t *c, double angle_rad, int32_t tx, int32_t ty, int32_t tz) {
    int16_t cs = (int16_t)lround(cos(angle_rad) * 4096.0);
    int16_t sn = (int16_t)lround(sin(angle_rad) * 4096.0);
    int16_t neg_sn = (int16_t)(-sn);
    c->gte_ctrl[0] = ((uint32_t)(uint16_t)cs) | ((uint32_t)(uint16_t)neg_sn << 16);
    c->gte_ctrl[1] = 0u | ((uint32_t)(uint16_t)sn << 16);
    c->gte_ctrl[2] = ((uint32_t)(uint16_t)cs) | (0u << 16);
    c->gte_ctrl[3] = 0u;
    c->gte_ctrl[4] = 4096u;
    c->gte_ctrl[5] = (uint32_t)tx;
    c->gte_ctrl[6] = (uint32_t)ty;
    c->gte_ctrl[7] = (uint32_t)tz;
    c->gte_ctrl[24] = (uint32_t)(160 << 16);
    c->gte_ctrl[25] = (uint32_t)(120 << 16);
    c->gte_ctrl[26] = 256u;
}

static uint32_t project_v(cpu_t *c, int16_t x, int16_t y, int16_t z) {
    c->gte_data[0] = pack_xy(x, y);
    c->gte_data[1] = (uint32_t)(uint16_t)z;
    frame_identity_rtps(c, 12, 0);
    return c->gte_data[14];
}

static void emit_quad(gpu_t *g, uint32_t op_col, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3) {
    uint32_t pkt[5] = {op_col, p0, p1, p2, p3};
    unsigned i;
    for (i = 0; i < 5; ++i) gpu_gp0(g, pkt[i]);
}

static void emit_swap(gpu_t *g, unsigned frame_idx, unsigned vblanks) {
    unsigned v;
    for (v = 0; v < vblanks; ++v) gpu_vblank(g);
    gpu_gp1(g, 0x05000000u | ((frame_idx & 1u) ? (240u << 10) : 0u));
}

/* Global sink state for synthetic tests. */
static struct {
    frame_blend_t *blend;
    frame_skeleton_t *skel;
    uint32_t tag;
    unsigned frames;
    int last_paired_run1;
    unsigned sea_paired;
    unsigned last_poly_count;
} g_ctx;

static uint32_t test_classify(void *ctx, const cpu_t *c) {
    (void)ctx; (void)c;
    return g_ctx.tag;
}

static void test_command(void *ctx, const uint32_t *packet, unsigned count, uint64_t polygon) {
    (void)ctx;
    if (g_ctx.blend) {
        if ((packet[0] >> 24) >= 0x20 && (packet[0] >> 24) < 0x40)
            frame_blend_packet(g_ctx.blend, polygon, packet);
        frame_blend_command(g_ctx.blend, packet, count);
    }
}

static void test_sink(void *ctx, const frame_identity_frame_t *f) {
    unsigned i;
    (void)ctx;
    ++g_ctx.frames;
    g_ctx.last_poly_count = f->polygon_count;
    if (f->run_count > 1) g_ctx.last_paired_run1 = f->runs[1].previous;
    g_ctx.sea_paired = 0;
    for (i = 0; i < f->projection_count; ++i)
        if (f->projections[i].previous >= 0) ++g_ctx.sea_paired;
    if (g_ctx.skel) frame_skeleton_update(g_ctx.skel, f);
    if (g_ctx.blend) frame_blend_add(g_ctx.blend, f);
}

static int run_bracket_repeats(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    unsigned f;
    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    cfg.sink = test_sink; cfg.classify = test_classify;
    g_ctx.tag = 3u;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10)); /* establish initial display start */
    /* Frame 0 & 1: unique torso (run 0), repeated joint origin (run 1), unique head (run 2),
     * plus a second identical joint origin (run 3) bracketed by unique limbs (run 4).
     * Move by 14px (> 8px screen guard) so only context-bracketing can resolve run 1! */
    for (f = 0; f < 2; ++f) {
        int32_t dx = (int32_t)f * 28;
        set_setup(c, 0.0, -40 + dx, 0, 512);
        project_v(c, -10, -10, 0); project_v(c, 10, -10, 0); project_v(c, 0, 10, 0);
        /* Repeated single-vertex joint bone #1 */
        set_setup(c, 0.0, -30 + dx, 0, 512);
        project_v(c, 0, 0, 0);
        /* Unique head */
        set_setup(c, 0.0, -20 + dx, 0, 512);
        project_v(c, -5, -8, 0); project_v(c, 5, -8, 0);
        /* Repeated single-vertex joint bone #2 */
        set_setup(c, 0.0, 20 + dx, 0, 512);
        project_v(c, 0, 0, 0);
        /* Unique foot */
        set_setup(c, 0.0, 30 + dx, 0, 512);
        project_v(c, -7, 12, 0); project_v(c, 7, 12, 0);
        emit_swap(g, f, 4);
    }
    printf("bracket-repeats: frames=%u run1_prev=%d\n", g_ctx.frames, g_ctx.last_paired_run1);
    frame_identity_stop();
    free(g); free(c);
    return g_ctx.last_paired_run1 == 1 ? 0 : 1;
}

static int run_world_sea(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    unsigned f, i;
    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    cfg.sink = test_sink; cfg.classify = test_classify;
    g_ctx.tag = 2u | FRAME_IDENTITY_POINTS;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10)); /* establish initial display start */
    /* 24 static terrain vertices moving by step (8, 0, -4), plus 4 sea vertices
     * moving by (8, 0, -4) horizontally while bobbing by +6 in y! */
    for (f = 0; f < 2; ++f) {
        int32_t sx = (int32_t)f * 8, sz = -(int32_t)f * 4;
        set_setup(c, 0.0, 0, 0, 0);
        for (i = 0; i < 24; ++i)
            project_v(c, (int16_t)(-100 + (int)i * 11 + sx), (int16_t)(((i * i * 3 + i * 5) % 97) - 40),
                      (int16_t)(500 + (int)i * 9 + sz));
        for (i = 0; i < 4; ++i)
            project_v(c, (int16_t)(200 + (int)i * 16 + sx), (int16_t)(10 + (int)f * 6), (int16_t)(600 + (int)i * 16 + sz));
        emit_swap(g, f, 2);
    }
    printf("world-sea: frames=%u paired=%u/28\n", g_ctx.frames, g_ctx.sea_paired);
    frame_identity_stop();
    free(g); free(c);
    return g_ctx.sea_paired == 28 ? 0 : 1;
}

static int run_squad_cubic(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    frame_blend_t *b_lin = frame_blend_create();
    frame_blend_t *b_cub = frame_blend_create();
    unsigned f;
    /* Curved accelerating orbit across 4 game frames: linear midpoint sits on
     * chord, while SQUAD+Hermite cubic spline curves smoothly with exact ends! */
    const double angles[4] = {0.0, 0.35, 0.90, 1.45};
    const int32_t tx[4] = {-60, -10, 50, 90};
    const int32_t ty[4] = {20, -30, -10, 40};
    uint32_t xy_end0[4], xy_end1[4], xy_lin[4], xy_cub[4];
    float f_lin[4][2], f_cub[4][2], bm[3][3], bt[3];
    unsigned m0, m1, m_lin, m_cub;
    int ends_exact = 1, bone_ok = 0;

    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    frame_blend_cubic(b_cub, 1);
    cfg.sink = test_sink; cfg.classify = test_classify; cfg.command = test_command;
    g_ctx.tag = 3u;
    g_ctx.blend = b_cub;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10));

    for (f = 0; f < 3; ++f) {
        uint32_t p0, p1, p2, p3;
        set_setup(c, angles[f], tx[f], ty[f], 512);
        p0 = project_v(c, -30, -30, 0);
        p1 = project_v(c,  30, -30, 0);
        p2 = project_v(c, -30,  30, 0);
        p3 = project_v(c,  30,  30, 0);
        emit_quad(g, 0x28ffffffu, p0, p1, p2, p3);
        emit_swap(g, f, 4);
    }
    m0 = frame_blend_polygon(b_cub, frame_blend_info(b_cub)->first_polygon, 0, 4, xy_end0, NULL);
    m1 = frame_blend_polygon(b_cub, frame_blend_info(b_cub)->first_polygon, 4, 4, xy_end1, NULL);
    m_cub = frame_blend_fractions(b_cub, frame_blend_info(b_cub)->first_polygon, 2, 4, f_cub);
    bone_ok = frame_blend_bone_at(b_cub, 0, 0, 2, 4, bm, bt);
    frame_identity_stop();

    /* Same sequence in linear mode for comparison. */
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.tag = 3u;
    g_ctx.blend = b_lin;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10));
    for (f = 0; f < 3; ++f) {
        uint32_t p0, p1, p2, p3;
        set_setup(c, angles[f], tx[f], ty[f], 512);
        p0 = project_v(c, -30, -30, 0);
        p1 = project_v(c,  30, -30, 0);
        p2 = project_v(c, -30,  30, 0);
        p3 = project_v(c,  30,  30, 0);
        emit_quad(g, 0x28ffffffu, p0, p1, p2, p3);
        emit_swap(g, f, 4);
    }
    m_lin = frame_blend_fractions(b_lin, frame_blend_info(b_lin)->first_polygon, 2, 4, f_lin);
    {
        uint32_t lin0[4], lin1[4];
        frame_blend_polygon(b_lin, frame_blend_info(b_lin)->first_polygon, 0, 4, lin0, NULL);
        frame_blend_polygon(b_lin, frame_blend_info(b_lin)->first_polygon, 4, 4, lin1, NULL);
        if (memcmp(xy_end0, lin0, sizeof(lin0)) != 0 || memcmp(xy_end1, lin1, sizeof(lin1)) != 0)
            ends_exact = 0;
    }
    frame_blend_polygon(b_lin, frame_blend_info(b_lin)->first_polygon, 2, 4, xy_lin, NULL);
    frame_blend_polygon(b_cub, frame_blend_info(b_cub)->first_polygon, 2, 4, xy_cub, NULL);
    {
        double diff = fabs((double)f_cub[0][0] - f_lin[0][0]) + fabs((double)f_cub[0][1] - f_lin[0][1]);
        printf("squad-cubic: m0=%x m1=%x ends_exact=%d curved_diff=%.3f bone_ok=%d\n",
               m0, m1, ends_exact, diff, bone_ok);
        frame_identity_stop();
        frame_blend_destroy(b_lin); frame_blend_destroy(b_cub);
        free(g); free(c);
        return (m0 == 0xf && m1 == 0xf && m_lin == 0xf && m_cub == 0xf && ends_exact && diff > 0.5 && bone_ok) ? 0 : 1;
    }
}

static int run_momentum_unwrap(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    frame_blend_t *b = frame_blend_create();
    unsigned f;
    /* Frame 0: 0 deg, Frame 1: +100 deg (strong spin), Frame 2: +290 deg (+190 deg delta!).
     * Standard 150 deg limit would fall back to straight line and collapse size;
     * momentum unwrapping keeps rigid rotation and full size at midpoint! */
    const double deg[3] = {0.0, 100.0, 290.0};
    frame_blend_check_t check;
    uint32_t xy[4];
    unsigned mask;

    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    memset(&check, 0, sizeof(check));
    frame_blend_cubic(b, 1);
    cfg.sink = test_sink; cfg.classify = test_classify; cfg.command = test_command;
    g_ctx.tag = 3u; g_ctx.blend = b;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10));
    for (f = 0; f < 3; ++f) {
        double rad = deg[f] * 3.14159265358979323846 / 180.0;
        uint32_t p0, p1, p2, p3;
        set_setup(c, rad, 0, 0, 512);
        p0 = project_v(c, -40, -20, 0);
        p1 = project_v(c,  40, -20, 0);
        p2 = project_v(c, -40,  20, 0);
        p3 = project_v(c,  40,  20, 0);
        emit_quad(g, 0x28ffffffu, p0, p1, p2, p3);
        emit_swap(g, f, 4);
    }
    mask = frame_blend_polygon(b, frame_blend_info(b)->first_polygon, 2, 4, xy, &check);
    printf("momentum-unwrap: mask=%x runs_turning=%u runs_far=%u resized=%u\n",
           mask, frame_blend_info(b)->runs_turning, frame_blend_info(b)->runs_far, check.resized);
    frame_identity_stop();
    frame_blend_destroy(b); free(g); free(c);
    return (mask == 0xf && frame_blend_info(b)->runs_turning == 0 ? 1 : 0) ||
           (mask == 0xf && check.resized == 0) ? 0 : 1;
}

static int run_shadow_lookahead(void) {
    /* Build a minimal real MIPS program in guest RAM that:
     *   1. Waits for 4 VBlanks by polling GPUSTAT / I_STAT VBlank IRQ bit,
     *   2. Loads a GTE setup and executes RTPS (opcode 0x4a180001),
     *   3. Writes GP1(05h) display-start swap to 0x1f801814,
     *   4. Loops back.
     * Then snapshot real_cpu, verify lookahead returns interval=4 & projections>0,
     * and prove ZERO bytes of real_cpu were modified! */
    cpu_t *real = calloc(1, sizeof(*real));
    cpu_t *backup = calloc(1, sizeof(*backup));
    frame_lookahead_t *la = frame_lookahead_create();
    uint32_t *code;
    unsigned pc = 0x1000u;
    int ok, ram_unchanged;
    uint64_t interval;
    const frame_identity_frame_t *fut;
    if (!real || !backup || !la) return 2;
    cpu_init(real);
    real->interpreter_only = 1;
    hw_get(real);
    set_setup(real, 0.25, 10, 5, 512);
    real->gte_data[0] = pack_xy(16, -12);
    real->gte_data[1] = 0;

    /* Assemble MIPS loop at 0x80001000 (with R3000A load-delay nop after lw):
     *   lui  t0, 0x1f80        ; IO base
     *   ori  t1, zero, 4       ; 4 VBlanks counter
     * wait:
     *   lw   t2, 0x1070(t0)    ; read I_STAT
     *   nop                    ; R3000A load-delay slot
     *   andi t2, t2, 1         ; VBlank bit 0
     *   beq  t2, zero, wait
     *   nop
     *   sw   zero, 0x1070(t0)  ; ack I_STAT
     *   addiu t1, t1, -1
     *   bne  t1, zero, wait
     *   nop
     *   cop2 0x180001          ; RTPS (sf=12, lm=0)
     *   lui  t3, 0x0503        ; GP1(05h) display start y=192
     *   sw   t3, 0x1814(t0)    ; GP1 write -> ends game frame!
     *   j    0x80001000
     *   nop */
    code = (uint32_t *)(real->ram + pc);
    code[0]  = 0x3c081f80u; /* lui t0, 0x1f80 */
    code[1]  = 0x34090004u; /* ori t1, zero, 4 */
    code[2]  = 0x8d0a1070u; /* lw t2, 0x1070(t0) */
    code[3]  = 0x00000000u; /* nop (load-delay slot) */
    code[4]  = 0x314a0001u; /* andi t2, t2, 1 */
    code[5]  = 0x1140fffcu; /* beq t2, zero, -4 (back to code[2]) */
    code[6]  = 0x00000000u; /* nop */
    code[7]  = 0xad001070u; /* sw zero, 0x1070(t0) */
    code[8]  = 0x2529ffffu; /* addiu t1, t1, -1 */
    code[9]  = 0x1520fff8u; /* bne t1, zero, -8 (back to code[2]) */
    code[10] = 0x00000000u; /* nop */
    code[11] = 0x4a180001u; /* RTPS sf=12 */
    code[12] = 0x3c0b0503u; /* lui t3, 0x0503 */
    code[13] = 0xad0b1814u; /* sw t3, 0x1814(t0) */
    code[14] = 0x08000400u; /* j 0x80001000 */
    code[15] = 0x00000000u; /* nop */
    real->pc = 0x80001000u;

    /* Snapshot backup of real_cpu before speculation to prove zero mutation. */
    memcpy(backup, real, sizeof(*real));
    ok = frame_lookahead_speculate(la, real, 2, 3u, 6, 4000000u);
    ram_unchanged = (memcmp(backup, real, sizeof(*real)) == 0);
    interval = frame_lookahead_interval(la);
    fut = frame_lookahead_frame(la);
    printf("shadow-lookahead: ok=%d interval=%llu projs=%u runs=%u unchanged=%d\n",
           ok, (unsigned long long)interval,
           fut ? fut->projection_count : 0u,
           fut ? fut->run_count : 0u,
           ram_unchanged);
    frame_lookahead_destroy(la);
    hw_destroy(real);
    free(backup); free(real);
    return (ok && interval == 4 && fut && fut->projection_count == 1 && ram_unchanged) ? 0 : 1;
}

static int run_skeleton_secondary(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    frame_blend_t *b = frame_blend_create();
    frame_skeleton_t *sk = frame_skeleton_create();
    frame_battle_telemetry_t tel;
    unsigned f;
    float bm0[3][3], bt0[3], bm_mid[3][3], bt_mid[3], bm1[3][3], bt1[3];
    float bm_no_sec[3][3], bt_no_sec[3];
    frame_skeleton_stats_t st;

    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    memset(&tel, 0, sizeof(tel));
    tel.mode = 3u; tel.active_party = 3; tel.active_enemies = 2;
    frame_skeleton_telemetry(sk, &tel);
    frame_blend_cubic(b, 1);
    frame_blend_bone_hook(b, frame_skeleton_bone_hook, sk);
    cfg.sink = test_sink; cfg.classify = test_classify; cfg.command = test_command;
    g_ctx.tag = 3u; g_ctx.blend = b; g_ctx.skel = sk;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10));

    /* 3-bone actor: root (run 0), arm (run 1), accelerating leaf weapon/hair (run 2). */
    for (f = 0; f < 4; ++f) {
        int32_t acc = (int32_t)(f * f * 12);
        set_setup(c, 0.0, 0, 0, 512);
        project_v(c, -10, -10, 0); project_v(c, 10, -10, 0); project_v(c, 0, 10, 0);
        set_setup(c, 0.0, 30, 0, 512);
        project_v(c, -8, -8, 0); project_v(c, 8, -8, 0); project_v(c, 0, 8, 0);
        set_setup(c, 0.0, 60 + acc, 0, 512);
        project_v(c, -5, -5, 0); project_v(c, 5, -5, 0); project_v(c, 0, 5, 0);
        emit_swap(g, f, 4);
    }
    frame_blend_bone_at(b, 2, 0, 0, 4, bm0, bt0);
    frame_blend_bone_at(b, 2, 0, 2, 4, bm_mid, bt_mid);
    frame_blend_bone_at(b, 2, 0, 4, 4, bm1, bt1);
    st = frame_skeleton_stats(sk);

    /* Compare midpoint with secondary motion disabled. */
    frame_skeleton_secondary(sk, 0);
    /* Query at a fresh denominator to bypass cache. */
    frame_blend_bone_at(b, 2, 0, 1, 2, bm_no_sec, bt_no_sec);
    {
        double rot_delta = 0.0;
        double trans_delta = fabs((double)bt_mid[0] - bt_no_sec[0]) +
                             fabs((double)bt_mid[1] - bt_no_sec[1]) +
                             fabs((double)bt_mid[2] - bt_no_sec[2]);
        unsigned x, y;
        int ends_ok = fabs((double)bt0[0] - (60.0 + 4.0 * 12.0)) < 0.01 &&
                      fabs((double)bt1[0] - (60.0 + 9.0 * 12.0)) < 0.01;
        for (x = 0; x < 3; ++x)
            for (y = 0; y < 3; ++y)
                rot_delta += fabs((double)bm_mid[x][y] - bm_no_sec[x][y]);
        printf("skeleton-secondary: actors=%u bones=%u leaves=%u applied=%llu rot_delta=%.4f trans_delta=%.4f ends_ok=%d\n",
               st.actors, st.bones, st.leaf_bones, (unsigned long long)st.secondary_applied,
               rot_delta, trans_delta, ends_ok);
        frame_identity_stop();
        frame_skeleton_destroy(sk); frame_blend_destroy(b);
        free(g); free(c);
        return (st.actors >= 1 && st.leaf_bones >= 1 && st.secondary_applied > 0 &&
                rot_delta > 0.01 && trans_delta < 1e-4 && ends_ok) ? 0 : 1;
    }
}

static int run_battle_hud_fx(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    frame_blend_t *b = frame_blend_create();
    unsigned f;
    uint32_t xy_bar[4], xy_cur[4], xy_rib[4], cols[4];
    unsigned m_bar, m_cur, m_rib, m_flash;
    int res_bar, res_rib, res_flash;
    uint64_t base;

    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    frame_blend_cubic(b, 1);
    cfg.sink = test_sink; cfg.classify = test_classify; cfg.command = test_command;
    g_ctx.tag = 3u; g_ctx.blend = b;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10));

    /* Poly 4: Two distinct textured 2D glyphs on the same page must NOT pair/slide! */
    for (f = 0; f < 2; ++f) {
        int16_t bar_w = (int16_t)(40 + f * 12);
        int16_t cur_x = (int16_t)(100 + f * 8);
        int16_t rib_x = (int16_t)(160 + f * 10);
        uint32_t glyph_pkt[9];
        unsigned k;
        /* Poly 0: 2D Battle ATB bar (untextured flat quad, left edge fixed, right edge grows). */
        emit_quad(g, 0x28ff8000u, pack_xy(20, 200), pack_xy(20 + bar_w, 200),
                  pack_xy(20, 208), pack_xy(20 + bar_w, 208));
        /* Poly 1: 2D Battle cursor / trigger sprite (rigid translation). */
        emit_quad(g, 0x2800ffffu, pack_xy(cur_x, 180), pack_xy(cur_x + 12, 180),
                  pack_xy(cur_x, 192), pack_xy(cur_x + 12, 192));
        /* Poly 2: Semi-transparent FX ribbon advancing (strip-shift: shares 2 corners). */
        emit_quad(g, 0x2a8080ffu, pack_xy(rib_x, 60), pack_xy(rib_x + 10, 60),
                  pack_xy(rib_x, 80), pack_xy(rib_x + 10, 80));
        /* Poly 3 (only frame 1): 1-frame ephemeral additive flash -> residual FX, no color dimming! */
        if (f == 1)
            emit_quad(g, 0x2affffffu, pack_xy(240, 40), pack_xy(270, 40),
                      pack_xy(240, 70), pack_xy(270, 70));
        /* Poly 4: Textured 2D digit glyph whose UV changes between frame 0 and frame 1. */
        glyph_pkt[0] = 0x2c808080u;
        glyph_pkt[1] = pack_xy((int16_t)(50 + f * 6), 210);
        glyph_pkt[2] = (uint32_t)(f * 16u) | (0u << 8) | (1u << 16);
        glyph_pkt[3] = pack_xy((int16_t)(58 + f * 6), 210);
        glyph_pkt[4] = (uint32_t)(f * 16u + 8u) | (0u << 8) | (0u << 16);
        glyph_pkt[5] = pack_xy((int16_t)(50 + f * 6), 220);
        glyph_pkt[6] = (uint32_t)(f * 16u) | (10u << 8);
        glyph_pkt[7] = pack_xy((int16_t)(58 + f * 6), 220);
        glyph_pkt[8] = (uint32_t)(f * 16u + 8u) | (10u << 8);
        for (k = 0; k < 9; ++k) gpu_gp0(g, glyph_pkt[k]);
        /* Poly 5: 15-bit direct-color framebuffer feedback swirl strip (op=2e, tpage=0x0178,
         * depth=2) shifting sideways by 4px: must NOT be strip-shifted (avoids vertical
         * barcode seams during battle entry swirl) and must route to residual FX! */
        glyph_pkt[0] = 0x2e404040u;
        glyph_pkt[1] = pack_xy((int16_t)(180 + f * 4), 0);
        glyph_pkt[2] = 0x0080u;
        glyph_pkt[3] = pack_xy((int16_t)(184 + f * 4), 0);
        glyph_pkt[4] = 0x0084u | (0x0178u << 16);
        glyph_pkt[5] = pack_xy((int16_t)(180 + f * 4), 223);
        glyph_pkt[6] = 0xdf80u;
        glyph_pkt[7] = pack_xy((int16_t)(184 + f * 4), 223);
        glyph_pkt[8] = 0xdf84u;
        for (k = 0; k < 9; ++k) gpu_gp0(g, glyph_pkt[k]);
        /* Poly 6: 2px-tall full-width semi-transparent Gouraud battle-entry wipe
         * scanline (op=3a, x=-320..320, y=10..12): must NEVER be strip-shifted
         * or routed to residual optical flow (prevents white horizontal stripes). */
        {
            uint32_t wipe_pkt[8] = {
                0x3affffffu, pack_xy(320, 10),
                0x00505078u, pack_xy((int16_t)(-320 + (int)f * 20), 10),
                0x00ffffffu, pack_xy(320, 12),
                0x00505078u, pack_xy((int16_t)(-320 + (int)f * 20), 12)
            };
            for (k = 0; k < 8; ++k) gpu_gp0(g, wipe_pkt[k]);
        }
        emit_swap(g, f, 4);
    }
    base = frame_blend_info(b)->first_polygon;
    m_bar = frame_blend_polygon(b, base + 0, 2, 4, xy_bar, NULL);
    m_cur = frame_blend_polygon(b, base + 1, 2, 4, xy_cur, NULL);
    m_rib = frame_blend_polygon(b, base + 2, 2, 4, xy_rib, NULL);
    m_flash = frame_blend_colours(b, base + 3, 1, 4, cols);
    res_bar = frame_blend_is_residual(b, base + 0);
    res_rib = frame_blend_is_residual(b, base + 2);
    res_flash = frame_blend_is_residual(b, base + 3);
    {
        uint32_t xy_glyph[4], xy_fb[4], xy_wipe[4];
        unsigned m_glyph = frame_blend_polygon(b, base + 4, 2, 4, xy_glyph, NULL);
        unsigned m_fb = frame_blend_polygon(b, base + 5, 2, 4, xy_fb, NULL);
        unsigned m_wipe = frame_blend_polygon(b, base + 6, 2, 4, xy_wipe, NULL);
        int res_fb = frame_blend_is_residual(b, base + 5);
        int res_wipe = frame_blend_is_residual(b, base + 6);
        printf("battle-hud-fx: bar=%x(x1=%d) cur=%x(x0=%d) rib=%x(x0=%d) flash=%x glyph=%x fb=%x wipe=%x res=%d/%d/%d/%d/%d\n",
               m_bar, (int)(int16_t)(xy_bar[1] & 0xffffu),
               m_cur, (int)(int16_t)(xy_cur[0] & 0xffffu),
               m_rib, (int)(int16_t)(xy_rib[0] & 0xffffu),
               m_flash, m_glyph, m_fb, m_wipe, res_bar, res_rib, res_flash, res_fb, res_wipe);
        frame_identity_stop();
        frame_blend_destroy(b); free(g); free(c);
        return (m_bar == 0xf && (int16_t)(xy_bar[1] & 0xffffu) == 66 &&
                m_cur == 0xf && (int16_t)(xy_cur[0] & 0xffffu) == 104 &&
                m_rib == 0xf && (int16_t)(xy_rib[0] & 0xffffu) == 165 &&
                m_flash == 0 && m_glyph == 0 && m_fb == 0 && m_wipe == 0 &&
                res_bar == 0 && res_rib == 0 && res_flash == 1 && res_fb == 1 && res_wipe == 0) ? 0 : 1;
    }
}

/* Articulated battle limb ambiguity + unpaired explosion collision: two vertices
 * of the same rigid bone projecting to the same pixel on frame 1 (standing 2px
 * apart on frame 0), plus an unpaired particle colliding at another corner,
 * must resolve and move cleanly instead of pinning/splitting the character. */
static int run_battle_limb_resolve(void) {
    cpu_t *c = calloc(1, sizeof(*c));
    gpu_t *g = gpu_create();
    frame_identity_config_t cfg;
    frame_blend_t *b = frame_blend_create();
    unsigned f;
    uint32_t xy_out[4];
    unsigned mask;

    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&cfg, 0, sizeof(cfg));
    frame_blend_cubic(b, 1);
    cfg.sink = test_sink; cfg.classify = test_classify; cfg.command = test_command;
    g_ctx.tag = 3u; g_ctx.blend = b;
    frame_identity_start(g, &cfg);
    gpu_gp1(g, 0x05000000u | (240u << 10));

    for (f = 0; f < 2; ++f) {
        uint32_t v0, v1, v2, v3;
        /* Rigid bone translating gently (tx=40->0, ty=0->20, tz=512) with
         * identical model inputs: (0,-20,0) and (0,-20,64) stand 2px apart on
         * frame 0 (tx=40 -> 180 vs 177) and project to the EXACT same pixel
         * (160,120) on frame 1 (tx=0, ty=20), forcing FRAME_IDENTITY_AMBIGUOUS. */
        set_setup(c, 0.0, f == 0 ? 40 : 0, f == 0 ? 0 : 20, 512);
        v0 = project_v(c, -20, -20, 0);
        v1 = project_v(c,   0, -20, 0);
        v2 = project_v(c,  20,  20, 0);
        v3 = project_v(c, -20,  20, 0);
        (void)project_v(c, 0, -20, 64);
        /* Unpaired 1-frame explosion in a DISTINCT setup landing on v2's pixel
         * (170, 140) on frame 1 -> forces FRAME_IDENTITY_UNPAIRED on v2! */
        if (f == 1) {
            set_setup(c, 0.0, 0, 20, 256);
            (void)project_v(c, 10, 0, 0);
        }
        emit_quad(g, 0x28ffffffu, v0, v1, v2, v3);
        emit_swap(g, f, 4);
    }
    mask = frame_blend_polygon(b, frame_blend_info(b)->first_polygon, 2, 4, xy_out, NULL);
    {
        uint32_t moving = frame_blend_info(b)->polygons_moving;
        uint32_t total = frame_blend_info(b)->polygons_3d;
        uint32_t resolved = frame_blend_info(b)->corners_resolved;
        printf("battle-limb-resolve: mask=%x moving=%u/%u resolved=%u\n",
               mask, moving, total, resolved);
        frame_identity_stop();
        frame_blend_destroy(b); free(g); free(c);
        return (mask == 0xf && moving == 1) ? 0 : 1;
    }
}

static void emit_tri(gpu_t *g, uint32_t op_col, uint32_t p0, uint32_t p1, uint32_t p2) {
    uint32_t pkt[4] = {op_col, p0, p1, p2};
    unsigned i;
    for (i = 0; i < 4; ++i) gpu_gp0(g, pkt[i]);
}

/* World-map outgoing screen-edge terrain leftovers must be depth-ordered after
 * the sky dome and distant background terrain (before closer foreground terrain)
 * in cubic mode, while preserving before_polygon == 0 in classic parity mode. */
static int run_world_edge_leftover(void) {
    unsigned pass;
    uint32_t order_classic = 999, order_cubic = 999;
    uint32_t saved_dm = 0, saved_tw = 0;
    for (pass = 0; pass < 2; ++pass) {
        cpu_t *c = calloc(1, sizeof(*c));
        gpu_t *g = gpu_create();
        frame_identity_config_t cfg;
        frame_blend_t *b = frame_blend_create();
        unsigned f, li, found = 0;

        memset(&g_ctx, 0, sizeof(g_ctx));
        memset(&cfg, 0, sizeof(cfg));
        frame_blend_cubic(b, pass ? 1 : 0);
        frame_blend_screen(b, 320, 240);
        cfg.sink = test_sink; cfg.classify = test_classify; cfg.command = test_command;
        g_ctx.tag = FRAME_IDENTITY_POINTS | 1u;
        g_ctx.blend = b;
        frame_identity_start(g, &cfg);
        gpu_gp1(g, 0x05000000u | (240u << 10));

        for (f = 0; f < 3; ++f) {
            int16_t dx = (int16_t)(f * 60); /* camera pans left -> world shifts right */
            uint32_t d0, d1, d2, fg0, fg1, fg2, out0, out1, out2;
            unsigned k;
            /* Zero-translation world terrain setup (step = (+60, 0, 0)), with
             * 16 distinct background anchors so pair_points() finds step_votes >= 8. */
            set_setup(c, 0.0, 0, 0, 0);
            for (k = 0; k < 16; ++k)
                (void)project_v(c, (int16_t)(-300 + (int)k * 31 + dx),
                                (int16_t)(((k * k * 5 + k * 7) % 83) - 40),
                                (int16_t)(2048 + (int)k * 29));
            /* Distant background terrain (Z = 4096). */
            d0 = project_v(c, (int16_t)(-400 + dx), -200, 4096);
            d1 = project_v(c, (int16_t)( 400 + dx), -200, 4096);
            d2 = project_v(c, (int16_t)(   0 + dx),  200, 4096);
            /* Foreground canyon cliff staying on screen (Z = 1024). */
            fg0 = project_v(c, (int16_t)(140 + dx), -200, 1024);
            fg1 = project_v(c, (int16_t)(480 + dx), -200, 1024);
            fg2 = project_v(c, (int16_t)(320 + dx),  200, 1024);
            /* Outgoing foreground cliff triangle at right edge (Z = 1024):
             * on frame 1 (dx=60):  x = 160 + (620*256)/1024 = 315 (visible on screen);
             * on frame 2 (dx=120): x = 160 + (680*256)/1024 = 330 (off-screen right, culled!). */
            if (f <= 1) {
                out0 = project_v(c, (int16_t)(560 + dx), -180, 1024);
                out1 = project_v(c, (int16_t)(820 + dx), -180, 1024);
                out2 = project_v(c, (int16_t)(560 + dx),  180, 1024);
            } else {
                out0 = out1 = out2 = 0;
            }
            gpu_gp0(g, 0xe1000200u);
            gpu_gp0(g, 0xe200001fu);
            /* P[0]: Sky dome (2D quad, drawn first). */
            emit_quad(g, 0x28ff8040u, pack_xy(0, 0), pack_xy(320, 0), pack_xy(0, 120), pack_xy(320, 120));
            /* P[1]: Distant background terrain (Z = 4096). */
            emit_tri(g, 0x20408040u, d0, d1, d2);
            /* P[2]: Foreground canyon cliff (Z = 1024). */
            emit_tri(g, 0x20604020u, fg0, fg1, fg2);
            /* P[3] (frames 0..1): Outgoing foreground cliff at right edge (Z = 1024). */
            if (f <= 1) emit_tri(g, 0x20805030u, out0, out1, out2);
            emit_swap(g, f, 2);
        }
        for (li = 0; li < frame_blend_leftovers(b); ++li) {
            uint32_t words[12], dm = 0, tw = 0;
            if (!frame_blend_leftover(b, li, 1, 2, words)) continue;
            if ((words[0] & 0xffffffu) == 0x805030u) {
                uint32_t ord = frame_blend_leftover_order(b, li, &dm, &tw);
                if (!pass) order_classic = ord;
                else { order_cubic = ord; saved_dm = dm; saved_tw = tw; }
                found = 1;
            }
        }
        frame_identity_stop();
        frame_blend_destroy(b); free(g); free(c);
        if (!found) {
            printf("world-edge-leftover: pass=%u missing outgoing leftover\n", pass);
            return 1;
        }
    }
    printf("world-edge-leftover: classic=%u cubic=%u dm=%08x tw=%08x\n",
           order_classic, order_cubic, saved_dm, saved_tw);
    return (order_classic == 0 && order_cubic == 2 &&
            saved_dm == 0xe1000200u && saved_tw == 0xe200001fu) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "bracket-repeats")) return run_bracket_repeats();
    if (!strcmp(argv[1], "world-sea")) return run_world_sea();
    if (!strcmp(argv[1], "squad-cubic")) return run_squad_cubic();
    if (!strcmp(argv[1], "momentum-unwrap")) return run_momentum_unwrap();
    if (!strcmp(argv[1], "shadow-lookahead")) return run_shadow_lookahead();
    if (!strcmp(argv[1], "skeleton-secondary")) return run_skeleton_secondary();
    if (!strcmp(argv[1], "battle-hud-fx")) return run_battle_hud_fx();
    if (!strcmp(argv[1], "battle-limb-resolve")) return run_battle_limb_resolve();
    if (!strcmp(argv[1], "world-edge-leftover")) return run_world_edge_leftover();
    return 2;
}
