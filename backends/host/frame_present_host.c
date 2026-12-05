#include "frame_present_host.h"
#include "frame_identity_host.h"
#include "frame_identity.h"
#include "frame_lookahead.h"
#include "frame_present.h"
#include "frame_record.h"
#include "frame_skeleton.h"
#include "ff8_ram_layout.h"
#include "hw.h"
#ifdef FF8_PGXP
#include "pgxp.h"
#endif
#ifdef FF8_VULKAN
#include "vulkan_renderer.h"
#endif
#include <SDL.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What the guest hands the presenter, in order, when another thread draws
 * (host_frame_present_queue): a tag byte, the payload's length, the payload. */
enum {
    EVENT_GP0, EVENT_GP1, EVENT_READ, EVENT_VBLANK, EVENT_COMMAND, EVENT_CORNERS,
    EVENT_FRAME, EVENT_SYNC, EVENT_LOOKAHEAD, EVENT_TELEMETRY
};

typedef struct {
    uint8_t *data;
    size_t size, capacity;
    int failed;
} buffer_t;

static struct {
    frame_present_t *present;
    frame_lookahead_t *lookahead;
    gpu_t *guest;
    const cpu_t *guest_cpu;
    uint64_t last_frame_number;
    uint64_t speculated_frame;
    uint32_t last_tag;
    int running, queued;
    int precision;           /* PGXP's corners are taken for the presenter */
    /* The queue: the guest thread stages a complete VBlank in staging and
     * commits it atomically into incoming on VBlank; the drawing thread takes
     * incoming whole and works through it outside the lock. */
    SDL_mutex *lock;
    buffer_t staging, incoming, working;
    double last_t;
    uint64_t last_t_end;
    int last_t_valid;
    frame_record_bytes_t frame, lookahead_bytes;
    frame_record_frame_t parsed, lookahead_parsed;
    void (*rebind)(gpu_t *);
} h;

static void put(buffer_t *b, unsigned tag, const void *a, size_t na, const void *c, size_t nc) {
    size_t need = 5 + na + nc;
    uint32_t size = (uint32_t)(na + nc);
    if (b->failed) return;
    if (b->size + need > b->capacity) {
        size_t n = b->capacity ? b->capacity * 2 : 1 << 20;
        uint8_t *d;
        while (n < b->size + need) n *= 2;
        if (!(d = realloc(b->data, n))) { b->failed = 1; return; }
        b->data = d; b->capacity = n;
    }
    b->data[b->size] = (uint8_t)tag;
    memcpy(b->data + b->size + 1, &size, 4);
    if (na) memcpy(b->data + b->size + 5, a, na);
    if (nc) memcpy(b->data + b->size + 5 + na, c, nc);
    b->size += need;
}

/* Frees the guest copies a queue still holds. */
static void release(buffer_t *b) {
    size_t i = 0;
    while (i + 5 <= b->size) {
        uint32_t size;
        memcpy(&size, b->data + i + 1, 4);
        if (b->data[i] == EVENT_SYNC) {
            gpu_t *copy;
            memcpy(&copy, b->data + i + 5 + 8, sizeof(copy));
            free(copy);
        }
        i += 5 + size;
    }
    b->size = 0;
}

static void stage(unsigned tag, const void *a, size_t na, const void *c, size_t nc) {
    put(&h.staging, tag, a, na, c, nc);
}

/* Commits the guest's completed VBlank atomically to incoming so the presenter
 * thread never drains mid-VBlank (e.g. between GP1(05h) and battle HUD DMA). */
static void commit_staged(void) {
    if (!h.staging.size && !h.staging.failed) return;
    SDL_LockMutex(h.lock);
    if (h.staging.failed) {
        h.incoming.failed = 1;
        release(&h.staging);
        h.staging.failed = 0;
    } else if (!h.incoming.size && !h.incoming.failed) {
        buffer_t t = h.incoming;
        h.incoming = h.staging;
        h.staging = t;
        h.staging.size = 0;
    } else if (!h.incoming.failed) {
        size_t need = h.incoming.size + h.staging.size;
        if (need > h.incoming.capacity) {
            size_t n = h.incoming.capacity ? h.incoming.capacity * 2 : 1 << 20;
            uint8_t *d;
            while (n < need) n *= 2;
            if (!(d = realloc(h.incoming.data, n))) {
                h.incoming.failed = 1;
                release(&h.staging);
            } else {
                h.incoming.data = d; h.incoming.capacity = n;
            }
        }
        if (!h.incoming.failed) {
            memcpy(h.incoming.data + h.incoming.size, h.staging.data, h.staging.size);
            h.incoming.size += h.staging.size;
            h.staging.size = 0;
        }
    } else {
        release(&h.staging);
    }
    SDL_UnlockMutex(h.lock);
}

static void event(unsigned tag, const void *a, size_t na, const void *c, size_t nc) {
    SDL_LockMutex(h.lock);
    put(&h.incoming, tag, a, na, c, nc);
    SDL_UnlockMutex(h.lock);
}

static void tap_gp0(void *context, const uint8_t *words, unsigned count) {
    (void)context;
    if (h.queued) stage(EVENT_GP0, words, (size_t)count * 4, NULL, 0);
    else frame_present_gp0(h.present, words, count);
}
static void tap_gp1(void *context, uint32_t word) {
    (void)context;
    if (h.queued) stage(EVENT_GP1, &word, 4, NULL, 0);
    else frame_present_gp1(h.present, word);
}
static void tap_read(void *context) {
    (void)context;
    if (h.queued) stage(EVENT_READ, NULL, 0, NULL, 0);
    else frame_present_read(h.present);
}
static void tap_vblank(void *context) {
    (void)context;
    if (h.queued) {
        stage(EVENT_VBLANK, NULL, 0, NULL, 0);
        commit_staged();
    } else frame_present_vblank(h.present);
}
static const gpu_tap_t tap = {tap_gp0, tap_gp1, tap_read, tap_vblank};

static void command(void *context, const uint32_t *packet, unsigned count, uint64_t polygon) {
    (void)context;
    if (h.queued) stage(EVENT_COMMAND, &polygon, 8, packet, (size_t)count * 4);
    else frame_present_command(h.present, packet, count, polygon);
#ifdef FF8_PGXP
    /* PGXP resolves a corner on the guest's GPU, which is about to draw it:
     * the presentation GPU, drawing the packet again, cannot ask. */
    if (h.precision && (packet[0] >> 24) >= 0x20 && (packet[0] >> 24) < 0x40) {
        pgxp_vertex_t v[4] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
        float corner[4][3];
        unsigned i, mask = pgxp_packet(h.guest, packet, v);
        if (!mask) return;
        for (i = 0; i < 4; ++i) { corner[i][0] = v[i].x; corner[i][1] = v[i].y; corner[i][2] = v[i].w; }
        if (h.queued) {
            uint8_t payload[12 + sizeof(corner)];
            uint32_t m = mask;
            memcpy(payload, &polygon, 8); memcpy(payload + 8, &m, 4); memcpy(payload + 12, corner, sizeof(corner));
            stage(EVENT_CORNERS, payload, sizeof(payload), NULL, 0);
        }
        else frame_present_corners(h.present, polygon, mask, corner);
    }
#endif
}

static uint16_t read_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void capture_battle_telemetry(const cpu_t *c, frame_battle_telemetry_t *t) {
    unsigned i;
    memset(t, 0, sizeof(*t));
    if (!c) return;
    t->mode = read_u16_le(c->ram + FF8_MODE);
    if (t->mode != 3u) return;
    for (i = 0; i < 3; ++i) {
        uint32_t off = i * FF8_BATTLE_SLOT_STRIDE;
        uint16_t max_hp = read_u16_le(c->ram + FF8_BATTLE_MAX_HP + off);
        t->party_hp[i] = read_u16_le(c->ram + FF8_BATTLE_CUR_HP + off);
        t->party_atb[i] = read_u16_le(c->ram + FF8_BATTLE_ATB + off);
        if (max_hp > 0) ++t->active_party;
    }
    for (i = 3; i < 7; ++i) {
        uint32_t off = i * FF8_BATTLE_SLOT_STRIDE;
        if (read_u16_le(c->ram + FF8_BATTLE_MAX_HP + off) > 0 &&
            read_u16_le(c->ram + FF8_BATTLE_CUR_HP + off) > 0)
            ++t->active_enemies;
    }
}

static void sink(void *context, const frame_identity_frame_t *f) {
    int x, y, w, hh, rgb24, enabled;
    frame_battle_telemetry_t tel;
    (void)context;
    h.last_frame_number = f->number;
    h.last_tag = f->tag;
    capture_battle_telemetry(h.guest_cpu, &tel);
    if (h.queued) stage(EVENT_TELEMETRY, &tel, sizeof(tel), NULL, 0);
    else frame_present_telemetry(h.present, &tel);
    gpu_display(h.guest, &x, &y, &w, &hh, &rgb24, &enabled);
    if (h.queued) {
        int32_t size[2];
        size[0] = w; size[1] = hh;
        h.frame.size = 0;
        frame_record_serialize(&h.frame, f);
        /* Without the four-byte tag the stream gives each frame, as frame_record_parse takes it. */
        if (!h.frame.failed) stage(EVENT_FRAME, size, sizeof(size), h.frame.data + 4, h.frame.size - 4);
    } else frame_present_frame(h.present, f, w, hh);
}

#ifdef FF8_VULKAN
static void keep(void *context) { (void)context; host_gpu_checkpoint(frame_present_gpu(h.present), 0); }
static void put_back(void *context) { (void)context; host_gpu_checkpoint(frame_present_gpu(h.present), 1); }
static void between(void *context, int on) { (void)context; host_gpu_between(on); }
static void fx_phase(void *context, float alpha, int has_residual,
                     uint64_t frame_id, int is_cut, int end_of_draw) {
    (void)context;
    host_gpu_fx_phase(alpha, has_residual, frame_id, is_cut, end_of_draw);
}
static void fx_residual(void *context, int is_residual) {
    (void)context;
    host_gpu_fx_residual(is_residual);
}
#endif

/* The guest's GPU as it stands, handed to the presenter: directly, or as a
 * copy in the queue that the drawing thread takes up in its turn. */
static void sync_with(gpu_t *guest) {
    uint64_t polygon = frame_identity_totals().polygons;
    gpu_t *copy;
    if (!h.queued) { frame_present_sync(h.present, guest, polygon); return; }
    release(&h.staging);
    h.staging.failed = 0;
    if (!(copy = gpu_create())) return;
    gpu_copy(copy, guest);
    event(EVENT_SYNC, &polygon, 8, &copy, sizeof(copy));
}

static void attach(cpu_t *c) {
    h.guest = c->hw->gpu;
    h.guest_cpu = c;
    if (h.lookahead) frame_lookahead_invalidate(h.lookahead);
    gpu_tap(h.guest, &tap, NULL);
    frame_identity_rebind(h.guest);
    sync_with(h.guest);
}

int host_frame_present_start(cpu_t *c, int fractions, int precision) {
    frame_identity_config_t config;
    if (h.running) return 1;
    memset(&h, 0, sizeof(h));
    if (frame_identity_running()) {
        fprintf(stderr, "Smooth motion cannot run with the frame identity developer switches\n");
        return 0;
    }
    if (!(h.lock = SDL_CreateMutex())) return 0;
    if (!(h.present = frame_present_create())) { SDL_DestroyMutex(h.lock); h.lock = NULL; return 0; }
    h.lookahead = frame_lookahead_create();
    frame_present_fractions(h.present, fractions);
    frame_present_enhanced(h.present, 1);
#ifdef FF8_PGXP
    h.precision = fractions ? precision : 0;
#else
    (void)precision;
#endif
    frame_present_precision(h.present, h.precision);
#ifdef FF8_VULKAN
    {
        frame_present_renderer_t renderer = {keep, put_back, between, NULL};
        frame_present_renderer(h.present, &renderer);
        frame_present_fx_callback(h.present, fx_phase, NULL);
        frame_present_residual_callback(h.present, fx_residual, NULL);
        host_gpu_checkpoints(1);
    }
#endif
    memset(&config, 0, sizeof(config));
    config.sink = sink; config.classify = host_frame_identity_classify; config.command = command;
    if (!frame_identity_start(c->hw->gpu, &config)) {
        frame_lookahead_destroy(h.lookahead);
        frame_present_destroy(h.present); SDL_DestroyMutex(h.lock); memset(&h, 0, sizeof(h));
        return 0;
    }
    host_frame_identity_bind(1);
    h.running = 1;
    attach(c);
    return 1;
}

int host_frame_present_running(void) { return h.running; }
gpu_t *host_frame_present_gpu(void) { return h.running ? frame_present_gpu(h.present) : NULL; }

void host_frame_present_queue(int on, void (*rebind)(gpu_t *)) {
    if (!h.running) return;
    if (!on && h.queued) commit_staged();
    SDL_LockMutex(h.lock);
    h.queued = on; h.rebind = rebind;
    SDL_UnlockMutex(h.lock);
}

/* On the drawing thread: everything the guest queued since, in order. */
static void drain(void) {
    size_t i = 0;
    buffer_t t;
    SDL_LockMutex(h.lock);
    t = h.working; h.working = h.incoming; h.incoming = t;
    h.incoming.size = 0; h.incoming.failed = 0;
    SDL_UnlockMutex(h.lock);
    if (h.working.failed) {
        /* Out of memory on the way: what was queued is lost, and so is the
         * history; nothing is blended until the presenter starts over. */
        release(&h.working);
        h.working.failed = 0;
        return;
    }
    while (i + 5 <= h.working.size) {
        unsigned tag = h.working.data[i];
        uint32_t size;
        const uint8_t *p = h.working.data + i + 5;
        memcpy(&size, h.working.data + i + 1, 4);
        switch (tag) {
        case EVENT_GP0: frame_present_gp0(h.present, p, size / 4); break;
        case EVENT_GP1: { uint32_t w; memcpy(&w, p, 4); frame_present_gp1(h.present, w); break; }
        case EVENT_READ: frame_present_read(h.present); break;
        case EVENT_VBLANK: frame_present_vblank(h.present); break;
        case EVENT_COMMAND: {
            uint64_t polygon;
            uint32_t words[12];
            unsigned n = (size - 8) / 4;
            memcpy(&polygon, p, 8);
            if (n > 12) n = 12;
            memcpy(words, p + 8, (size_t)n * 4);
            frame_present_command(h.present, words, n, polygon);
            break;
        }
        case EVENT_CORNERS: {
            uint64_t polygon;
            uint32_t mask;
            float corner[4][3];
            memcpy(&polygon, p, 8); memcpy(&mask, p + 8, 4); memcpy(corner, p + 12, sizeof(corner));
            frame_present_corners(h.present, polygon, mask, corner);
            break;
        }
        case EVENT_FRAME: {
            int32_t wh[2];
            memcpy(wh, p, sizeof(wh));
            if (frame_record_parse(&h.parsed, p + sizeof(wh), size - sizeof(wh)))
                frame_present_frame(h.present, &h.parsed.frame, wh[0], wh[1]);
            break;
        }
        case EVENT_TELEMETRY: {
            frame_battle_telemetry_t tel;
            if (size == sizeof(tel)) {
                memcpy(&tel, p, sizeof(tel));
                frame_present_telemetry(h.present, &tel);
            }
            break;
        }
        case EVENT_LOOKAHEAD: {
            uint64_t interval;
            if (size >= sizeof(interval)) {
                memcpy(&interval, p, sizeof(interval));
                if (size > sizeof(interval) &&
                    frame_record_parse(&h.lookahead_parsed, p + sizeof(interval), size - sizeof(interval)))
                    frame_present_lookahead(h.present, &h.lookahead_parsed.frame, interval);
            }
            break;
        }
        case EVENT_SYNC: {
            uint64_t polygon;
            gpu_t *copy;
            memcpy(&polygon, p, 8);
            memcpy(&copy, p + 8, sizeof(copy));
            frame_present_sync(h.present, copy, polygon);
            free(copy);
            /* The renderer starts again from the new state, here, where it draws. */
            if (h.rebind) h.rebind(frame_present_gpu(h.present));
            break;
        }
        default: break;
        }
        i += 5 + size;
    }
    h.working.size = 0;
}

void host_frame_present_take(void) { if (h.queued) drain(); }

gpu_t *host_frame_present_draw(cpu_t *c, double since, int whole) {
    double t;
    if (h.queued) drain();
    else if (c && c->hw->gpu != h.guest) host_frame_present_restored(c);
    if (whole) {
        h.last_t_valid = 0;
        t = -1;
    } else {
        const frame_present_clock_t *k = frame_present_timing(h.present);
        t = (double)frame_present_vblanks(h.present) + since;
        if (h.queued && k->ready) {
            if (h.last_t_valid && h.last_t_end == k->end && t < h.last_t && h.last_t - t < 1.5)
                t = h.last_t;
            h.last_t = t;
            h.last_t_end = k->end;
            h.last_t_valid = 1;
        } else {
            h.last_t_valid = 0;
        }
    }
    frame_present_draw(h.present, t);
    return frame_present_gpu(h.present);
}

void host_frame_present_speculate(const cpu_t *c) {
    const frame_identity_frame_t *fut;
    uint64_t interval;
    if (!h.running || !h.lookahead || !c) return;
    /* Run speculative lookahead once per battle game frame (mode 3). */
    if ((h.last_tag & 0xffffu) != 3u) return;
    if (h.speculated_frame == h.last_frame_number || !h.last_frame_number) return;
    h.speculated_frame = h.last_frame_number;
    if (!frame_lookahead_speculate(h.lookahead, c, h.last_frame_number + 1, h.last_tag, 6, 3000000u))
        return;
    fut = frame_lookahead_frame(h.lookahead);
    interval = frame_lookahead_interval(h.lookahead);
    if (!fut) return;
    if (h.queued) {
        h.lookahead_bytes.size = 0;
        frame_record_serialize(&h.lookahead_bytes, fut);
        if (!h.lookahead_bytes.failed && h.lookahead_bytes.size > 4)
            event(EVENT_LOOKAHEAD, &interval, sizeof(interval),
                  h.lookahead_bytes.data + 4, h.lookahead_bytes.size - 4);
    } else {
        frame_present_lookahead(h.present, fut, interval);
    }
}

void host_frame_present_restored(cpu_t *c) {
    if (!h.running) return;
    if (h.guest && h.guest != c->hw->gpu) gpu_tap(h.guest, NULL, NULL);
    attach(c);
}

void host_frame_present_stop(int report) {
    if (!h.running) return;
    host_frame_identity_bind(0);
    if (h.guest) gpu_tap(h.guest, NULL, NULL);
#ifdef FF8_VULKAN
    host_gpu_checkpoints(0);
#endif
    frame_identity_stop();
    release(&h.staging); release(&h.incoming); release(&h.working);
    if (report) {
        frame_present_totals_t t = frame_present_totals(h.present);
        const frame_present_clock_t *k = frame_present_timing(h.present);
        fprintf(stderr, "Smooth motion: draws=%" PRIu64 " blended=%" PRIu64 " between=%" PRIu64 " holds=%" PRIu64
                " skips=%" PRIu64 " advances=%" PRIu64 " settles=%" PRIu64 " syncs=%" PRIu64 " failures=%" PRIu64 "\n",
                t.draws, t.blended, k->between, k->holds, k->skips, t.advances, t.settles, t.syncs, t.failures);
        if (h.precision)
            fprintf(stderr, "Smooth motion corners: blended=%" PRIu64 " pgxp=%" PRIu64 " whole=%" PRIu64 "\n",
                    t.corners_blended, t.corners_pgxp, t.corners_whole);
    }
    frame_lookahead_destroy(h.lookahead);
    frame_present_destroy(h.present);
    free(h.staging.data); free(h.incoming.data); free(h.working.data);
    frame_record_bytes_free(&h.frame); frame_record_frame_free(&h.parsed);
    frame_record_bytes_free(&h.lookahead_bytes); frame_record_frame_free(&h.lookahead_parsed);
    SDL_DestroyMutex(h.lock);
    memset(&h, 0, sizeof(h));
}
