#include "frame_lookahead.h"
#include "gte.h"
#include "hw.h"
#include "interp.h"
#include <stdlib.h>
#include <string.h>

enum { SHADOW_PROJ_LIMIT = 1 << 18 };

struct frame_lookahead {
    cpu_t *cpu;
    struct hw *hw;
    gpu_t *gpu;
    spu_t *spu;
    /* Captured future frame data (valid while valid != 0). */
    frame_identity_setup_t *setups;
    frame_identity_projection_t *projections;
    frame_identity_run_t *runs;
    size_t setup_count, setup_capacity;
    size_t projection_count, projection_capacity;
    size_t run_count, run_capacity;
    frame_identity_frame_t frame;
    /* Active speculation state. */
    uint32_t display_start;
    int have_start, done, aborted, valid;
    unsigned vblanks, max_vblanks;
    uint64_t interval;
    frame_lookahead_stats_t stats;
};

/* Active shadow instance during synchronous speculation (single-threaded on
 * the guest thread at VBlank/frame boundary). */
static frame_lookahead_t *active_shadow;

static int16_t low16(uint32_t w) { return (int16_t)(uint16_t)(w & 0xffffu); }
static int16_t high16(uint32_t w) { return (int16_t)(uint16_t)(w >> 16); }

static uint64_t mix64(uint64_t h, uint64_t v) {
    h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    return h * UINT64_C(0xff51afd7ed558ccd);
}

static int grow_buf(void **items, size_t *capacity, size_t needed, size_t size) {
    size_t n = *capacity ? *capacity : 256;
    void *p;
    if (needed <= *capacity) return 1;
    while (n < needed) n *= 2;
    if (!(p = realloc(*items, n * size))) return 0;
    *items = p; *capacity = n;
    return 1;
}

static void shadow_record(frame_lookahead_t *la, cpu_t *c, unsigned v, unsigned shift, int lm,
                          uint32_t sxy, uint32_t sz) {
    frame_identity_setup_t setup;
    frame_identity_projection_t *p;
    const uint32_t *k = c->gte_ctrl;
    int32_t r[9], in[3];
    unsigned i;
    if (!la || la->done || la->aborted) return;
    if (la->projection_count >= SHADOW_PROJ_LIMIT) { la->aborted = 1; return; }
    memset(&setup, 0, sizeof(setup));
    for (i = 0; i < 5; ++i) setup.rotation[i] = k[i];
    for (i = 0; i < 3; ++i) setup.translation[i] = (int32_t)k[5 + i];
    setup.ofx = (int32_t)k[24]; setup.ofy = (int32_t)k[25]; setup.h = k[26] & 0xffffu;
    setup.shift = shift; setup.lm = lm != 0;
    if (!la->setup_count || memcmp(&la->setups[la->setup_count - 1], &setup, sizeof(setup))) {
        if (!grow_buf((void **)&la->setups, &la->setup_capacity, la->setup_count + 1, sizeof(setup))) {
            la->aborted = 1; return;
        }
        la->setups[la->setup_count++] = setup;
    }
    if (!grow_buf((void **)&la->projections, &la->projection_capacity, la->projection_count + 1, sizeof(*p))) {
        la->aborted = 1; return;
    }
    p = &la->projections[la->projection_count++];
    in[0] = low16(c->gte_data[v * 2]); in[1] = high16(c->gte_data[v * 2]); in[2] = low16(c->gte_data[v * 2 + 1]);
    for (i = 0; i < 3; ++i) p->input[i] = (int16_t)in[i];
    for (i = 0; i < 9; ++i) r[i] = i & 1 ? high16(k[i / 2]) : low16(k[i / 2]);
    for (i = 0; i < 3; ++i) {
        int64_t n = (int64_t)setup.translation[i] * 4096 + (int64_t)r[i * 3] * in[0] +
                    (int64_t)r[i * 3 + 1] * in[1] + (int64_t)r[i * 3 + 2] * in[2];
        n = n >= 0 ? (int64_t)((uint64_t)n >> shift) : -1 - (int64_t)((uint64_t)(-1 - n) >> shift);
        p->view[i] = (int32_t)(uint32_t)(uint64_t)n;
    }
    p->sxy = sxy; p->sz = (uint16_t)sz;
    p->run = (uint32_t)(la->setup_count - 1);
    p->previous = p->match = FRAME_IDENTITY_HELD;
}

static void shadow_rtps_cb(cpu_t *c, unsigned shift, int lm) {
    gte_rtps(c, shift, lm);
    shadow_record(active_shadow, c, 0, shift, lm, c->gte_data[14], c->gte_data[19]);
}

static void shadow_rtpt_cb(cpu_t *c, unsigned shift, int lm) {
    unsigned i;
    gte_rtpt(c, shift, lm);
    for (i = 0; i < 3; ++i)
        shadow_record(active_shadow, c, i, shift, lm, c->gte_data[12 + i], c->gte_data[17 + i]);
}

static void shadow_display_start(void *context, uint32_t start) {
    frame_lookahead_t *la = context;
    if (!la->have_start) { la->display_start = start; la->have_start = 1; return; }
    if (start != la->display_start && !la->done) {
        /* Ignore early housekeeping GP1(05h) writes before any 3D projections
         * have been recorded for the next game frame. */
        if (!la->projection_count || la->vblanks == 0) {
            la->display_start = start;
            return;
        }
        la->done = 1;
        la->interval = la->vblanks;
        /* Arm immediate clean stop at the next instruction boundary. */
        la->cpu->instruction_limit = c_instructions(la->cpu) + 1;
    }
}

static void shadow_gpu_vblank(void *context) {
    frame_lookahead_t *la = context;
    ++la->vblanks;
    if (la->vblanks > la->max_vblanks && !la->done) {
        la->aborted = 1;
        la->cpu->instruction_limit = c_instructions(la->cpu) + 1;
    }
}

static void shadow_polygon(void *context, unsigned opcode, const uint32_t *packet) {
    (void)context; (void)opcode; (void)packet;
}

static const gpu_observer_t shadow_gpu_obs = {
    shadow_display_start, shadow_gpu_vblank, shadow_polygon, NULL
};

static void shadow_present_cb(cpu_t *c, void *context) {
    frame_lookahead_t *la = context;
    /* Abort immediately if the shadow guest tried to initiate disc or card I/O. */
    if (c->hw->cd.reading || c->hw->cards[0].operation || c->hw->cards[1].operation) {
        la->aborted = 1;
        cpu_stop(c, "lookahead io abort");
        return;
    }
    if (la->done || la->aborted || la->vblanks > la->max_vblanks)
        cpu_stop(c, la->done ? "lookahead complete" : "lookahead bound");
}

static void shadow_spu_irq(void *context) {
    cpu_t *c = context;
    hw_irq_raise(c, 9);
}

static int shadow_form_runs(frame_lookahead_t *la) {
    size_t i = 0;
    la->run_count = 0;
    while (i < la->projection_count) {
        size_t j = i + 1, k;
        frame_identity_run_t *r;
        uint64_t key;
        while (j < la->projection_count && la->projections[j].run == la->projections[i].run) ++j;
        if (!grow_buf((void **)&la->runs, &la->run_capacity, la->run_count + 1, sizeof(*r))) return 0;
        r = &la->runs[la->run_count];
        r->first = (uint32_t)i;
        r->count = (uint32_t)(j - i);
        r->setup = la->projections[i].run;
        r->previous = r->match = FRAME_IDENTITY_HELD;
        r->repeats = 0;
        key = mix64(0, r->count);
        for (k = i; k < j; ++k) {
            const int16_t *v = la->projections[k].input;
            key = mix64(key, (uint64_t)(uint16_t)v[0] | (uint64_t)(uint16_t)v[1] << 16 |
                             (uint64_t)(uint16_t)v[2] << 32);
            la->projections[k].run = (uint32_t)la->run_count;
        }
        r->key = key;
        ++la->run_count;
        i = j;
    }
    return 1;
}

frame_lookahead_t *frame_lookahead_create(void) {
    frame_lookahead_t *la = calloc(1, sizeof(*la));
    if (!la) return NULL;
    la->cpu = calloc(1, sizeof(*la->cpu));
    la->hw = calloc(1, sizeof(*la->hw));
    la->gpu = gpu_create();
    la->spu = spu_create();
    if (!la->cpu || !la->hw || !la->gpu || !la->spu) {
        frame_lookahead_destroy(la);
        return NULL;
    }
    gpu_observe(la->gpu, &shadow_gpu_obs, la);
    spu_set_irq(la->spu, shadow_spu_irq, la->cpu);
    return la;
}

void frame_lookahead_destroy(frame_lookahead_t *la) {
    if (!la) return;
    if (la->gpu) gpu_observe(la->gpu, NULL, NULL);
    free(la->gpu);
    if (la->spu) spu_destroy(la->spu);
    free(la->hw);
    free(la->cpu);
    free(la->setups);
    free(la->projections);
    free(la->runs);
    free(la);
}

void frame_lookahead_invalidate(frame_lookahead_t *la) {
    if (!la) return;
    if (la->valid) ++la->stats.invalidations;
    la->valid = 0;
    la->interval = 0;
}

int frame_lookahead_can_speculate(const cpu_t *c) {
    unsigned i;
    if (!c || !c->hw || !c->hw->gpu) return 0;
    if (c->halted || c->hw->syncing || c->hw->in_exception || c->fault_instructions || c->native_pin_count)
        return 0;
    if (c->hw->cd.reading || c->hw->cards[0].operation || c->hw->cards[1].operation)
        return 0;
    for (i = 2; i <= c->dispatch_depth && i <= STACK_DEPTH; ++i)
        if (c->trampolines[i].active) return 0;
    return 1;
}

int frame_lookahead_speculate(frame_lookahead_t *la, const cpu_t *real_cpu,
                              uint64_t frame_number, uint32_t tag,
                              unsigned max_vblanks, uint64_t max_instructions) {
    void (*saved_safe)(cpu_t *);
    void (*saved_miss)(cpu_t *, uint32_t);
    void (*saved_gte)(cpu_t *, uint32_t);
    int dx, dy, dw, dh, rgb24, enabled;
    if (!la || !frame_lookahead_can_speculate(real_cpu)) return 0;
    ++la->stats.attempts;
    la->valid = 0;
    la->done = 0;
    la->aborted = 0;
    la->vblanks = 0;
    la->interval = 0;
    la->max_vblanks = max_vblanks ? max_vblanks : 6;
    la->setup_count = la->projection_count = la->run_count = 0;

    /* Fast read-only snapshot of guest CPU and HW state (~2.1 MB). */
    memcpy(la->cpu, real_cpu, sizeof(*la->cpu));
    memcpy(la->hw, real_cpu->hw, sizeof(*la->hw));
    gpu_copy(la->gpu, real_cpu->hw->gpu);
    gpu_display(la->gpu, &dx, &dy, &dw, &dh, &rgb24, &enabled);
    la->display_start = ((uint32_t)dx & 0x3ffu) | (((uint32_t)dy & 0x1ffu) << 10);
    la->have_start = 1;

    /* Strictly isolate the shadow from all host I/O, callbacks, and profilers. */
    la->cpu->hw = la->hw;
    la->cpu->log = NULL;
    la->cpu->log_context = NULL;
    la->cpu->interp_profile = NULL;
    la->cpu->overlay_profile = NULL;
    la->cpu->pc_profile = NULL;
    la->cpu->pc_profile_active = 0;
    la->cpu->depth = 0;
    la->cpu->dispatch_depth = 0;
    la->cpu->native_pin_count = 0;
    la->cpu->halted = 0;
    la->cpu->stall_limit = 0;
    memset(la->cpu->trampolines, 0, sizeof(la->cpu->trampolines));
    la->cpu->instruction_limit = c_instructions(la->cpu) + (max_instructions ? max_instructions : 3000000u);

    la->hw->gpu = la->gpu;
    la->hw->spu = la->spu;
    la->hw->present = shadow_present_cb;
    la->hw->present_context = la;
    la->hw->cd.file = NULL;
    la->hw->cd.lba_reads = NULL;
    la->hw->cd.lba_dma = NULL;
    la->hw->cd.reading = 0;
    la->hw->cd.read_due = HW_NEVER;
    la->hw->cd.command_due = HW_NEVER;
    la->hw->cd.second_due = HW_NEVER;
    la->hw->cards[0].operation = la->hw->cards[1].operation = 0;
    la->hw->cards[0].due = la->hw->cards[1].due = HW_NEVER;
    spu_set_irq(la->spu, shadow_spu_irq, la->cpu);
    hw_reschedule(la->cpu);

    saved_safe = dispatch_safe_point;
    saved_miss = dispatch_miss;
    saved_gte = interp_gte_command;
    dispatch_safe_point = NULL;
    dispatch_miss = NULL;
    interp_gte_command = frame_identity_gte_command;
    active_shadow = la;
    frame_identity_set_shadow(la->cpu, shadow_rtps_cb, shadow_rtpt_cb);

    la->cpu->stop_armed = 1;
    if (!setjmp(la->cpu->stop)) {
        dispatch(la->cpu, la->cpu->pc);
    }
    la->cpu->stop_armed = 0;

    frame_identity_set_shadow(NULL, NULL, NULL);
    active_shadow = NULL;
    interp_gte_command = saved_gte;
    dispatch_safe_point = saved_safe;
    dispatch_miss = saved_miss;

    if (!la->done || la->aborted || !la->projection_count || !shadow_form_runs(la)) {
        ++la->stats.aborts;
        la->valid = 0;
        return 0;
    }

    memset(&la->frame, 0, sizeof(la->frame));
    la->frame.number = frame_number;
    la->frame.vblank = la->interval;
    la->frame.display_start = la->display_start;
    la->frame.tag = tag;
    la->frame.setup_count = (uint32_t)la->setup_count;
    la->frame.run_count = (uint32_t)la->run_count;
    la->frame.projection_count = (uint32_t)la->projection_count;
    la->frame.setups = la->setups;
    la->frame.runs = la->runs;
    la->frame.projections = la->projections;

    la->valid = 1;
    ++la->stats.hits;
    la->stats.last_interval = la->interval;
    la->stats.last_projections = la->projection_count;
    return 1;
}

const frame_identity_frame_t *frame_lookahead_frame(const frame_lookahead_t *la) {
    return la && la->valid ? &la->frame : NULL;
}

uint64_t frame_lookahead_interval(const frame_lookahead_t *la) {
    return la && la->valid ? la->interval : 0;
}

frame_lookahead_stats_t frame_lookahead_stats(const frame_lookahead_t *la) {
    frame_lookahead_stats_t z;
    memset(&z, 0, sizeof(z));
    return la ? la->stats : z;
}
