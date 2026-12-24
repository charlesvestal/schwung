/* shadow_chain_mgmt.c - Chain management, master FX, param handling, boot init
 * Extracted from schwung_shim.c for maintainability. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <math.h>
#include <time.h>
#include <strings.h>  /* strcasecmp */

#include "shadow_chain_mgmt.h"
#include "step_chance.h"
#include "lane_trace.h"
#include "lane_store.h"   /* LANE_SLOT_PENDING */
#include "playhead_anchor.h"
#include "clip_state.h"       /* CLIP_TRACKS / CLIP_SLOTS */
#include "shadow_fx_key.h"    /* shadow_key_is_fx_module — header-only so tests/host can run it */
#include "step_plock.h"       /* a held step button -> a phase, in one place */
#include "fx_load_gate.h"     /* the load gate's three-state answer — header-only, likewise */
#include "host_version.h"      /* min_host_version refusal before dlopen (#643) */
#include "slot_load_job.h"    /* which slot writes load a module — header-only, likewise */
#include "shim_worker.h"   /* shim_rt_audit_note_module, shim_param_slow */
#include "param_slow.h"    /* attribute a serve that ate the frame — header-only */
#include "master_fx_key.h"    /* master_fx_route_* — header-only so tests/host can run it */
#include "shadow_scene_bus.h" /* scenes on Master FX and the send buses */
#include "master_fx_snapshot.h" /* master_fx_snapshot_* — likewise */
#include "master_fx_saved_state.h" /* object or opaque-string state at boot */
#include "fx_midi_filter.h"   /* fx_midi_channel_accepts — header-only so tests/host can run it */
#include "chain_permute.h"    /* insert/remove/move as an array permutation; shared with the chain DSP */
#include "shadow_set_pages.h"
#include "shadow_sampler.h"
#include "shadow_dbus.h"
#include "song_abl_mix.h"
#include "shadow_state.h"
#include "shadow_midi.h"
#include "unified_log.h"
#include "schwung_trace.h"   /* Phase 2b: emit param.serve as a child of the JS param.get span */
#include "move_model_sync.h"
#include "move_model.h"
#include "shadow_transport.h"   /* shadow_transport_beat_position */


/* Weak no-op for the RT-thread audit's module attribution.
 *
 * The shim worker owns the real one; its strong definition overrides this
 * whenever it is in the link. This exists because the host tests compile
 * shadow_chain_mgmt.c on its own, and a hard reference to a worker symbol made
 * test_master_fx_cache_ownership fail to link — a diagnostic must not force
 * every consumer of the chain manager to drag in the worker and its deps.
 *
 * A weak DECLARATION is the more obvious shape and is ELF-only: Darwin does
 * not resolve an undefined weak symbol to null, so that version linked in CI
 * and failed on the dev machine. A weak definition works on both.
 */
__attribute__((weak)) void shim_rt_audit_note_module(const char *id) { (void)id; }

/* The slot loader thread lives in the shim worker for the same reason, and
 * these weak fallbacks mean "no loader": shadow_slot_load_post then declines
 * and the write runs synchronously, exactly as it did before the loader. */
__attribute__((weak)) int shim_slot_loader_start(void (*run)(void)) { (void)run; return 0; }
__attribute__((weak)) void shim_slot_loader_wake(void) { }

/* ============================================================================
 * Globals
 * ============================================================================ */

/* Defined further down, next to the slot activation probe it is the inverse of. */
static void shadow_slot_clear_all_modules(void *instance);

/* Chain slot state */
shadow_chain_slot_t shadow_chain_slots[SHADOW_CHAIN_INSTANCES];
volatile int shadow_solo_count = 0;
volatile int shadow_outside_solo = 0;
volatile int shadow_song_outside_solo = 0;
const char *shadow_chain_default_patches[SHADOW_CHAIN_INSTANCES] = {
    "",  /* No default patch - user must select */
    "",
    "",
    ""
};

/* Chain DSP plugin state */
void *shadow_dsp_handle = NULL;
const plugin_api_v2_t *shadow_plugin_v2 = NULL;
void (*shadow_chain_set_inject_audio)(void *instance, int16_t *buf, int frames) = NULL;
void (*shadow_chain_set_external_fx_mode)(void *instance, int mode) = NULL;
void (*shadow_chain_process_fx)(void *instance, int16_t *buf, int frames) = NULL;
int (*shadow_chain_fx_requires_continuous)(void *instance) = NULL;
int (*shadow_chain_synth_requires_continuous)(void *instance) = NULL;
void (*shadow_chain_drain_sends)(void *instance, int16_t *const *accum,
                                 int n_sends, int frames,
                                 int slot_volume_0_127) = NULL;
void (*shadow_chain_drain_main_send)(void *instance, int16_t *const *accum,
                                     int n_sends, const int16_t *post_fx,
                                     int frames, int slot_volume_0_127) = NULL;
int (*shadow_chain_take_midi_tick_wake)(void *instance) = NULL;
/* A staged module swap (chain_synth_load.c / chain_fx_load.c): stage on the
 * slot loader, fade + commit on the callback, retire on the loader. All three
 * or none: a chain DSP without them falls back to parking the slot. */
int (*shadow_chain_load_stage)(void *instance, const char *key, const char *value) = NULL;
int (*shadow_chain_load_swap_step)(void *instance, int force) = NULL;
void (*shadow_chain_load_retire)(void) = NULL;
uint32_t (*shadow_chain_set_scene_morph)(void *, uint8_t, uint8_t, float, uint8_t, uint8_t) = NULL;
int (*shadow_chain_take_lane_edit)(void *instance, uint32_t *jid, int *kind) = NULL;
/* Optional, and NULL on any chain built before automation lanes. A NULL here
 * is "phase unknown" for every slot: the call site is guarded, which is the
 * only degradation that is safe -- see the plan's ABI note for why this is a
 * dlsym and not a host_api_v1_t field. */
void (*shadow_chain_set_clip_phase)(void *instance, int valid,
                                    double phase_beats, double loop_len,
                                    int track, int clip_slot, int fp_valid,
                                    const double *fp) = NULL;
/* Step chance's A:B clock (chain_chance.c). NULL on an older chain: the pass
 * then stays unknown there, and an unknown pass plays every note. */
void (*shadow_chain_set_clip_pass)(void *instance, long pass) = NULL;
host_api_v1_t shadow_host_api;

/* Global send buses. Zero-initialised BSS: every position empty, both returns
 * down, no A->B. That resting state is what makes shadow_send_bus_active()
 * false for both buses until something is actually configured, which is what
 * keeps an unused send free in the mix path. */
master_fx_slot_t shadow_send_fx_slots[SEND_BUSES][SEND_FX_SLOTS];
volatile int shadow_send_return_level[SEND_BUSES];
volatile int shadow_send_a_to_b;
volatile int shadow_scene_return_ov[SEND_BUSES] = { -1, -1 };
volatile int shadow_scene_a_to_b_ov = -1;

/* Look up the slot owning a chain plugin instance and return its live
 * receive channel. Used by chain MIDI FX in Pre mode to address Move
 * tracks via the recv channel (not the synth-internal forward_channel). */
static int shadow_chain_slot_recv_channel(void *instance) {
    if (!instance) return -2;
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        if (shadow_chain_slots[i].instance == instance) {
            return shadow_chain_slots[i].channel;
        }
    }
    return -2;
}

/* Slot N rides Move track N. That binding is not new: the shim already builds
 * a slot as move_track[s] + synth[s], so the four slot stems ARE the four
 * tracks.
 *
 * Returns 1 with *phase_beats (CLIP time, beats) and *loop_len filled, else 0
 * for "phase UNKNOWN" -- which is NOT phase 0 and must never be substituted
 * for one. *clip_slot and *fp_valid/fp answer IDENTITY and are filled even
 * when the function returns 0 (stopped, say), because a p-lock is written with
 * the transport stopped and must still know the clip.
 *
 * FROM MOVE'S LIVE SONG MODEL (move_model.h), not inferred. What this used to
 * reconstruct from session-pad LEDs, step-strip pixels, a playhead anchor and
 * a Song.abl ~10 s stale -- ~365 lines, still wrong for a brand-new clip -- is
 * read: the track's current clip (PlayingState: the PLAYING clip, or with the
 * transport stopped the SELECTED one, exactly what Move's step editor shows,
 * including through a launch's queue window), its region and loop, and the
 * transport beat it launched on (the quantised boundary itself).
 *
 * "Now" is the shim's own interpolated MIDI-clock position rather than the
 * model's beat clock: the model's is refreshed by Move's UI thread about every
 * 20 ms, far too coarse to drive a parameter per 2.9 ms block, while the
 * clock is interpolated per block. Both restart at 0 on every Play.
 *
 * The fingerprint is {loop_start, loop_len, notes_len, notes_hash}: the
 * content half is a hash of Move's own notes blob, so it is current to the
 * edit too, and always valid -- there is no "provisional" take any more.
 *
 * RT: SPI callback. move_model_get() is a seqlock copy, no syscalls. */
/* The loop pass the last shadow_slot_clip_phase() computed for each slot, or
 * -1. Set by the same call, from the same model snapshot, so the phase and the
 * pass cannot describe different instants (step chance's A:B). */
long shadow_slot_clip_pass_last[CLIP_TRACKS] = { -1, -1, -1, -1 };

int shadow_slot_clip_phase(int slot, double *phase_beats, double *loop_len,
                           int *clip_slot, int *fp_valid, double *fp /* [4] */) {
    if (slot < 0 || slot >= CLIP_TRACKS || !phase_beats || !loop_len ||
        !clip_slot || !fp_valid || !fp) return 0;
    *clip_slot = -1;
    *fp_valid = 0;
    /* Cleared HERE, at the top: every failure path below returns 0 without
     * touching these, and NaN gives a caller that also misses the return
     * value no usable number rather than a plausible one. */
    *phase_beats = NAN;
    *loop_len = NAN;
    shadow_slot_clip_pass_last[slot] = -1;

    static move_model_t m;          /* 2.5 KB: static, off the callback's stack */
    /* A torn read leaves `m` as the last good snapshot (move_model_get): use
     * it. Returning "unknown" here released every lane for a block and ended
     * any recording pass on one preempted publish. */
    move_model_get(&m);
    if (!m.valid || !move_model_sync_active() || slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return 0;   /* ...but not a DEAD one */
    const mm_track_t *T = &m.track[slot];
    const int cs = (T->mode == 1) ? T->playing_slot : -1;
    if (cs < 0 || cs >= MM_SLOTS || cs >= CLIP_SLOTS || !T->slot[cs].exists) return 0;
    const mm_clip_t *c = &T->slot[cs];
    const double ls = c->loop_on ? c->loop_start : c->region_start;
    const double le = c->loop_on ? c->loop_end : c->region_end;
    if (!(le - ls > 0.0)) return 0;

    *clip_slot = cs;
    fp[0] = ls;
    fp[1] = le - ls;
    fp[2] = (double)c->notes_len;
    fp[3] = (double)(c->notes_hash & 0x7fffffffu);   /* the lane stores it as an int */
    *fp_valid = 1;

    /* THE PHASE IS SCHWUNG'S OWN CLOCK (MIDI clock since Start), measured
     * against Move's launch beat; the model's transport only VETOES. Its
     * run flag sits in a message whose offsets are pinned to one firmware
     * build, so on any other build clock_valid is 0 -- and gating on it made
     * automation silently stop playing after a Move update. Unknown: the
     * shim's transport (negative when stopped) is the whole answer. */
    const double now = shadow_transport_beat_position();
    if (now < 0.0 || (m.clock_valid && !m.playing)) return 0;   /* stopped: no phase */
    const double pos = mm_clip_position(c, T->start_beats, now);
    if (!(pos >= 0.0)) return 0;                                /* a one-shot that ended */
    shadow_slot_clip_pass_last[slot] = sc_clip_pass(c->region_start, c->loop_start, c->loop_end,
                                                    c->loop_on, T->start_beats, now);
    *phase_beats = pos;
    *loop_len = le - ls;
    return 1;
}

int shadow_inprocess_ready = 0;

/* Master FX slots */
master_fx_slot_t shadow_master_fx_slots[MASTER_FX_SLOTS];

/* Master FX LFOs */
lfo_state_t shadow_master_fx_lfos[MASTER_FX_LFO_COUNT];
static float mfx_lfo_base_value[MASTER_FX_LFO_COUNT];
static int mfx_lfo_base_valid[MASTER_FX_LFO_COUNT];
/* A SCENE driving a Master FX LFO field: the field holds the morph, `base`
 * the user's value, which every read and the config save answer instead. */
static struct { uint8_t on; float base; } mfx_lfo_scene[MASTER_FX_LFO_COUNT][8];
#define MFX_RUNTIME_CHAIN_PARAMS_MAX MASTER_FX_CHAIN_PARAMS_MAX
#define MFX_RUNTIME_CHAIN_PARAMS_REFRESH_MS 500
/* OWNED BUFFERS, NEVER NULL — same contract as master_fx_slot_t.chain_params_cache;
 * see the comment on that member for the SIGSEGV this shape once caused. These
 * three arrays are per-POSITION and must permute in lockstep with the slot
 * array: miss one and FX 3 serves FX 5's param metadata. */
static char *mfx_runtime_chain_params_cache[MASTER_FX_SLOTS];
static int mfx_runtime_chain_params_cached[MASTER_FX_SLOTS];
static uint64_t mfx_runtime_chain_params_last_fetch_ms[MASTER_FX_SLOTS];

/*
 * How long the Master FX chain IS, as opposed to how long it could be.
 *
 * Master FX was a fixed array of MASTER_FX_SLOTS positions and published
 * nothing, so the editor drew all eight — which is why an empty Master FX
 * looked like eight uninformative boxes after the cap was raised. Once a
 * position can be REMOVED, "where does the chain end" stops being derivable
 * from the cap at all, and CLAUDE.md's rule applies: bound loops by the
 * published count, never by the cap.
 *
 * Semantics: the length of the live prefix, holes included. A hole is legal
 * (picking None empties a position without shortening the chain, exactly as in
 * a slot chain's fx section), so unloading does NOT shrink this; only an
 * explicit remove does.
 */
static int mfx_fx_count = 0;

/*
 * The count a reader should trust: never less than "highest loaded + 1".
 *
 * Two paths load a position without going through a shape edit — boot restore
 * and a patch/config load — and neither has a count to set. If the stored
 * count could sit below a running module, that module would make sound and be
 * invisible to the editor. That is not hypothetical: it is exactly the
 * fx3_module bug of 2026-08-20, where fx_count answered 3 while the key that
 * names position 3 answered nothing, and a third FX ran unseen. So the
 * published count is repaired from the array rather than merely reported.
 */
static int mfx_fx_count_effective(void) {
    int n = mfx_fx_count;
    if (n < 0) n = 0;
    if (n > MASTER_FX_SLOTS) n = MASTER_FX_SLOTS;
    for (int i = MASTER_FX_SLOTS - 1; i >= n; i--) {
        if (shadow_master_fx_slots[i].instance) { n = i + 1; break; }
    }
    return n;
}

int shadow_master_fx_storage_ensure(void) {
    int all_present = 1;
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        if (!shadow_master_fx_slots[i].chain_params_cache) {
            shadow_master_fx_slots[i].chain_params_cache =
                calloc(1, MASTER_FX_CHAIN_PARAMS_MAX);
        }
        if (!mfx_runtime_chain_params_cache[i]) {
            mfx_runtime_chain_params_cache[i] =
                calloc(1, MASTER_FX_CHAIN_PARAMS_MAX);
        }
        if (!shadow_master_fx_slots[i].chain_params_cache ||
            !mfx_runtime_chain_params_cache[i]) {
            all_present = 0;
        }
    }
    if (!all_present) {
        /* Not fatal here, and deliberately not rolled back: whatever was
         * allocated stays, a later call fills the gaps, and no position can be
         * loaded meanwhile. Handling it HERE is the whole point — on the SPI
         * callback there is no answer to a failed malloc. */
        unified_log("shim", LOG_LEVEL_ERROR,
                    "Master FX: chain_params cache allocation failed; Master FX disabled");
    }
    return all_present;
}

/* MIDI out log file */
FILE *shadow_midi_out_log = NULL;

/* ============================================================================
 * Static state
 * ============================================================================ */

static chain_mgmt_host_t host;
static volatile int chain_mgmt_initialized = 0;

/* UI request tracking */
static uint32_t shadow_ui_request_seen = 0;

/* ============================================================================
 * Initialization
 * ============================================================================ */

/* ---- SCENES on the shim's own buses: the plugin access shadow_scene_bus.c
 * reads through (so tests/host can fake it). Scope 0 is Master FX, 1..2 the
 * send buses. A position mid-load answers no module: the scene waits. */
static void *scene_bus_slot_at(int scope, int pos) {
    master_fx_slot_t *m = NULL;
    if (scope == 0 && pos >= 0 && pos < MASTER_FX_SLOTS) m = &shadow_master_fx_slots[pos];
    else if (scope >= 1 && scope <= SEND_BUSES && pos >= 0 && pos < SEND_FX_SLOTS)
        m = &shadow_send_fx_slots[scope - 1][pos];
    return (m && m->instance && m->api) ? m : NULL;
}
static int scene_bus_positions(int scope) { return scope == 0 ? MASTER_FX_SLOTS : SEND_FX_SLOTS; }
static const char *scene_bus_module_id(void *s) { return ((master_fx_slot_t *)s)->module_id; }
static const char *scene_bus_chain_params(void *s) {
    master_fx_slot_t *m = s;
    return (m->chain_params_cached && m->chain_params_cache && m->chain_params_cache[0])
           ? m->chain_params_cache : NULL;
}
static int scene_bus_get(void *s, const char *k, char *buf, int len) {
    master_fx_slot_t *m = s;
    return m->api->get_param ? m->api->get_param(m->instance, k, buf, len) : -1;
}
static void scene_bus_set(void *s, const char *k, const char *v) {
    master_fx_slot_t *m = s;
    if (m->api->set_param) m->api->set_param(m->instance, k, v);
}
static const scene_bus_io_t scene_bus_io = {
    scene_bus_slot_at, scene_bus_positions, scene_bus_module_id,
    scene_bus_chain_params, scene_bus_get, scene_bus_set,
};

/* "master_fx:scenes:<verb>" / "send<N>:scenes:<verb>": the bus's own table.
 * Returns 1 when the request was served (and published). */
static int scene_bus_route_request(shadow_param_t *sp, uint8_t req_type, uint32_t req_id) {
    const char *k = sp->key;
    const char *c = strstr(k, ":scenes:");
    if (!c) return 0;
    int scope = shadow_scene_bus_scope(k, (int)(c - k));
    if (scope < 0) return 0;
    const char *verb = c + 8;
    if (req_type == 1) {
        sp->error = shadow_scene_bus_set_verb(scope, verb, sp->value) ? 0 : 14;
        sp->result_len = 0;
    } else {
        int n = shadow_scene_bus_get_verb(scope, verb, sp->value, SHADOW_PARAM_VALUE_LEN);
        if (n >= 0) { sp->error = 0; sp->result_len = n; }
        else { sp->value[0] = '\0'; sp->error = 14; sp->result_len = -1; }
    }
    shadow_param_publish_response(req_id);
    return 1;
}

/* ---- SCENES on the shim's own SETTINGS (the host scope). */
static const char *const MFX_LFO_FIELDS[8] = {
    "enabled", "shape", "rate_hz", "rate_div", "sync", "depth", "polarity", "phase_offset",
};
static int mfx_lfo_field_index(const char *p) {
    for (int i = 0; i < 8; i++) if (strcmp(MFX_LFO_FIELDS[i], p) == 0) return i;
    return -1;
}
static float mfx_lfo_field_get(const lfo_state_t *l, int f) {
    switch (f) {
    case 0: return (float)l->enabled;   case 1: return (float)l->shape;
    case 2: return l->rate_hz;          case 3: return (float)l->rate_div;
    case 4: return (float)l->sync;      case 5: return l->depth;
    case 6: return (float)l->bipolar;   default: return l->phase_offset;
    }
}
static void mfx_lfo_field_put(lfo_state_t *l, int f, float v) {
    const int iv = (int)lroundf(v);
    switch (f) {
    case 0: l->enabled = iv ? 1 : 0; break;  case 1: l->shape = iv; break;
    case 2: l->rate_hz = v; break;           case 3: l->rate_div = iv; break;
    case 4: l->sync = iv ? 1 : 0; break;     case 5: l->depth = v; break;
    case 6: l->bipolar = iv ? 1 : 0; break;  default: l->phase_offset = v; break;
    }
}
/* "slot3" -> 2, "send2" -> 1, "mfx_lfo1" -> 0; else -1. */
static int scene_host_index(const char *target, const char *prefix, int count) {
    size_t n = strlen(prefix);
    if (strncmp(target, prefix, n) != 0 || !target[n] || target[n + 1]) return -1;
    int i = target[n] - '1';
    return (i >= 0 && i < count) ? i : -1;
}
static int scene_host_get(const char *t, const char *p, float *out) {
    int i;
    if ((i = scene_host_index(t, "slot", SHADOW_CHAIN_INSTANCES)) >= 0) {
        if (!strcmp(p, "volume")) { *out = shadow_chain_slots[i].volume; return 1; }
        if (!strcmp(p, "pan")) { *out = shadow_chain_slots[i].pan; return 1; }
        return 0;
    }
    if ((i = scene_host_index(t, "send", SEND_BUSES)) >= 0) {
        if (!strcmp(p, "return")) { *out = (float)shadow_send_return_level[i]; return 1; }
        if (i == 0 && !strcmp(p, "to_send2")) { *out = (float)shadow_send_a_to_b; return 1; }
        return 0;
    }
    if ((i = scene_host_index(t, "mfx_lfo", MASTER_FX_LFO_COUNT)) >= 0) {
        int f = mfx_lfo_field_index(p);
        if (f < 0) return 0;
        *out = mfx_lfo_scene[i][f].on ? mfx_lfo_scene[i][f].base
                                      : mfx_lfo_field_get(&shadow_master_fx_lfos[i], f);
        return 1;
    }
    return 0;
}
static void scene_host_apply(const char *t, const char *p, int on, float v) {
    int i;
    if ((i = scene_host_index(t, "slot", SHADOW_CHAIN_INSTANCES)) >= 0) {
        shadow_chain_slot_t *s = &shadow_chain_slots[i];
        if (!strcmp(p, "volume")) { s->scene_volume = v; s->scene_volume_on = on ? 1 : 0; }
        else if (!strcmp(p, "pan")) { s->scene_pan = v; s->scene_pan_on = on ? 1 : 0; }
        return;
    }
    if ((i = scene_host_index(t, "send", SEND_BUSES)) >= 0) {
        const int lv = on ? (int)lroundf(v) : -1;
        if (!strcmp(p, "return")) shadow_scene_return_ov[i] = lv;
        else if (i == 0 && !strcmp(p, "to_send2")) shadow_scene_a_to_b_ov = lv;
        return;
    }
    if ((i = scene_host_index(t, "mfx_lfo", MASTER_FX_LFO_COUNT)) >= 0) {
        int f = mfx_lfo_field_index(p);
        if (f < 0) return;
        lfo_state_t *l = &shadow_master_fx_lfos[i];
        if (on) {
            if (!mfx_lfo_scene[i][f].on) {
                mfx_lfo_scene[i][f].base = mfx_lfo_field_get(l, f);
                mfx_lfo_scene[i][f].on = 1;
            }
            mfx_lfo_field_put(l, f, v);
        } else if (mfx_lfo_scene[i][f].on) {
            mfx_lfo_field_put(l, f, mfx_lfo_scene[i][f].base);
            mfx_lfo_scene[i][f].on = 0;
        }
    }
}
static int scene_host_peek(const char *t, const char *p, float *out) {
    int i;
    if ((i = scene_host_index(t, "slot", SHADOW_CHAIN_INSTANCES)) >= 0) {
        const shadow_chain_slot_t *s = &shadow_chain_slots[i];
        if (!strcmp(p, "volume") && s->scene_volume_on) { *out = s->scene_volume; return 1; }
        if (!strcmp(p, "pan") && s->scene_pan_on) { *out = s->scene_pan; return 1; }
        return 0;
    }
    if ((i = scene_host_index(t, "send", SEND_BUSES)) >= 0) {
        const int o = !strcmp(p, "return") ? shadow_scene_return_ov[i]
                    : (i == 0 && !strcmp(p, "to_send2")) ? shadow_scene_a_to_b_ov : -1;
        if (o < 0) return 0;
        *out = (float)o;
        return 1;
    }
    if ((i = scene_host_index(t, "mfx_lfo", MASTER_FX_LFO_COUNT)) >= 0) {
        int f = mfx_lfo_field_index(p);
        if (f < 0 || !mfx_lfo_scene[i][f].on) return 0;
        *out = mfx_lfo_field_get(&shadow_master_fx_lfos[i], f);
        return 1;
    }
    return 0;
}
static const scene_host_io_t scene_host_io = { scene_host_get, scene_host_apply, scene_host_peek };

/*
 * THE KNOB GRID'S VIEW of a host setting a scene drives: `<param>:modulated`,
 * `:effective`, `:base`, the three reads a module param answers, so volume,
 * pan, the returns and the MFX LFO fields draw the pointer on the knob and the
 * dot riding the value like every other driven knob. `param` carries the
 * suffix. Returns bytes written, or -1 when it is not one of these reads.
 */
static int scene_host_view(const char *target, const char *param, char *buf, int len) {
    const char *sfx = param ? strrchr(param, ':') : NULL;
    if (!sfx) return -1;
    const int which = !strcmp(sfx, ":modulated") ? 0 : !strcmp(sfx, ":effective") ? 1
                    : !strcmp(sfx, ":base") ? 2 : -1;
    if (which < 0) return -1;
    char p[32];
    const size_t n = (size_t)(sfx - param);
    if (n == 0 || n >= sizeof(p)) return -1;
    memcpy(p, param, n);
    p[n] = '\0';
    scene_bus_meta_t m;
    if (!scene_host_meta(target, p, &m)) return -1;
    float base = 0.0f, eff;
    if (!scene_host_get(target, p, &base)) return -1;
    const int on = scene_host_peek(target, p, &eff);
    if (which == 0) return snprintf(buf, len, "%d", on ? 1 : 0);
    const float v = (which == 1 && on) ? eff : base;
    return m.kind == SCENE_KIND_FLOAT ? snprintf(buf, len, "%.4f", v)
                                      : snprintf(buf, len, "%d", (int)lroundf(v));
}

void chain_mgmt_init(const chain_mgmt_host_t *h) {
    host = *h;
    shadow_scene_host_bind(&scene_host_io);
    shadow_scene_bus_bind(&scene_bus_io);
    shadow_scene_bus_reset();
    /* Earliest point on a thread that can survive a failed malloc. Every
     * Master FX position gets its owned param caches here, before anything can
     * load a module or read one. */
    (void)shadow_master_fx_storage_ensure();
    /* And every send position's, for the same reason and at the same moment:
     * the only other point a send buffer could be allocated is its load, which
     * runs on the SPI callback. */
    (void)shadow_send_fx_storage_ensure();
    /* And the async loader's staging buffer, at the same moment and for the
     * same reason: the alternative moment is the load, which is served from
     * the SPI callback. */
    (void)shadow_fx_load_storage_ensure();
    chain_mgmt_initialized = 1;
}

/* ============================================================================
 * Logging
 * ============================================================================ */

void shadow_log(const char *msg) {
    unified_log("shim", LOG_LEVEL_DEBUG, "%s", msg ? msg : "(null)");
}

int shadow_inprocess_log_enabled(void) {
    static int enabled = -1;
    static int check_counter = 0;
    if (enabled < 0 || (check_counter++ % 200 == 0)) {
        enabled = (access("/data/UserData/schwung/shadow_inprocess_log_on", F_OK) == 0);
    }
    return enabled;
}

int shadow_midi_out_log_enabled(void) {
    static int enabled = -1;
    static int check_counter = 0;
    static int announced = 0;
    /* Counter-gated like shadow_inprocess_log_enabled above — this is
     * called per SPI frame, and an access() syscall per call is exactly
     * the RT-path file I/O the project rules ban. */
    if (enabled < 0 || (check_counter++ % 200 == 0)) {
        enabled = (access("/data/UserData/schwung/shadow_midi_out_log_on", F_OK) == 0);
    }
    if (!enabled && shadow_midi_out_log) {
        fclose(shadow_midi_out_log);
        shadow_midi_out_log = NULL;
    }
    if (enabled && !announced) {
        shadow_log("shadow_midi_out_log enabled");
        announced = 1;
    }
    return enabled;
}

void shadow_midi_out_logf(const char *fmt, ...) {
    if (!shadow_midi_out_log_enabled()) return;
    if (!shadow_midi_out_log) {
        shadow_midi_out_log = fopen("/data/UserData/schwung/shadow_midi_out.log", "a");
        if (!shadow_midi_out_log) return;
    }

    va_list args;
    va_start(args, fmt);
    vfprintf(shadow_midi_out_log, fmt, args);
    va_end(args);
    fputc('\n', shadow_midi_out_log);
    fflush(shadow_midi_out_log);
}

/* ============================================================================
 * Patch channel application
 * ============================================================================ */

/* Re-read what the slot's synth declares as capabilities.default_forward_channel
 * into the cache Auto forwarding reads (shadow_midi.c). UNCONDITIONAL: a module
 * declaring nothing reads -1 and CLEARS the cache, or a slot keeps the previous
 * module's channel. Called after EVERY path that can change the synth --
 * including load_file, which is how a set's slots are restored at boot and on
 * every set switch, and which used to skip this: MiniJV (default ch 1) then
 * came up on Auto forwarding the receive channel and ignored every note. */
static void shadow_slot_refresh_default_fwd(int slot)
{
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    if (!shadow_plugin_v2 || !shadow_plugin_v2->get_param || !shadow_chain_slots[slot].instance) return;
    char fwd_buf[16];
    int fwd = -1;
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
        "synth:default_forward_channel", fwd_buf, sizeof(fwd_buf));
    if (len > 0) {
        fwd_buf[len < (int)sizeof(fwd_buf) ? len : (int)sizeof(fwd_buf) - 1] = '\0';
        int v = atoi(fwd_buf);
        if (v == -2 || (v >= 0 && v <= 15)) fwd = v;
    }
    shadow_chain_slots[slot].default_forward_channel = fwd;
}

/* Apply the patch's saved receive/forward channels to the slot.
 * The chain plugin returns an empty string (len==0) for a field that wasn't
 * present in the patch file, so we only override when the plugin reports a
 * value — this preserves the shim's shadow_chain_config.json for legacy
 * patches that lacked channel info.
 *
 * receive_channel encoding: 0 = All, 1-16 = specific channel.
 * forward_channel encoding: -2 = passthrough (THRU), -1 = auto, 0-15 = channel. */
static void shadow_apply_patch_channels(int slot) {
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    if (!shadow_plugin_v2 || !shadow_plugin_v2->get_param) return;
    if (!shadow_chain_slots[slot].instance) return;

    char ch_buf[16];
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
        "patch:receive_channel", ch_buf, sizeof(ch_buf));
    if (len > 0) {
        ch_buf[len < (int)sizeof(ch_buf) ? len : (int)sizeof(ch_buf) - 1] = '\0';
        int recv_ch = atoi(ch_buf);
        if (recv_ch == 0) {
            shadow_chain_slots[slot].channel = -1;  /* All */
        } else if (recv_ch >= 1 && recv_ch <= 16) {
            shadow_chain_slots[slot].channel = recv_ch - 1;
        }
    }

    len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
        "patch:forward_channel", ch_buf, sizeof(ch_buf));
    if (len > 0) {
        ch_buf[len < (int)sizeof(ch_buf) ? len : (int)sizeof(ch_buf) - 1] = '\0';
        int fwd_ch = atoi(ch_buf);
        if (fwd_ch >= -2 && fwd_ch <= 15) {
            shadow_chain_slots[slot].forward_channel = fwd_ch;
        }
    }
}

/* ============================================================================
 * Capture Rules
 * ============================================================================ */

void capture_set_bit(uint8_t *bitmap, int index) {
    if (index >= 0 && index < 128) {
        bitmap[index / 8] |= (1 << (index % 8));
    }
}

void capture_set_range(uint8_t *bitmap, int min, int max) {
    for (int i = min; i <= max && i < 128; i++) {
        if (i >= 0) {
            capture_set_bit(bitmap, i);
        }
    }
}

int capture_has_bit(const uint8_t *bitmap, int index) {
    if (index >= 0 && index < 128) {
        return (bitmap[index / 8] >> (index % 8)) & 1;
    }
    return 0;
}

int capture_has_note(const shadow_capture_rules_t *rules, uint8_t note) {
    return capture_has_bit(rules->notes, note);
}

int capture_has_cc(const shadow_capture_rules_t *rules, uint8_t cc) {
    return capture_has_bit(rules->ccs, cc);
}

void capture_clear(shadow_capture_rules_t *rules) {
    memset(rules->notes, 0, sizeof(rules->notes));
    memset(rules->ccs, 0, sizeof(rules->ccs));
}

void capture_apply_group(shadow_capture_rules_t *rules, const char *group) {
    if (!group || !rules) return;

    if (strcmp(group, "pads") == 0) {
        capture_set_range(rules->notes, CAPTURE_PADS_NOTE_MIN, CAPTURE_PADS_NOTE_MAX);
    } else if (strcmp(group, "steps") == 0) {
        capture_set_range(rules->notes, CAPTURE_STEPS_NOTE_MIN, CAPTURE_STEPS_NOTE_MAX);
    } else if (strcmp(group, "tracks") == 0) {
        capture_set_range(rules->ccs, CAPTURE_TRACKS_CC_MIN, CAPTURE_TRACKS_CC_MAX);
    } else if (strcmp(group, "knobs") == 0) {
        capture_set_range(rules->ccs, CAPTURE_KNOBS_CC_MIN, CAPTURE_KNOBS_CC_MAX);
    } else if (strcmp(group, "jog") == 0) {
        capture_set_bit(rules->ccs, CAPTURE_JOG_CC);
    }
}

void capture_parse_json(shadow_capture_rules_t *rules, const char *json) {
    if (!rules || !json) return;
    capture_clear(rules);

    /* Find "capture" object */
    const char *capture_start = strstr(json, "\"capture\"");
    if (!capture_start) return;

    const char *brace = strchr(capture_start, '{');
    if (!brace) return;

    /* Find matching closing brace */
    const char *end = strchr(brace, '}');
    if (!end) return;

    /* Parse "groups" array: ["steps", "pads"] */
    const char *groups = strstr(brace, "\"groups\"");
    if (groups && groups < end) {
        const char *arr_start = strchr(groups, '[');
        if (arr_start && arr_start < end) {
            const char *arr_end = strchr(arr_start, ']');
            if (arr_end && arr_end < end) {
                const char *p = arr_start;
                while (p < arr_end) {
                    const char *q1 = strchr(p, '"');
                    if (!q1 || q1 >= arr_end) break;
                    q1++;
                    const char *q2 = strchr(q1, '"');
                    if (!q2 || q2 >= arr_end) break;

                    char group[32];
                    size_t len = (size_t)(q2 - q1);
                    if (len < sizeof(group)) {
                        memcpy(group, q1, len);
                        group[len] = '\0';
                        capture_apply_group(rules, group);
                    }
                    p = q2 + 1;
                }
            }
        }
    }

    /* Parse "notes" array: [60, 61, 62] */
    const char *notes = strstr(brace, "\"notes\"");
    if (notes && notes < end) {
        const char *arr_start = strchr(notes, '[');
        if (arr_start && arr_start < end) {
            const char *arr_end = strchr(arr_start, ']');
            if (arr_end && arr_end < end) {
                const char *p = arr_start + 1;
                while (p < arr_end) {
                    while (p < arr_end && (*p == ' ' || *p == ',')) p++;
                    if (p >= arr_end) break;
                    int val = atoi(p);
                    if (val >= 0 && val < 128) {
                        capture_set_bit(rules->notes, val);
                    }
                    while (p < arr_end && *p != ',' && *p != ']') p++;
                }
            }
        }
    }

    /* Parse "note_ranges" array: [[68, 75], [80, 90]] */
    const char *note_ranges = strstr(brace, "\"note_ranges\"");
    if (note_ranges && note_ranges < end) {
        const char *arr_start = strchr(note_ranges, '[');
        if (arr_start && arr_start < end) {
            int depth = 1;
            const char *p = arr_start + 1;
            while (p < end && depth > 0) {
                if (*p == '[') depth++;
                else if (*p == ']') depth--;
                p++;
            }
            const char *arr_end = p - 1;

            p = arr_start + 1;
            while (p < arr_end) {
                const char *inner_start = strchr(p, '[');
                if (!inner_start || inner_start >= arr_end) break;
                const char *inner_end = strchr(inner_start, ']');
                if (!inner_end || inner_end >= arr_end) break;

                int min = -1, max = -1;
                const char *n = inner_start + 1;
                while (n < inner_end && (*n == ' ' || *n == ',')) n++;
                min = atoi(n);
                while (n < inner_end && *n != ',') n++;
                if (n < inner_end) {
                    n++;
                    while (n < inner_end && *n == ' ') n++;
                    max = atoi(n);
                }
                if (min >= 0 && max >= min && max < 128) {
                    capture_set_range(rules->notes, min, max);
                }
                p = inner_end + 1;
            }
        }
    }

    /* Parse "ccs" array: [118, 119] */
    const char *ccs = strstr(brace, "\"ccs\"");
    if (ccs && ccs < end) {
        const char *arr_start = strchr(ccs, '[');
        if (arr_start && arr_start < end) {
            const char *arr_end = strchr(arr_start, ']');
            if (arr_end && arr_end < end) {
                const char *p = arr_start + 1;
                while (p < arr_end) {
                    while (p < arr_end && (*p == ' ' || *p == ',')) p++;
                    if (p >= arr_end) break;
                    int val = atoi(p);
                    if (val >= 0 && val < 128) {
                        capture_set_bit(rules->ccs, val);
                    }
                    while (p < arr_end && *p != ',' && *p != ']') p++;
                }
            }
        }
    }

    /* Parse "cc_ranges" array: [[100, 110]] */
    const char *cc_ranges = strstr(brace, "\"cc_ranges\"");
    if (cc_ranges && cc_ranges < end) {
        const char *arr_start = strchr(cc_ranges, '[');
        if (arr_start && arr_start < end) {
            int depth = 1;
            const char *p = arr_start + 1;
            while (p < end && depth > 0) {
                if (*p == '[') depth++;
                else if (*p == ']') depth--;
                p++;
            }
            const char *arr_end = p - 1;

            p = arr_start + 1;
            while (p < arr_end) {
                const char *inner_start = strchr(p, '[');
                if (!inner_start || inner_start >= arr_end) break;
                const char *inner_end = strchr(inner_start, ']');
                if (!inner_end || inner_end >= arr_end) break;

                int min = -1, max = -1;
                const char *n = inner_start + 1;
                while (n < inner_end && (*n == ' ' || *n == ',')) n++;
                min = atoi(n);
                while (n < inner_end && *n != ',') n++;
                if (n < inner_end) {
                    n++;
                    while (n < inner_end && *n == ' ') n++;
                    max = atoi(n);
                }
                if (min >= 0 && max >= min && max < 128) {
                    capture_set_range(rules->ccs, min, max);
                }
                p = inner_end + 1;
            }
        }
    }
}

/* ============================================================================
 * Chain Management
 * ============================================================================ */

int shadow_chain_parse_channel(int ch) {
    if (ch == 0) return -1;  /* All channels */
    if (ch >= 1 && ch <= 16) return ch - 1;
    return ch;
}

void shadow_chain_defaults(void) {
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        shadow_chain_slots[i].instance = NULL;
        shadow_chain_slots[i].active = 0;
        shadow_chain_slots[i].patch_index = -1;
        shadow_chain_slots[i].channel = shadow_chain_parse_channel(1 + i);
        shadow_chain_slots[i].volume = 1.0f;
        shadow_chain_slots[i].muted = 0;
        shadow_chain_slots[i].soloed = 0;
        shadow_chain_slots[i].forward_channel = -1;
        shadow_chain_slots[i].default_forward_channel = -1;
        shadow_chain_slots[i].transpose = 0;
        capture_clear(&shadow_chain_slots[i].capture);
        shadow_chain_slots[i].fade.gain = 0.0f;
        shadow_chain_slots[i].fade.target = 0.0f;
        shadow_chain_slots[i].fade.step = SLOT_FADE_STEP;
        shadow_chain_slots[i].fade.pending_patch = -1;
        shadow_chain_slots[i].fade.pending_clear = 0;
        strncpy(shadow_chain_slots[i].patch_name,
                shadow_chain_default_patches[i],
                sizeof(shadow_chain_slots[i].patch_name) - 1);
        shadow_chain_slots[i].patch_name[sizeof(shadow_chain_slots[i].patch_name) - 1] = '\0';
    }
    shadow_solo_count = 0;
    /* Clear all master FX slots.
     *
     * This used to memset the struct. It cannot any more: chain_params_cache
     * is an owned buffer, so zeroing the bytes would strand the allocation and
     * leave a NULL pointer behind for the next loader to parse a param table
     * through — the SIGSEGV described on the member. memset was already the
     * wrong shape for the dlopen handle and the FX instance, which it leaked
     * just as silently; it only got away with it because boot runs this on
     * empty slots. Vacate through the sanctioned path instead, then clear the
     * remaining value members, leaving the buffers in place with empty
     * contents. */
    if (!shadow_master_fx_storage_ensure()) {
        unified_log("shim", LOG_LEVEL_ERROR,
                    "Master FX: no param cache storage; slots stay unloadable");
    }
    /* Anything the loader has in flight is for the chain that is being thrown
     * away. Cancel before the unloads, so a realisation cannot land in a
     * position this loop has just emptied. */
    shadow_fx_load_cancel_all();
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        shadow_master_fx_slot_unload(i);
        shadow_master_fx_slots[i].chain_params_cached = 0;
        if (shadow_master_fx_slots[i].chain_params_cache) {
            shadow_master_fx_slots[i].chain_params_cache[0] = '\0';
        }
    }
    mfx_fx_count = 0;

    /* The send buses reset with the rest of the chain state: both chains
     * vacated, both returns down, no A->B. That resting state is what
     * shadow_send_bus_active() reads to keep an unused send out of the mix
     * path entirely. */
    if (!shadow_send_fx_storage_ensure()) {
        unified_log("shim", LOG_LEVEL_ERROR,
                    "Send FX: no param cache storage; send positions stay unloadable");
    }
    shadow_send_fx_unload_all();
    for (int sb = 0; sb < SEND_BUSES; sb++) {
        shadow_send_return_level[sb] = 0;
        for (int i = 0; i < SEND_FX_SLOTS; i++) {
            shadow_send_fx_slots[sb][i].chain_params_cached = 0;
            if (shadow_send_fx_slots[sb][i].chain_params_cache) {
                shadow_send_fx_slots[sb][i].chain_params_cache[0] = '\0';
            }
        }
    }
    shadow_send_a_to_b = 0;
}

void shadow_chain_load_config(void) {
    shadow_chain_defaults();

    FILE *f = fopen(SHADOW_CHAIN_CONFIG_PATH, "r");
    if (!f) {
        shadow_ui_state_refresh();
        return;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > 4096) {
        fclose(f);
        shadow_ui_state_refresh();
        return;
    }

    char *json = malloc(size + 1);
    if (!json) {
        fclose(f);
        shadow_ui_state_refresh();
        return;
    }

    size_t nread = fread(json, 1, size, f);
    json[nread] = '\0';
    fclose(f);

    char *cursor = json;
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        char *name_pos = strstr(cursor, "\"name\"");
        if (!name_pos) break;
        char *colon = strchr(name_pos, ':');
        if (colon) {
            char *q1 = strchr(colon, '"');
            if (q1) {
                q1++;
                char *q2 = strchr(q1, '"');
                if (q2 && q2 > q1) {
                    size_t len = (size_t)(q2 - q1);
                    if (len < sizeof(shadow_chain_slots[i].patch_name)) {
                        memcpy(shadow_chain_slots[i].patch_name, q1, len);
                        shadow_chain_slots[i].patch_name[len] = '\0';
                    }
                }
            }
        }

        char *chan_pos = strstr(name_pos, "\"channel\"");
        if (chan_pos) {
            char *chan_colon = strchr(chan_pos, ':');
            if (chan_colon) {
                int ch = atoi(chan_colon + 1);
                if (ch >= 0 && ch <= 16) {
                    shadow_chain_slots[i].channel = shadow_chain_parse_channel(ch);
                }
            }
            cursor = chan_pos + 8;
        } else {
            cursor = name_pos + 6;
        }

        /* Parse volume (0.0 - 4.0, +12 dB max) */
        char *vol_pos = strstr(name_pos, "\"volume\"");
        if (vol_pos) {
            char *vol_colon = strchr(vol_pos, ':');
            if (vol_colon) {
                float vol = atof(vol_colon + 1);
                if (vol >= 0.0f && vol <= 4.0f) {
                    shadow_chain_slots[i].volume = vol;
                }
            }
        }

        /* Parse forward_channel (-2 = passthrough, -1 = auto, 0-15 = channel) */
        char *fwd_pos = strstr(name_pos, "\"forward_channel\"");
        if (fwd_pos) {
            char *fwd_colon = strchr(fwd_pos, ':');
            if (fwd_colon) {
                int ch = atoi(fwd_colon + 1);
                if (ch >= -2 && ch <= 15) {
                    shadow_chain_slots[i].forward_channel = ch;
                }
            }
        }

        /* Parse muted/soloed (0 or 1) */
        char *muted_pos = strstr(name_pos, "\"muted\"");
        if (muted_pos) {
            char *muted_colon = strchr(muted_pos, ':');
            if (muted_colon) {
                shadow_chain_slots[i].muted = atoi(muted_colon + 1);
            }
        }
        char *soloed_pos = strstr(name_pos, "\"soloed\"");
        if (soloed_pos) {
            char *soloed_colon = strchr(soloed_pos, ':');
            if (soloed_colon) {
                shadow_chain_slots[i].soloed = atoi(soloed_colon + 1);
                if (shadow_chain_slots[i].soloed) shadow_solo_count++;
            }
        }
    }

    free(json);
    shadow_ui_state_refresh();
}

int shadow_chain_find_patch_index(void *instance, const char *name) {
    if (!shadow_plugin_v2 || !shadow_plugin_v2->get_param || !instance || !name || !name[0]) {
        return -1;
    }
    char buf[128];
    int len = shadow_plugin_v2->get_param(instance, "patch_count", buf, sizeof(buf));
    if (len <= 0) return -1;
    buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
    int count = atoi(buf);
    if (count <= 0) return -1;

    for (int i = 0; i < count; i++) {
        char key[32];
        snprintf(key, sizeof(key), "patch_name_%d", i);
        len = shadow_plugin_v2->get_param(instance, key, buf, sizeof(buf));
        if (len <= 0) continue;
        buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
        if (strcmp(buf, name) == 0) {
            return i;
        }
    }
    return -1;
}

/* ============================================================================
 * UI State
 * ============================================================================ */

void shadow_ui_state_update_slot(int slot) {
    shadow_ui_state_t *ui_state = host.shadow_ui_state_ptr ? *host.shadow_ui_state_ptr : NULL;
    if (!ui_state) return;
    if (slot < 0 || slot >= SHADOW_UI_SLOTS) return;
    int ch = shadow_chain_slots[slot].channel;
    ui_state->slot_channels[slot] = (ch < 0) ? 0 : (uint8_t)(ch + 1);
    ui_state->slot_volumes[slot] = (uint16_t)(shadow_chain_slots[slot].volume * 100.0f);
    ui_state->slot_forward_ch[slot] = (int8_t)shadow_chain_slots[slot].forward_channel;
    strncpy(ui_state->slot_names[slot],
            shadow_chain_slots[slot].patch_name,
            SHADOW_UI_NAME_LEN - 1);
    ui_state->slot_names[slot][SHADOW_UI_NAME_LEN - 1] = '\0';
    /* v2. Every path that changes these already lands here — shadow_apply_mute
     * calls us, shadow_toggle_solo loops us over all slots (solo is exclusive,
     * so one press moves four), and the init/load paths go through
     * shadow_ui_state_refresh. Publishing here rather than at each mutation is
     * what keeps that true for the next one. */
    ui_state->slot_muted[slot] = shadow_chain_slots[slot].muted ? 1 : 0;
    ui_state->slot_soloed[slot] = shadow_chain_slots[slot].soloed ? 1 : 0;
}

void shadow_ui_state_refresh(void) {
    shadow_ui_state_t *ui_state = host.shadow_ui_state_ptr ? *host.shadow_ui_state_ptr : NULL;
    if (!ui_state) return;
    ui_state->slot_count = SHADOW_UI_SLOTS;
    for (int i = 0; i < SHADOW_UI_SLOTS; i++) {
        shadow_ui_state_update_slot(i);
    }
}

/* ============================================================================
 * Mute / Solo
 * ============================================================================ */

/* The mutators below run on the SPI CALLBACK -- Move's model edges arrive
 * there (move_model_sync_apply_pending), as do the Mute+Track combo and the
 * slot:muted param serve -- and shadow_log() is unified_log(), which with
 * debug_log_on armed is fopen/fprintf/fflush. So they only COUNT a change;
 * the shim worker logs the resulting state (shadow_mix_log_service), the same
 * split as shadow_request_save_state / shadow_save_state_service. */
static volatile uint32_t mix_log_seq = 0;
static uint32_t mix_log_seen = 0;   /* worker only */

static inline void mix_log_note(void) {
    __atomic_fetch_add(&mix_log_seq, 1, __ATOMIC_RELEASE);
}

void shadow_mix_log_service(void) {
    uint32_t seq = __atomic_load_n(&mix_log_seq, __ATOMIC_ACQUIRE);
    if (seq == mix_log_seen) return;
    uint32_t changes = seq - mix_log_seen;
    mix_log_seen = seq;
    int mu[4] = {0}, so[4] = {0};
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES && i < 4; i++) {
        mu[i] = shadow_chain_slots[i].muted ? 1 : 0;
        so[i] = shadow_chain_slots[i].soloed ? 1 : 0;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "Mix: muted=[%d,%d,%d,%d] soloed=[%d,%d,%d,%d] track5-8 solo=%d (%u change%s)",
             mu[0], mu[1], mu[2], mu[3], so[0], so[1], so[2], so[3],
             shadow_outside_solo ? 1 : 0, changes, changes == 1 ? "" : "s");
    shadow_log(msg);
}

void shadow_apply_mute(int slot, int is_muted) {
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    if (is_muted == shadow_chain_slots[slot].muted) return;
    shadow_chain_slots[slot].muted = is_muted;
    shadow_ui_state_update_slot(slot);
    mix_log_note();
    shadow_request_save_state();
}

/* Set a slot's volume to Move's track volume (linear), as the model reports
 * it. SPI thread only (move_model_sync_apply_pending). */
void shadow_apply_volume(int slot, float linear) {
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    if (linear < 0.0f) linear = 0.0f;
    if (shadow_chain_slots[slot].volume == linear) return;
    /* THROUGH THE SCENE HOOKS, exactly as a slot:volume write is: Move's
     * track volume is a live turn like any other. While a scene is being
     * edited it becomes that scene's lock; otherwise it TAKES OVER a locked
     * volume (anchored, and the fader morphs on from it). Writing the base
     * directly left a lock on the current scene masking every change Move
     * made -- "on B I can change it, on A I can't". */
    {
        char t[8], v[24];
        snprintf(t, sizeof(t), "slot%d", slot + 1);
        snprintf(v, sizeof(v), "%.6f", linear);
        if (shadow_scene_host_edit_write(t, "volume", v)) return;
        shadow_scene_host_note_write(t, "volume", v);
    }
    shadow_chain_slots[slot].volume = linear;
    shadow_ui_state_update_slot(slot);
    shadow_request_save_state();
}

/* Set a slot's solo to a known state, as Move reported it. Exclusive, like
 * shadow_toggle_solo and like Move itself: soloing one track unsolos the rest,
 * and Move announces only the track it soloed. */
void shadow_apply_solo(int slot, int is_soloed) {
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    is_soloed = is_soloed ? 1 : 0;
    if (is_soloed == shadow_chain_slots[slot].soloed &&
        (!is_soloed || shadow_solo_count == 1)) return;
    if (is_soloed) {
        for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
            shadow_chain_slots[i].soloed = 0;
        shadow_chain_slots[slot].soloed = 1;
    } else {
        shadow_chain_slots[slot].soloed = 0;
    }
    int n = 0;
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
        if (shadow_chain_slots[i].soloed) n++;
    shadow_solo_count = n;
    mix_log_note();
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
        shadow_ui_state_update_slot(i);
    shadow_request_save_state();
}

/* A track with no slot is soloed (1) or not (0), from Move's model. Only the
 * mix reads it (shadow_effective_volume): no slot flag changes and nothing is
 * saved. SPI thread only. */
void shadow_apply_outside_solo(int on) {
    on = on ? 1 : 0;
    if (shadow_outside_solo == on) return;
    shadow_outside_solo = on;
    mix_log_note();
}

/* Set every slot's mute and solo at once, as Move's Song.abl states them.
 * Copies the file as-is; Move's solo is exclusive, so it names at most one. */
void shadow_apply_mix_state(const int muted[4], const int soloed[4]) {
    int n = 0;
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES && i < 4; i++) {
        shadow_chain_slots[i].muted = muted[i] ? 1 : 0;
        shadow_chain_slots[i].soloed = soloed[i] ? 1 : 0;
        if (shadow_chain_slots[i].soloed) n++;
    }
    shadow_solo_count = n;
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
        shadow_ui_state_update_slot(i);
    mix_log_note();
    shadow_request_save_state();
}

/* Boot: read the set Move is loading and take its track mute/solo. File I/O —
 * init path only, never the SPI callback. Returns 1 if applied. */
int shadow_sync_mix_from_song(const char *uuid, const char *set_name) {
    if (!uuid || !uuid[0] || !set_name || !set_name[0]) return 0;
    char path[768];
    snprintf(path, sizeof(path), "%s/%s/%s/Song.abl", SAMPLER_SETS_DIR, uuid, set_name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 16 * 1024 * 1024) { fclose(f); return 0; }
    char *buf = malloc((size_t)size + 1);
    if (!buf) { fclose(f); return 0; }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[got] = '\0';
    int muted[SONG_ABL_MIX_MAX_TRACKS], soloed[SONG_ABL_MIX_MAX_TRACKS];
    int n = song_abl_mix_parse(buf, muted, soloed);
    free(buf);
    /* Tracks 5-8 have no slot, but a solo there silences the slots. */
    shadow_song_outside_solo = song_abl_mix_outside_solo(soloed, n);
    if (n < SONG_ABL_MIX_TRACKS) return 0;   /* not a whole answer: keep what we have */
    shadow_apply_mix_state(muted, soloed);   /* tracks 1-4 only */
    return 1;
}

/* "m0 m1 m2 m3 s0 s1 s2 s3" -- the JS set-change path's copy of the above. */
static int shadow_parse_mix_state(const char *value, int muted[4], int soloed[4]) {
    if (!value) return 0;
    return sscanf(value, "%d %d %d %d %d %d %d %d",
                  &muted[0], &muted[1], &muted[2], &muted[3],
                  &soloed[0], &soloed[1], &soloed[2], &soloed[3]) == 8;
}

void shadow_toggle_solo(int slot) {
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;

    if (shadow_chain_slots[slot].soloed) {
        shadow_chain_slots[slot].soloed = 0;
        /* Recounted, not zeroed: other slots may be soloed (the parameter
         * path is additive). */
        shadow_solo_count = 0;
        for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
            if (shadow_chain_slots[i].soloed) shadow_solo_count++;
        char msg[64];
        snprintf(msg, sizeof(msg), "Solo off: slot %d", slot);
        shadow_log(msg);
    } else {
        for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
            shadow_chain_slots[i].soloed = 0;
        shadow_chain_slots[slot].soloed = 1;
        shadow_solo_count = 1;
        char msg[64];
        snprintf(msg, sizeof(msg), "Solo on: slot %d", slot);
        shadow_log(msg);
    }
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        shadow_ui_state_update_slot(i);
    }
    shadow_request_save_state();
}

/* ============================================================================
 * Master FX
 * ============================================================================ */

/* The vacate, in a form that names no array.
 *
 * Everything here is a property of the POSITION and means the same thing
 * whichever chain it sits in — destroy the instance, dlclose, forget the
 * identity and the capture rules. That is what the shared master_fx_slot_t
 * type buys, and this is the first thing to actually collect on it.
 *
 * What deliberately stays with the callers: the LFO runtime caches and
 * mfx_fx_count, both of which are Master FX's alone. A send bus has no LFOs
 * and publishes no length.
 *
 * It does NOT clear chain_params_cached or the buffer's contents, matching
 * what this code did before the split: the loader clears them, and
 * shadow_chain_defaults() clears them explicitly after unloading. */
static void fx_slot_unload_impl(master_fx_slot_t *s) {
    if (s->instance && s->api && s->api->destroy_instance) {
        s->api->destroy_instance(s->instance);
    }
    s->instance = NULL;
    s->api = NULL;
    s->on_midi = NULL;
    if (s->handle) {
        dlclose(s->handle);
        s->handle = NULL;
    }
    s->module_path[0] = '\0';
    s->module_id[0] = '\0';
    s->bypassed = 0;
    capture_clear(&s->capture);
}

void shadow_master_fx_slot_unload(int slot) {
    if (slot < 0 || slot >= MASTER_FX_SLOTS) return;
    fx_slot_unload_impl(&shadow_master_fx_slots[slot]);
    mfx_runtime_chain_params_cached[slot] = 0;
    /* Clear the CONTENTS, keep the buffer. The pointer belongs to the position
     * for the life of the process; a permutation rotates it. */
    if (mfx_runtime_chain_params_cache[slot]) {
        mfx_runtime_chain_params_cache[slot][0] = '\0';
    }
    mfx_runtime_chain_params_last_fetch_ms[slot] = 0;
}

void shadow_master_fx_unload_all(void) {
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        shadow_master_fx_slot_unload(i);
    }
    /* Nothing is left to be a hole IN, so the chain is genuinely empty. Note
     * the contrast with a single-position unload, which leaves the length
     * alone: there, the hole is still part of the chain. */
    mfx_fx_count = 0;
}

/* ----------------------------------------------------------------------------
 * Shape edits: insert, remove, move — as an ARRAY PERMUTATION
 *
 * The instances keep running and only their index changes. Expressing a shape
 * edit as a run of `fxN:module` writes instead would unload and dlopen() every
 * position behind the edit: a reverb loses the tail that was ringing, and a
 * delay restarts. See chain_permute.h for the whole argument, and
 * chain_reorder.c for the slot chain's half of it — this is the same operation
 * over the shim's own arrays.
 *
 * THREAD SAFETY IS FREE. All of this runs from
 * shadow_inprocess_handle_param_request, which the shim calls from
 * shim_pre_transfer on the SPI audio thread AFTER shadow_mix_audio. Nothing
 * else touches these arrays, so a permutation cannot interleave with a render.
 * (Module loading already dlopen()s from this thread, which IS a pre-existing
 * realtime violation — a permutation is strictly cheaper than the reload it
 * replaces, and 4c indirected the 64 KB param caches so a position is 408
 * bytes here rather than 128 KB.)
 * -------------------------------------------------------------------------- */

#define MFX_PERM_FIELD(arr) { (void *)(arr), sizeof((arr)[0]), 0 }
#define MFX_PERM_OWNED(arr) { (void *)(arr), sizeof((arr)[0]), MASTER_FX_CHAIN_PARAMS_MAX }

/* Room for every per-position array plus headroom, so adding one is an edit to
 * the collector and not also to this number. */
#define MFX_PERM_MAX_ARRAYS 16

/*
 * EVERY per-position array of Master FX, as data. This list is the whole
 * correctness argument: one left out keeps the value belonging to whatever
 * module USED to be at that index, and for the param caches that means
 * position 3 serving position 5's metadata — a knob writing another module's
 * parameter.
 *
 * Master FX's arrays do not all live in one struct the way a chain
 * instance's do: three are file-static, right here, outside any struct. That
 * is why tests/host/test_master_fx_permute.sh derives the list from the FILE
 * (every `[MASTER_FX_SLOTS]` declaration in this file and in the header)
 * rather than from a struct body, which would be structurally blind to them.
 *
 * `owned_ptrs` is a caller-supplied scratch array and the one piece of
 * cleverness here. shadow_master_fx_slots[] is an array of STRUCTS that
 * contains an owned pointer member, and chain_permute.h classifies a whole
 * array as one kind or the other — there is no "value array with a pointer
 * inside" shape, and there should not be: vacating the struct memsets it,
 * which would NULL that pointer, which is the SIGSEGV. So the owned pointers
 * are lifted OUT into their own array for the duration of the permutation
 * (where they are correctly rotated), the struct travels as pure values, and
 * mfx_perm_restore_owned puts them back.
 */
static int mfx_perm_collect(chain_perm_array_t *out, char **owned_ptrs) {
    int n = 0;
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        owned_ptrs[i] = shadow_master_fx_slots[i].chain_params_cache;
        shadow_master_fx_slots[i].chain_params_cache = NULL;
    }
    out[n++] = (chain_perm_array_t)MFX_PERM_FIELD(shadow_master_fx_slots);
    out[n++] = (chain_perm_array_t)MFX_PERM_OWNED(owned_ptrs);
    out[n++] = (chain_perm_array_t)MFX_PERM_OWNED(mfx_runtime_chain_params_cache);
    out[n++] = (chain_perm_array_t)MFX_PERM_FIELD(mfx_runtime_chain_params_cached);
    out[n++] = (chain_perm_array_t)MFX_PERM_FIELD(mfx_runtime_chain_params_last_fetch_ms);
    return n;
}

static void mfx_perm_restore_owned(char **owned_ptrs) {
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        shadow_master_fx_slots[i].chain_params_cache = owned_ptrs[i];
    }
}

/*
 * Re-aim the ONE table that names a position by string: the two Master FX
 * LFOs' `target` ("fx1".."fx8"), strcmp'd at four sites. Master FX has no
 * modulation-target table and no knob mappings, so this is one string against
 * the slot chain's three.
 *
 * The base snapshot is why this is not a one-liner. mfx_lfo_base_valid[] is
 * indexed BY LFO, not by position, and holds the modulation base of whatever
 * the LFO currently points at. A MOVE keeps the base valid — the module went
 * with its index, and the base belongs to the module. A REMOVE does not: the
 * target string is cleared here, and if the base were left marked valid the
 * next target the user picks would be modulated around the departed module's
 * value until something happened to re-snapshot it. So the removal clears both
 * halves of the routing AND invalidates the base.
 */
static void mfx_perm_retarget_lfos(const int *map, int count) {
    for (int i = 0; i < MASTER_FX_LFO_COUNT; i++) {
        lfo_state_t *l = &shadow_master_fx_lfos[i];
        if (chain_perm_retarget(l->target, sizeof(l->target),
                                "fx", MASTER_FX_SLOTS, map, count) < 0) {
            /* Leaving `param` naming a departed module's parameter is how a
             * later `target` write silently revives half a routing. */
            l->param[0] = '\0';
            l->active = 0;
            mfx_lfo_base_valid[i] = 0;
            mfx_lfo_base_value[i] = 0.0f;
        }
    }
}

/*
 * Open an empty position at `at` (0-based), shifting the rest along.
 *
 * Nothing is loaded: the caller follows with the ordinary `fxN:module` write,
 * and for the frames in between the chain has a hole in it, which the render
 * walk skips (it tests instance/api per position). Returns 1 on success.
 */
int shadow_master_fx_insert(int at) {
    chain_perm_array_t arrays[MFX_PERM_MAX_ARRAYS];
    char *owned[MASTER_FX_SLOTS];
    int map[CHAIN_PERM_MAX_POS];

    int count = mfx_fx_count_effective();
    int n = mfx_perm_collect(arrays, owned);
    int now = chain_perm_insert(arrays, n, count, MASTER_FX_SLOTS, at, map);
    mfx_perm_restore_owned(owned);
    if (now < 0) return 0;   /* refused before anything moved */
    mfx_perm_retarget_lfos(map, count);
    mfx_fx_count = now;
    return 1;
}

/*
 * Unload position `at` and close the gap.
 *
 * The unload is real — the module is leaving, so its instance is destroyed and
 * its dlopen handle closed. It must go through shadow_master_fx_slot_unload
 * and never a memset: the struct holds both, and zeroing it leaks both
 * silently, which is quieter than the slot chain's crash and therefore worse.
 * What is NEW is that everything BEHIND it is only renumbered, not rebuilt.
 */
int shadow_master_fx_remove(int at) {
    chain_perm_array_t arrays[MFX_PERM_MAX_ARRAYS];
    char *owned[MASTER_FX_SLOTS];
    int map[CHAIN_PERM_MAX_POS];

    int count = mfx_fx_count_effective();
    if (at < 0 || at >= count) return 0;

    shadow_master_fx_slot_unload(at);

    int n = mfx_perm_collect(arrays, owned);
    int now = chain_perm_remove(arrays, n, count, at, map);
    mfx_perm_restore_owned(owned);
    if (now < 0) return 0;
    mfx_perm_retarget_lfos(map, count);
    mfx_fx_count = now;
    return 1;
}

/* Move position `from` to position `to`, both 0-based. from == to is refused
 * rather than treated as a no-op, so the caller cannot announce a move that
 * did not happen. */
int shadow_master_fx_move(int from, int to) {
    chain_perm_array_t arrays[MFX_PERM_MAX_ARRAYS];
    char *owned[MASTER_FX_SLOTS];
    int map[CHAIN_PERM_MAX_POS];

    int count = mfx_fx_count_effective();
    int n = mfx_perm_collect(arrays, owned);
    int now = chain_perm_move(arrays, n, count, from, to, map);
    mfx_perm_restore_owned(owned);
    if (now < 0) return 0;
    mfx_perm_retarget_lfos(map, count);
    mfx_fx_count = now;
    return 1;
}

/* ============================================================================
 * Send bus shape edits
 * ============================================================================
 *
 * The SAME permutation, aimed at shadow_send_fx_slots[send][] instead. It is
 * genuinely simpler than the master's rather than a trimmed copy of it, and the
 * two things it does not do are the two things fx_slot_unload_impl already
 * documents as Master FX's alone:
 *
 *   - NO LFO RETARGET. A send bus has no LFOs, so there is no table naming a
 *     position by string and nothing to re-aim.
 *   - NO LENGTH. A send publishes none; its chain is SEND_FX_SLOTS positions
 *     with holes, and the editor derives what to draw from `modules`. So the
 *     permutation is bounded by the array itself, which also means a module can
 *     be moved into a trailing empty position -- correct here, where the master
 *     would be extending a length it publishes.
 *
 * There were deliberately no verbs here at all ("a send position is emptied by
 * writing an empty string into it"). That was fine while nothing offered to
 * reorder one -- but the editor is shared, and its Shift+jog moved the model
 * and emitted a verb the shim dropped on the floor, so the picture reordered
 * and the audio did not. Reported from hardware.
 *
 * Runs on the SPI callback, like the master's: no allocation, no I/O, and the
 * caller refuses while a staged load is in flight for the same reason.
 */
#define SEND_PERM_MAX_ARRAYS 8

static int send_perm_collect(int send, chain_perm_array_t *out, char **owned_ptrs) {
    int n = 0;
    for (int i = 0; i < SEND_FX_SLOTS; i++) {
        owned_ptrs[i] = shadow_send_fx_slots[send][i].chain_params_cache;
        shadow_send_fx_slots[send][i].chain_params_cache = NULL;
    }
    /* Two arrays where the master collects five: the three it adds are its own
     * runtime chain_params caches, which live in parallel arrays there and are
     * plain FIELDS of the shared struct here -- so they rotate with it. */
    out[n++] = (chain_perm_array_t)MFX_PERM_FIELD(shadow_send_fx_slots[send]);
    out[n++] = (chain_perm_array_t)MFX_PERM_OWNED(owned_ptrs);
    return n;
}

static void send_perm_restore_owned(int send, char **owned_ptrs) {
    for (int i = 0; i < SEND_FX_SLOTS; i++) {
        shadow_send_fx_slots[send][i].chain_params_cache = owned_ptrs[i];
    }
}

static int send_perm_ok(int send) {
    return send >= 0 && send < SEND_BUSES;
}

int shadow_send_fx_insert(int send, int at) {
    if (!send_perm_ok(send)) return 0;
    chain_perm_array_t arrays[SEND_PERM_MAX_ARRAYS];
    char *owned[SEND_FX_SLOTS];
    int map[CHAIN_PERM_MAX_POS];
    int n = send_perm_collect(send, arrays, owned);
    int now = chain_perm_insert(arrays, n, SEND_FX_SLOTS, SEND_FX_SLOTS, at, map);
    send_perm_restore_owned(send, owned);
    return now < 0 ? 0 : 1;
}

int shadow_send_fx_remove(int send, int at) {
    if (!send_perm_ok(send)) return 0;
    if (at < 0 || at >= SEND_FX_SLOTS) return 0;
    chain_perm_array_t arrays[SEND_PERM_MAX_ARRAYS];
    char *owned[SEND_FX_SLOTS];
    int map[CHAIN_PERM_MAX_POS];

    /* Through the unload, never a memset: the struct holds a live instance AND
     * a dlopen handle, and zeroing it leaks both silently. */
    shadow_send_fx_slot_unload(send, at);

    int n = send_perm_collect(send, arrays, owned);
    int now = chain_perm_remove(arrays, n, SEND_FX_SLOTS, at, map);
    send_perm_restore_owned(send, owned);
    return now < 0 ? 0 : 1;
}

int shadow_send_fx_move(int send, int from, int to) {
    if (!send_perm_ok(send)) return 0;
    chain_perm_array_t arrays[SEND_PERM_MAX_ARRAYS];
    char *owned[SEND_FX_SLOTS];
    int map[CHAIN_PERM_MAX_POS];
    int n = send_perm_collect(send, arrays, owned);
    int now = chain_perm_move(arrays, n, SEND_FX_SLOTS, from, to, map);
    send_perm_restore_owned(send, owned);
    return now < 0 ? 0 : 1;
}

int shadow_master_fx_count(void) {
    return mfx_fx_count_effective();
}

int shadow_master_fx_slot_load(int slot, const char *dsp_path) {
    return shadow_master_fx_slot_load_with_config(slot, dsp_path, NULL);
}

/* The load, in a form that names no array — the same split as
 * fx_slot_unload_impl above, and for the same reason.
 *
 * The caller has already vacated the position and checked that its owned
 * chain_params buffer exists. What is left is the dlopen, the v2 handshake,
 * create_instance and the module.json parse, none of which has an opinion
 * about which chain the position belongs to.
 *
 * `what` and `idx` name the caller in the diagnostics only, so a send-bus
 * failure does not report itself as a Master FX one. Returns 0 or -1.
 *
 * DOES FILE I/O, ALLOCATES AND dlopens, so it must NOT run on the SPI
 * callback. Two callers may reach it: the shim worker
 * (shadow_fx_load_worker_tick, which is where every param-driven load goes
 * now) and boot restore / tests/host, both of which run on a thread that may
 * block. The comment here used to say it ran on the callback and call that
 * "pre-existing"; on hardware it cost ~708 dropped SPI frames on one 7.7 MB
 * bundle and timed out every param round trip on the device while it ran.
 * tests/host/test_fx_load_off_callback.sh fails if a param handler calls a
 * synchronous loader again. */
static int fx_slot_load_impl(master_fx_slot_t *s, const char *what, int idx,
                             const char *dsp_path, const char *config_json) {
    {
        char need[SCHWUNG_VERSION_STR_LEN], have[SCHWUNG_VERSION_STR_LEN];
        if (schwung_dsp_needs_newer_host(dsp_path, need, sizeof(need), have, sizeof(have))) {
            fprintf(stderr, "Shadow %s[%d]: %s needs Schwung %s (running %s): not loaded\n",
                    what, idx, dsp_path, need, have);
            return -1;
        }
    }
    s->handle = dlopen(dsp_path, RTLD_NOW | RTLD_LOCAL);
    if (!s->handle) {
        fprintf(stderr, "Shadow %s[%d]: failed to load %s: %s\n", what, idx, dsp_path, dlerror());
        return -1;
    }

    audio_fx_init_v2_fn init_fn = (audio_fx_init_v2_fn)dlsym(s->handle, AUDIO_FX_INIT_V2_SYMBOL);
    if (!init_fn) {
        fprintf(stderr, "Shadow %s[%d]: %s not found in %s\n", what, idx, AUDIO_FX_INIT_V2_SYMBOL, dsp_path);
        dlclose(s->handle);
        s->handle = NULL;
        return -1;
    }

    s->api = init_fn(&shadow_host_api);
    if (!s->api || !s->api->create_instance) {
        fprintf(stderr, "Shadow %s[%d]: init failed for %s\n", what, idx, dsp_path);
        dlclose(s->handle);
        s->handle = NULL;
        s->api = NULL;
        return -1;
    }

    /* Extract module directory from dsp_path */
    char module_dir[256];
    strncpy(module_dir, dsp_path, sizeof(module_dir) - 1);
    module_dir[sizeof(module_dir) - 1] = '\0';
    char *last_slash = strrchr(module_dir, '/');
    if (last_slash) {
        *last_slash = '\0';
    }

    s->instance = s->api->create_instance(module_dir, config_json);
    if (!s->instance) {
        fprintf(stderr, "Shadow %s[%d]: create_instance failed for %s\n", what, idx, dsp_path);
        dlclose(s->handle);
        s->handle = NULL;
        s->api = NULL;
        return -1;
    }

    strncpy(s->module_path, dsp_path, sizeof(s->module_path) - 1);
    s->module_path[sizeof(s->module_path) - 1] = '\0';

    /* Extract module ID from path */
    const char *id_start = strrchr(module_dir, '/');
    if (id_start) {
        strncpy(s->module_id, id_start + 1, sizeof(s->module_id) - 1);
    } else {
        strncpy(s->module_id, module_dir, sizeof(s->module_id) - 1);
    }
    s->module_id[sizeof(s->module_id) - 1] = '\0';

    /* Load capture rules from module.json capabilities */
    char module_json_path[512];
    snprintf(module_json_path, sizeof(module_json_path), "%s/module.json", module_dir);
    s->chain_params_cached = 0;
    s->chain_params_cache[0] = '\0';
    FILE *f = fopen(module_json_path, "r");
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size > 0 && size < 65536) {
            char *json = malloc(size + 1);
            if (json) {
                size_t nread = fread(json, 1, size, f);
                json[nread] = '\0';
                const char *caps = strstr(json, "\"capabilities\"");
                if (caps) {
                    capture_parse_json(&s->capture, caps);
                }
                /* Cache chain_params — try explicit chain_params first,
                 * then fall back to ui_hierarchy params array */
                const char *chain_params = strstr(json, "\"chain_params\"");
                if (chain_params) {
                    const char *arr_start = strchr(chain_params, '[');
                    if (arr_start) {
                        int depth = 1;
                        const char *arr_end = arr_start + 1;
                        while (*arr_end && depth > 0) {
                            if (*arr_end == '[') depth++;
                            else if (*arr_end == ']') depth--;
                            arr_end++;
                        }
                        int len = (int)(arr_end - arr_start);
                        if (len > 0 && len < MASTER_FX_CHAIN_PARAMS_MAX - 1) {
                            memcpy(s->chain_params_cache, arr_start, len);
                            s->chain_params_cache[len] = '\0';
                            s->chain_params_cached = 1;
                        }
                    }
                }
                /* Fallback: extract params from ui_hierarchy if no chain_params */
                if (!s->chain_params_cached) {
                    const char *hier = strstr(json, "\"ui_hierarchy\"");
                    if (hier) {
                        const char *params_key = strstr(hier, "\"params\"");
                        if (params_key) {
                            const char *arr_start = strchr(params_key, '[');
                            if (arr_start) {
                                int depth = 1;
                                const char *arr_end = arr_start + 1;
                                while (*arr_end && depth > 0) {
                                    if (*arr_end == '[') depth++;
                                    else if (*arr_end == ']') depth--;
                                    arr_end++;
                                }
                                int len = (int)(arr_end - arr_start);
                                if (len > 0 && len < MASTER_FX_CHAIN_PARAMS_MAX - 1) {
                                    memcpy(s->chain_params_cache, arr_start, len);
                                    s->chain_params_cache[len] = '\0';
                                    s->chain_params_cached = 1;
                                }
                            }
                        }
                    }
                }
                free(json);
            }
        }
        fclose(f);
    }

    /* Check for optional MIDI handler */
    {
        typedef void (*fx_on_midi_fn)(void *, const uint8_t *, int, int);
        s->on_midi = (fx_on_midi_fn)dlsym(s->handle, "move_audio_fx_on_midi");
    }


    return 0;
}

int shadow_master_fx_slot_load_with_config(int slot, const char *dsp_path, const char *config_json) {
    if (slot < 0 || slot >= MASTER_FX_SLOTS) return -1;
    master_fx_slot_t *s = &shadow_master_fx_slots[slot];

    if (!dsp_path || !dsp_path[0]) {
        shadow_master_fx_slot_unload(slot);
        return 0;
    }

    /* If startup failed to give this position its owned caches, refuse rather
     * than load a module whose param readers would then dereference NULL on
     * the audio thread. Cheap pointer test, not a retry. (This function no
     * longer runs on the callback — see the header — but the readers it would
     * be arming still do, so the refusal stands for their sake.) */
    if (!s->chain_params_cache || !mfx_runtime_chain_params_cache[slot]) {
        return -1;
    }

    /* Already loaded? (skip check if config_json provided) */
    if (!config_json && strcmp(s->module_path, dsp_path) == 0 && s->instance) {
        return 0;
    }

    shadow_master_fx_slot_unload(slot);
    /* The LFO runtime cache is Master FX's alone, so it is reset here rather
     * than inside the shared loader. Redundant with the unload above, and kept
     * as the belt to its braces — the LFO refresh parses a param table through
     * these buffers. */
    mfx_runtime_chain_params_cached[slot] = 0;
    mfx_runtime_chain_params_cache[slot][0] = '\0';
    mfx_runtime_chain_params_last_fetch_ms[slot] = 0;

    int rc = fx_slot_load_impl(s, "master FX", slot, dsp_path, config_json);
    if (rc != 0) return rc;

    /* A load can extend the chain, and two paths get here without a shape edit
     * to set the length: boot restore and a patch/config load. Raising the
     * count here is what stops a running module being invisible to an editor
     * that bounds its list by the published count. */
    if (slot >= mfx_fx_count) mfx_fx_count = slot + 1;

    fprintf(stderr, "Shadow master FX[%d]: loaded %s\n", slot, dsp_path);
    return 0;
}

/* --- Global send bus FX positions ----------------------------------------
 *
 * The same two operations against shadow_send_fx_slots[][]. Separate entry
 * points rather than an array parameter on the Master FX pair, because the two
 * chains differ in what they carry EITHER SIDE of the shared middle: Master FX
 * has the LFO runtime caches and a published fx_count, a send has neither.
 * Threading both through as nullable parameters would put that difference at
 * every call site instead of in these two short functions. */

/* Every send position's owned module.json chain_params buffer.
 *
 * SEND_BUSES * SEND_FX_SLOTS * 64 KB = 1 MB, allocated once at shim startup
 * and never freed, exactly like the Master FX pair. Eagerly, even though most
 * devices will load nothing into a send: the only moment that could trigger a
 * lazy allocation is the load itself, and that runs on the SPI callback where
 * a failed malloc has nowhere to go. So it is allocated off the callback or
 * not at all.
 *
 * There is deliberately no send equivalent of mfx_runtime_chain_params_cache.
 * That second buffer exists to serve the LFO base-value refresh, and a send
 * has no LFOs — so sends cost 1 MB, not the 2 MB the plan quoted for the
 * mirrored pair.
 *
 * Idempotent and gap-filling, same contract as shadow_master_fx_storage_ensure. */
int shadow_send_fx_storage_ensure(void) {
    int all_present = 1;
    for (int sb = 0; sb < SEND_BUSES; sb++) {
        for (int i = 0; i < SEND_FX_SLOTS; i++) {
            master_fx_slot_t *s = &shadow_send_fx_slots[sb][i];
            if (!s->chain_params_cache) {
                s->chain_params_cache = calloc(1, MASTER_FX_CHAIN_PARAMS_MAX);
            }
            if (!s->chain_params_cache) all_present = 0;
        }
    }
    if (!all_present) {
        /* Not fatal and not rolled back: whatever was allocated stays, a later
         * call fills the gaps, and shadow_send_fx_slot_load_with_config refuses
         * to bring a position up meanwhile — so no reader can reach a missing
         * buffer. */
        unified_log("shim", LOG_LEVEL_ERROR,
                    "Send FX: chain_params cache allocation failed; sends stay unloadable");
    }
    return all_present;
}

void shadow_send_fx_slot_unload(int send, int pos) {
    if (send < 0 || send >= SEND_BUSES) return;
    if (pos < 0 || pos >= SEND_FX_SLOTS) return;
    fx_slot_unload_impl(&shadow_send_fx_slots[send][pos]);
}

int shadow_send_fx_slot_load_with_config(int send, int pos, const char *dsp_path,
                                         const char *config_json) {
    if (send < 0 || send >= SEND_BUSES) return -1;
    if (pos < 0 || pos >= SEND_FX_SLOTS) return -1;
    master_fx_slot_t *s = &shadow_send_fx_slots[send][pos];

    if (!dsp_path || !dsp_path[0]) {
        shadow_send_fx_slot_unload(send, pos);
        return 0;
    }

    /* Same refusal as Master FX: no owned buffer, no load. Without it the
     * module.json parse inside the shared loader would write through a NULL
     * chain_params_cache on the SPI callback — which is the whole reason
     * shadow_send_fx_storage_ensure exists. */
    if (!s->chain_params_cache) return -1;

    if (!config_json && strcmp(s->module_path, dsp_path) == 0 && s->instance) {
        return 0;
    }

    /* Read the OCCUPANCY BEFORE the unload below, or the answer is always
     * "empty" -- this position is about to be emptied by us. It is the whole
     * bus, not this position: see send_return_level_on_load. */
    int bus_was_empty = 1;
    for (int i = 0; i < SEND_FX_SLOTS; i++) {
        if (shadow_send_fx_slots[send][i].instance) { bus_was_empty = 0; break; }
    }

    shadow_send_fx_slot_unload(send, pos);

    int rc = fx_slot_load_impl(s, "send FX", send * SEND_FX_SLOTS + pos,
                               dsp_path, config_json);
    if (rc != 0) return rc;

    /* The first effect in an empty send opens its return. A failed load does
     * not reach here, so a send that stayed empty keeps its silent return. */
    shadow_send_return_level[send] =
        send_return_level_on_load(bus_was_empty, shadow_send_return_level[send]);

    fprintf(stderr, "Shadow send FX[%d][%d]: loaded %s\n", send, pos, dsp_path);
    return 0;
}

int shadow_send_fx_slot_load(int send, int pos, const char *dsp_path) {
    return shadow_send_fx_slot_load_with_config(send, pos, dsp_path, NULL);
}

void shadow_send_fx_unload_all(void) {
    for (int sb = 0; sb < SEND_BUSES; sb++) {
        for (int i = 0; i < SEND_FX_SLOTS; i++) shadow_send_fx_slot_unload(sb, i);
    }
}

/* ============================================================================
 * Async FX position loading — the expensive half, off the SPI callback
 * ============================================================================
 *
 * fx_slot_load_impl above dlopens a shared object, runs create_instance and
 * reads module.json. All three are file I/O and allocation, and both `module`
 * param writes reached it from shadow_inprocess_handle_param_request — i.e.
 * from the SPI callback, at SCHED_FIFO 70 on core 3, inside a ~2370 us frame
 * budget shared with the whole device. Loading a 7.7 MB CLAP bundle there was
 * measured on hardware at ~708 dropped SPI frames (~2 s) in one write, during
 * which every param round trip on the device timed out at its 100 ms deadline
 * — including the ones the editor needed to draw, which is why the screen sat
 * on "Loading" and why the state file kept the previous module (the saver
 * refuses to write on a failed read, correctly).
 *
 * BUS FX ALREADY DO THIS. chain_bus.c moved exactly this work to a worker, and
 * the send positions were left on the callback only because Master FX was.
 * Everything below is that mechanism transplanted, not a second one:
 *
 *   RT     records the request and returns. It never dlopens, never allocates
 *          and never opens a file.
 *   WORKER (the shim's existing SCHED_OTHER thread on cores 0-2 — see
 *          shim_worker.c; NOT a new pthread_create from the callback, which
 *          would inherit SCHED_FIFO 70 and starve Move's own Link Main at 35)
 *          does the dlopen, create_instance and module.json parse into a
 *          STAGING master_fx_slot_t.
 *   RT     INSTALLS the staged realisation into the live position — pointer
 *          stores and two small memcpys, no allocation — and hands the
 *          outgoing module's instance and handle to the worker to destroy.
 *
 * WHY A STAGE AND NOT A GATE OVER THE LIVE STRUCT. shadow_master_fx_slots and
 * shadow_send_fx_slots are read unguarded from the render loop, the MIDI
 * forwarder, the param handler and the two snapshot serializers — dozens of
 * sites, none of which knows about a gate. Keeping the RT thread the ONLY
 * WRITER of those fields means not one of them has to change, which is the
 * whole reason this shape was chosen over gating each reader.
 *
 * The gate that does exist (fx_load_gate.h) guards the HANDOVER, and it is a
 * sequence number for the reason chain_bus.c's is: a boolean lets a preempted
 * worker re-open a gate the RT thread has closed, which puts dlclose() in a
 * race with the render path. Here the RT thread owns BOTH stores — the close
 * (req_seq) and the open (done_seq) — and the worker's only publication is the
 * stage's own state word, which the install refuses whenever the seq it
 * carries is no longer the one being asked for.
 */

/* Every Master FX and send position, in one flat index space, because the
 * loader has nothing to say about which chain a position belongs to — the same
 * reason fx_slot_load_impl takes a master_fx_slot_t and not an array. Master
 * positions come first so a master index IS its flat index. */
#define FX_LOAD_POSITIONS (MASTER_FX_SLOTS + SEND_BUSES * SEND_FX_SLOTS)

int shadow_fx_load_flat_master(int slot) {
    if (slot < 0 || slot >= MASTER_FX_SLOTS) return -1;
    return slot;
}

int shadow_fx_load_flat_send(int send, int pos) {
    if (send < 0 || send >= SEND_BUSES) return -1;
    if (pos < 0 || pos >= SEND_FX_SLOTS) return -1;
    return MASTER_FX_SLOTS + send * SEND_FX_SLOTS + pos;
}

static master_fx_slot_t *fx_load_live(int flat) {
    if (flat < 0 || flat >= FX_LOAD_POSITIONS) return NULL;
    if (flat < MASTER_FX_SLOTS) return &shadow_master_fx_slots[flat];
    int f = flat - MASTER_FX_SLOTS;
    return &shadow_send_fx_slots[f / SEND_FX_SLOTS][f % SEND_FX_SLOTS];
}

/* Per-position request. See fx_load_gate.h for what each counter means and for
 * why there are three of them rather than one. */
typedef struct {
    volatile unsigned req_seq;    /* RT only. THE CLOSE. */
    volatile unsigned req_pub;    /* RT only. Catches up with req_seq once the
                                   * path below is fully written. */
    volatile unsigned done_seq;   /* RT only, at install. THE OPEN. */
    volatile int failed;          /* RT only, at install: outcome of done_seq. */
    char req_path[256];           /* RT writes between the close and the publish;
                                   * the worker reads it only while
                                   * fx_load_request_readable() says so. */
    /*
     * The module id the path names, derived on the RT side at request time.
     *
     * IT IS WHAT THE POSITION ANSWERS WITH WHILE IT LOADS. The alternatives
     * are both wrong and both were tried: naming the OUTGOING module makes the
     * component entry gate open the editor of the module being replaced, and
     * answering EMPTY makes the autosave read the position as vacated and
     * write "{}" over the state file — the erase every `modules` snapshot in
     * this file exists to prevent. Naming the module that is arriving is the
     * only answer that is true, and it is the one the entry gate is built for:
     * a named module whose ui_hierarchy is still "" asks is_loading, gets "1",
     * and holds.
     */
    char req_id[64];
} fx_load_req_t;

static fx_load_req_t fx_load_reqs[FX_LOAD_POSITIONS];

/* The single in-flight realisation.
 *
 * ONE, not a queue: a load is a user gesture and they do not overlap in
 * practice, and one stage is one 64 KB buffer instead of FX_LOAD_POSITIONS of
 * them. A second request while one is in flight simply waits — its position
 * reads as LOADING throughout, which is exactly what the UI needs to show.
 */
#define FX_STAGE_IDLE    0   /* the worker may take the next request */
#define FX_STAGE_WORKING 1   /* worker-owned; RT must not look */
#define FX_STAGE_READY   2   /* a realisation is waiting to be installed */
#define FX_STAGE_FAILED  3   /* the load did not produce a module */

static struct {
    volatile int state;
    int flat;                 /* which position; worker writes before READY */
    unsigned seq;             /* the req_seq this realisation answers */
    master_fx_slot_t staged;  /* fx_slot_load_impl fills this, unchanged */
} fx_stage;

/*
 * Instances and dlopen handles on their way out.
 *
 * destroy_instance and dlclose are the teardown half of the same expense, so
 * they go to the worker too. The RT thread only ever moves three pointers into
 * this ring; the worker drains it.
 *
 * A FULL RING DEFERS THE INSTALL rather than freeing on the callback or
 * leaking: the stage stays READY and the next frame tries again. Sixteen is
 * far past what a human can queue at ~200 ms of worker cadence.
 */
#define FX_RETIRE_SLOTS 16
typedef struct {
    void *handle;
    audio_fx_api_v2_t *api;
    void *instance;
} fx_retire_t;
static fx_retire_t fx_retire_ring[FX_RETIRE_SLOTS];
static volatile unsigned fx_retire_head;   /* RT produces */
static volatile unsigned fx_retire_tail;   /* worker consumes */

static int fx_retire_full(void) {
    return (fx_retire_head - __atomic_load_n(&fx_retire_tail, __ATOMIC_ACQUIRE))
           >= FX_RETIRE_SLOTS;
}

/* RT. Caller has already checked fx_retire_full(). */
static void fx_retire_push(master_fx_slot_t *s) {
    if (!s->handle && !s->instance) return;
    unsigned h = fx_retire_head;
    fx_retire_ring[h & (FX_RETIRE_SLOTS - 1)].handle = s->handle;
    fx_retire_ring[h & (FX_RETIRE_SLOTS - 1)].api = s->api;
    fx_retire_ring[h & (FX_RETIRE_SLOTS - 1)].instance = s->instance;
    __atomic_store_n(&fx_retire_head, h + 1u, __ATOMIC_RELEASE);
    s->handle = NULL;
    s->api = NULL;
    s->instance = NULL;
    s->on_midi = NULL;
}

/* Worker. */
static void fx_retire_drain(void) {
    for (;;) {
        unsigned t = fx_retire_tail;
        if (t == __atomic_load_n(&fx_retire_head, __ATOMIC_ACQUIRE)) return;
        fx_retire_t r = fx_retire_ring[t & (FX_RETIRE_SLOTS - 1)];
        if (r.api && r.instance && r.api->destroy_instance) {
            r.api->destroy_instance(r.instance);
        }
        if (r.handle) dlclose(r.handle);
        __atomic_store_n(&fx_retire_tail, t + 1u, __ATOMIC_RELEASE);
    }
}

/*
 * The stage's own owned chain_params buffer.
 *
 * fx_slot_load_impl writes the module.json snapshot through
 * staged.chain_params_cache, so the stage needs the same
 * MASTER_FX_CHAIN_PARAMS_MAX buffer every real position has — and the install
 * SWAPS the two pointers rather than memcpying 64 KB on the callback. A swap
 * keeps the "OWNED BUFFER, NEVER NULL" invariant on both sides by
 * construction: each side still holds exactly one buffer of exactly that size,
 * only a different one.
 *
 * Allocated here for the same reason the two storage_ensure functions are:
 * the only other moment is the load itself, and a failed malloc there has
 * nowhere to go. While it is missing, shadow_fx_load_request refuses, so no
 * position can be brought up without it.
 */
int shadow_fx_load_storage_ensure(void) {
    if (!fx_stage.staged.chain_params_cache) {
        fx_stage.staged.chain_params_cache = calloc(1, MASTER_FX_CHAIN_PARAMS_MAX);
    }
    if (!fx_stage.staged.chain_params_cache) {
        unified_log("shim", LOG_LEVEL_ERROR,
                    "FX loader: no staging param cache; FX positions stay unloadable");
        return 0;
    }
    return 1;
}

/*
 * RT: record the intent and return. Nothing here allocates, opens a file or
 * dlopens; the whole cost is a bounded strncpy and three stores.
 *
 * Returns 0 if the request was ACCEPTED — which is not the same as loaded.
 * The caller must not report a load; shadow_fx_load_state() is what the UI
 * reads, and it says LOADING until the install lands. Returns -1 only for a
 * request that can never be served (bad index, no owned buffer), which is a
 * real error 7 and not a wait.
 *
 * An empty path is an UNLOAD, and it goes through the worker too — the
 * destroy_instance and dlclose it ends in are the same expense as the load.
 */
/*
 * The module id ".../audio_fx/<id>/<id>.so" names — the same derivation
 * fx_slot_load_impl makes (dirname, then basename of that), restated here
 * because the pending answer has to be available before the worker has run.
 * RT-safe: one bounded copy and two strrchr on the stack.
 */
static void fx_load_id_from_path(const char *path, char *out, size_t out_len) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", path ? path : "");
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0';
    const char *id = strrchr(dir, '/');
    snprintf(out, out_len, "%s", id ? id + 1 : dir);
}

int shadow_fx_load_request(int flat, const char *dsp_path) {
    master_fx_slot_t *s = fx_load_live(flat);
    if (!s) return -1;
    /* Same refusal the synchronous loaders make, and for the same reason: the
     * module.json parse writes through chain_params_cache, so a position
     * without one must never come up. Checked on BOTH buffers because the
     * install swaps them. */
    if (!s->chain_params_cache || !fx_stage.staged.chain_params_cache) return -1;
    if (flat < MASTER_FX_SLOTS && !mfx_runtime_chain_params_cache[flat]) return -1;

    const char *path = dsp_path ? dsp_path : "";
    if (strlen(path) >= sizeof(fx_load_reqs[0].req_path)) return -1;

    fx_load_req_t *r = &fx_load_reqs[flat];

    /* Already exactly this, settled and not failed? Nothing to do — the same
     * short-circuit the synchronous loaders make, kept so a redundant write
     * does not tear down and rebuild a running module. */
    if (fx_load_state(r->req_seq, r->done_seq, r->failed) == FX_LOAD_SETTLED &&
        strcmp(s->module_path, path) == 0 && (s->instance || !path[0])) {
        return 0;
    }

    /* THE CLOSE FIRST, ALWAYS. Bumping req_seq invalidates any realisation the
     * worker is already carrying for this position and makes the position read
     * as LOADING from this instruction on. Writing the path first and bumping
     * afterwards is the ordering bug tests/host/test_bus_gate_ordering.sh was
     * written for on the bus side: the worker would read a path belonging to
     * the request it had just been told to abandon.
     * tests/host/test_fx_load_gate_ordering.sh pins it here. */
    __atomic_store_n(&r->req_seq, fx_load_next_seq(r->req_seq), __ATOMIC_RELEASE);

    snprintf(r->req_path, sizeof(r->req_path), "%s", path);
    if (path[0]) fx_load_id_from_path(path, r->req_id, sizeof(r->req_id));
    else r->req_id[0] = '\0';

    /* THE PUBLISH, last: only now may the worker read req_path. */
    __atomic_store_n(&r->req_pub, r->req_seq, __ATOMIC_RELEASE);
    return 0;
}

/*
 * What this position is doing right now — FX_LOAD_SETTLED / LOADING / FAILED.
 *
 * This is the whole of what the editor needs and it is why the load had to
 * become asynchronous rather than merely slow: a load that fails must not look
 * identical to one still running, and neither may look identical to a loaded
 * module. Served on the param surface as `<prefix>:is_loading` and
 * `<prefix>:load_error`.
 */
/*
 * What this position should CALL ITSELF right now: the module that is arriving
 * while one is, otherwise the module that is there. `want_path` picks the DSP
 * path over the module id.
 *
 * Every place that names a position goes through here — `:module`, `:name` and
 * both `modules` snapshots — so the three cannot disagree about which module a
 * loading position belongs to, which is the pairing failure the one-read
 * snapshot was introduced to remove.
 */
const char *shadow_fx_load_pending_name(int flat, int want_path) {
    if (flat < 0 || flat >= FX_LOAD_POSITIONS) return "";
    const fx_load_req_t *r = &fx_load_reqs[flat];
    if (shadow_fx_load_state(flat) != FX_LOAD_LOADING) {
        const master_fx_slot_t *s = fx_load_live(flat);
        if (!s) return "";
        return want_path ? s->module_path : s->module_id;
    }
    return want_path ? r->req_path : r->req_id;
}

int shadow_fx_load_state(int flat) {
    if (flat < 0 || flat >= FX_LOAD_POSITIONS) return FX_LOAD_SETTLED;
    const fx_load_req_t *r = &fx_load_reqs[flat];
    return fx_load_state(__atomic_load_n(&r->req_seq, __ATOMIC_ACQUIRE),
                         r->done_seq, r->failed);
}

/*
 * RT: abandon whatever is in flight for `flat`, without loading anything.
 *
 * Used by the paths that tear a chain down synchronously (shadow_chain_defaults,
 * the unload-alls). Advancing done_seq to the closed seq is what stops the
 * worker's in-flight realisation being installed into a position that has since
 * been emptied — the install still sees it, but as STALE, and retires it.
 */
void shadow_fx_load_cancel_all(void) {
    for (int i = 0; i < FX_LOAD_POSITIONS; i++) {
        fx_load_req_t *r = &fx_load_reqs[i];
        __atomic_store_n(&r->req_seq, fx_load_next_seq(r->req_seq), __ATOMIC_RELEASE);
        r->req_path[0] = '\0';
        __atomic_store_n(&r->req_pub, r->req_seq, __ATOMIC_RELEASE);
        r->done_seq = r->req_seq;
        r->failed = 0;
    }
}

/* Is anything at all in flight? The Master FX shape verbs refuse while there
 * is: insert/remove/move PERMUTE the position array, and a realisation stamped
 * with a flat index would land in whatever moved into it. */
int shadow_fx_load_any_in_flight(void) {
    for (int i = 0; i < FX_LOAD_POSITIONS; i++) {
        if (shadow_fx_load_state(i) == FX_LOAD_LOADING) return 1;
    }
    return 0;
}

/*
 * RT, once per SPI frame: install a finished realisation.
 *
 * Runs on the same thread as the render and every other reader of these
 * structs, which is what makes the field-by-field copy below safe with no gate
 * over them. Nothing here allocates, opens a file or logs — the worker does
 * the logging, because it may.
 */
void shadow_fx_load_install_tick(void) {
    int st = __atomic_load_n(&fx_stage.state, __ATOMIC_ACQUIRE);
    if (st != FX_STAGE_READY && st != FX_STAGE_FAILED) return;

    int flat = fx_stage.flat;
    master_fx_slot_t *live = fx_load_live(flat);
    if (!live) {                       /* unreachable; refuse rather than write */
        __atomic_store_n(&fx_stage.state, FX_STAGE_IDLE, __ATOMIC_RELEASE);
        return;
    }
    fx_load_req_t *r = &fx_load_reqs[flat];

    /* The outgoing module, and possibly a stale incoming one, both have to fit.
     * Deferring is free — the stage stays READY and we are called every frame. */
    if (fx_retire_full()) return;

    /* STALE: the request moved on while the worker worked. Retire what it
     * built and leave done_seq alone, so the worker comes back for the newer
     * request. This is the branch the sequence number exists for. */
    if (!fx_load_stage_current(fx_stage.seq,
                               __atomic_load_n(&r->req_seq, __ATOMIC_ACQUIRE))) {
        fx_retire_push(&fx_stage.staged);
        fx_stage.staged.module_path[0] = '\0';
        fx_stage.staged.module_id[0] = '\0';
        fx_stage.staged.chain_params_cached = 0;
        __atomic_store_n(&fx_stage.state, FX_STAGE_IDLE, __ATOMIC_RELEASE);
        return;
    }

    /* Read the send bus's occupancy BEFORE the position is vacated, exactly as
     * the synchronous loader does — see send_return_level_on_load. */
    int send_bus = (flat >= MASTER_FX_SLOTS) ? (flat - MASTER_FX_SLOTS) / SEND_FX_SLOTS : -1;
    int bus_was_empty = 1;
    if (send_bus >= 0) {
        for (int i = 0; i < SEND_FX_SLOTS; i++) {
            if (shadow_send_fx_slots[send_bus][i].instance) { bus_was_empty = 0; break; }
        }
    }

    /* Vacate. Everything expensive about this is the worker's; what is left
     * here is what fx_slot_unload_impl does minus the destroy and the dlclose,
     * which fx_retire_push has just taken. */
    fx_retire_push(live);
    live->module_path[0] = '\0';
    live->module_id[0] = '\0';
    live->bypassed = 0;
    capture_clear(&live->capture);
    if (flat < MASTER_FX_SLOTS) {
        mfx_runtime_chain_params_cached[flat] = 0;
        if (mfx_runtime_chain_params_cache[flat]) mfx_runtime_chain_params_cache[flat][0] = '\0';
        mfx_runtime_chain_params_last_fetch_ms[flat] = 0;
    }
    live->chain_params_cached = 0;
    live->chain_params_cache[0] = '\0';

    if (st == FX_STAGE_READY && fx_stage.staged.instance) {
        master_fx_slot_t *sg = &fx_stage.staged;
        /* SWAP the owned buffers rather than memcpy 64 KB on the callback.
         * Each side keeps exactly one MASTER_FX_CHAIN_PARAMS_MAX buffer. */
        char *mine = live->chain_params_cache;
        live->chain_params_cache = sg->chain_params_cache;
        sg->chain_params_cache = mine;

        live->handle = sg->handle;
        live->api = sg->api;
        live->instance = sg->instance;
        live->on_midi = sg->on_midi;
        live->capture = sg->capture;
        live->chain_params_cached = sg->chain_params_cached;
        memcpy(live->module_path, sg->module_path, sizeof(live->module_path));
        memcpy(live->module_id, sg->module_id, sizeof(live->module_id));

        sg->handle = NULL;
        sg->api = NULL;
        sg->instance = NULL;
        sg->on_midi = NULL;
        sg->module_path[0] = '\0';
        sg->module_id[0] = '\0';
        sg->chain_params_cached = 0;

        if (flat < MASTER_FX_SLOTS && flat >= mfx_fx_count) mfx_fx_count = flat + 1;
        if (send_bus >= 0) {
            shadow_send_return_level[send_bus] =
                send_return_level_on_load(bus_was_empty, shadow_send_return_level[send_bus]);
        }
    }

    /* THE OPEN, and the outcome it carries. A staged UNLOAD ("" was asked for)
     * arrives as READY with no instance and is not a failure. */
    r->failed = (st == FX_STAGE_FAILED) ? 1 : 0;
    __atomic_store_n(&r->done_seq, fx_stage.seq, __ATOMIC_RELEASE);
    __atomic_store_n(&fx_stage.state, FX_STAGE_IDLE, __ATOMIC_RELEASE);
}

/*
 * WORKER (shim_worker.c, SCHED_OTHER on cores 0-2), ~5 Hz.
 *
 * Everything RT-unsafe in an FX position's lifetime happens here and nowhere
 * else on the load path: dlopen, dlsym, create_instance, the module.json read
 * and parse, destroy_instance, dlclose and the logging about all of them.
 *
 * It does NOT demote itself — it does not have to, because it is not its own
 * thread. shim_worker.c's worker_main is created from shim init (not from the
 * SPI callback) and demotes to SCHED_OTHER and pins to cores 0-2 as its first
 * action. Adding a pthread_create here instead would inherit the callback's
 * SCHED_FIFO 70, above Move's own Link Main at 35, and starve the audio
 * publisher — the exact dropouts going off-thread is meant to avoid.
 */
void shadow_fx_load_worker_tick(void) {
    fx_retire_drain();

    if (__atomic_load_n(&fx_stage.state, __ATOMIC_ACQUIRE) != FX_STAGE_IDLE) return;
    if (!fx_stage.staged.chain_params_cache) return;

    for (int flat = 0; flat < FX_LOAD_POSITIONS; flat++) {
        fx_load_req_t *r = &fx_load_reqs[flat];
        unsigned pub = __atomic_load_n(&r->req_pub, __ATOMIC_ACQUIRE);
        unsigned seq = __atomic_load_n(&r->req_seq, __ATOMIC_ACQUIRE);
        if (!fx_load_request_readable(seq, pub, r->done_seq)) continue;

        char path[sizeof(r->req_path)];
        snprintf(path, sizeof(path), "%s", r->req_path);
        /* The path is only written between a close and its publish, so a
         * req_seq that has moved since means this copy may be torn. Leave it;
         * the newer request is picked up on the next pass. */
        if (__atomic_load_n(&r->req_seq, __ATOMIC_ACQUIRE) != pub) continue;

        fx_stage.flat = flat;
        fx_stage.seq = pub;
        __atomic_store_n(&fx_stage.state, FX_STAGE_WORKING, __ATOMIC_RELEASE);

        int rc = 0;
        if (path[0]) {
            const char *what = (flat < MASTER_FX_SLOTS) ? "master FX" : "send FX";
            shim_rt_audit_note_module(path);
            rc = fx_slot_load_impl(&fx_stage.staged, what, flat, path, NULL);
            shim_rt_audit_note_module(NULL);
        } else {
            /* An unload has nothing to build. The install still runs, and it is
             * what retires the outgoing module. */
            fx_stage.staged.module_path[0] = '\0';
            fx_stage.staged.module_id[0] = '\0';
            fx_stage.staged.chain_params_cached = 0;
        }

        __atomic_store_n(&fx_stage.state,
                         rc == 0 ? FX_STAGE_READY : FX_STAGE_FAILED,
                         __ATOMIC_RELEASE);
        {
            char msg[320];
            snprintf(msg, sizeof(msg), "FX loader: %s[%d] %s %s",
                     (flat < MASTER_FX_SLOTS) ? "master" : "send", flat,
                     rc == 0 ? (path[0] ? "loaded" : "unloaded") : "FAILED", path);
            unified_log("shim", rc == 0 ? LOG_LEVEL_DEBUG : LOG_LEVEL_ERROR, msg);
        }
        return;   /* one position per pass; the install has to run in between */
    }
}

int shadow_master_fx_load(const char *dsp_path) {
    return shadow_master_fx_slot_load(0, dsp_path);
}

void shadow_master_fx_unload(void) {
    shadow_master_fx_slot_unload(0);
}

/* Which MIDI channel Master FX listens on. FX_MIDI_CHANNEL_ALL (the default)
 * means every channel, which is what Master FX did before this setting existed
 * — see fx_midi_filter.h for why any other default is a silent break.
 * Published as `master_fx:midi_channel`; persisted in shadow_config.json and
 * re-read at shim init. */
volatile int master_fx_midi_channel = FX_MIDI_CHANNEL_ALL;

/* THE chokepoint for MIDI into Master FX AND the two send buses.
 *
 * The sends are fed here too (#680). They are hosted exactly like Master FX
 * and every send position resolves `move_audio_fx_on_midi` through the same
 * fx_slot_load_impl, but nothing ever called it: this loop walked
 * shadow_master_fx_slots only, so a ducker on a reverb return never heard its
 * trigger. Feeding them from the chokepoint, rather than from each of its
 * three callers, gives the sends every rule Master FX already has — the
 * cable-0 pad guard upstream, and the listen channel below.
 *
 * The sends use the MASTER BUS's listen channel. They have no MIDI Ch of
 * their own: the send settings menu already says so, and the shim serves no
 * send<N>:midi_channel.
 *
 * The channel filter lives HERE rather than at the call sites on purpose.
 * There are three of them — the shim's cable-0 MIDI_IN scan, and both
 * shadow_midi.c dispatch paths — and the bug this fixes is precisely that
 * each grew its own ad-hoc guard (or none) without anyone noticing the others
 * existed. Filtering at the single point they all funnel through means a
 * fourth caller cannot be added ungated.
 *
 * Note-range filtering is deliberately NOT here: two of the three callers
 * carry external MIDI, where a note number is a pitch. That guard is
 * cable-0-only and lives at those call sites. */
void shadow_master_fx_forward_midi(const uint8_t *msg, int len, int source) {
    if (len >= 1 && !fx_midi_channel_accepts(master_fx_midi_channel, msg[0]))
        return;
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        master_fx_slot_t *s = &shadow_master_fx_slots[i];
        if (s->on_midi && s->instance) {
            s->on_midi(s->instance, msg, len, source);
        }
    }
    for (int sb = 0; sb < SEND_BUSES; sb++) {
        for (int i = 0; i < SEND_FX_SLOTS; i++) {
            master_fx_slot_t *s = &shadow_send_fx_slots[sb][i];
            if (s->on_midi && s->instance) {
                s->on_midi(s->instance, msg, len, source);
            }
        }
    }
}

/* Union of the capture rules of every LOADED Master FX position.
 *
 * Gated on `instance` for the same reason shadow_master_fx_forward_midi is: a
 * position with no instance cannot receive the event, so it must not claim it.
 * Bounded by the cap rather than shadow_master_fx_count() on purpose — this
 * answers "can any running module hear this", and a count that has drifted
 * below a loaded position must not silence it.
 *
 * See the header for why this is a union over positions instead of the
 * position-0 pointer it replaced. */
int shadow_master_fx_captures_note(uint8_t note) {
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        const master_fx_slot_t *s = &shadow_master_fx_slots[i];
        if (!s->instance) continue;
        if (capture_has_note(&s->capture, note)) return 1;
    }
    return 0;
}

int shadow_master_fx_captures_cc(uint8_t cc) {
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        const master_fx_slot_t *s = &shadow_master_fx_slots[i];
        if (!s->instance) continue;
        if (capture_has_cc(&s->capture, cc)) return 1;
    }
    return 0;
}

/* ============================================================================
 * Capture Loading
 * ============================================================================ */

static void capture_debug_log(const char *msg) {
    FILE *log = fopen("/data/UserData/schwung/shadow_capture_debug.log", "a");
    if (log) {
        fprintf(log, "%s\n", msg);
        fclose(log);
    }
}

void shadow_slot_load_capture(int slot, int patch_index) {
    char dbg[512];
    snprintf(dbg, sizeof(dbg), "shadow_slot_load_capture: slot=%d patch_index=%d", slot, patch_index);
    capture_debug_log(dbg);

    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    if (!shadow_chain_slots[slot].instance) {
        capture_debug_log("  -> no instance");
        return;
    }
    if (!shadow_plugin_v2 || !shadow_plugin_v2->get_param) {
        capture_debug_log("  -> no plugin_v2/get_param");
        return;
    }

    capture_clear(&shadow_chain_slots[slot].capture);

    char key[32];
    char path[512];
    snprintf(key, sizeof(key), "patch_path_%d", patch_index);
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance, key, path, sizeof(path));
    snprintf(dbg, sizeof(dbg), "  -> get_param(%s) len=%d", key, len);
    capture_debug_log(dbg);
    if (len <= 0) return;
    path[len < (int)sizeof(path) ? len : (int)sizeof(path) - 1] = '\0';
    snprintf(dbg, sizeof(dbg), "  -> path: %s", path);
    capture_debug_log(dbg);

    FILE *f = fopen(path, "r");
    if (!f) {
        capture_debug_log("  -> fopen failed");
        return;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > 65536) {
        fclose(f);
        return;
    }

    char *json = malloc(size + 1);
    if (!json) {
        fclose(f);
        return;
    }

    size_t nread = fread(json, 1, size, f);
    json[nread] = '\0';
    fclose(f);

    capture_parse_json(&shadow_chain_slots[slot].capture, json);
    free(json);

    /* Log capture rules summary */
    int has_notes = 0, has_ccs = 0;
    for (int b = 0; b < 16; b++) {
        if (shadow_chain_slots[slot].capture.notes[b]) has_notes = 1;
        if (shadow_chain_slots[slot].capture.ccs[b]) has_ccs = 1;
    }
    snprintf(dbg, sizeof(dbg), "  -> capture parsed: has_notes=%d has_ccs=%d", has_notes, has_ccs);
    capture_debug_log(dbg);
    snprintf(dbg, sizeof(dbg), "  -> note 16 captured: %d", capture_has_note(&shadow_chain_slots[slot].capture, 16));
    capture_debug_log(dbg);
    if (has_notes || has_ccs) {
        snprintf(dbg, sizeof(dbg), "Slot %d capture loaded: notes=%d ccs=%d",
                 slot, has_notes, has_ccs);
        shadow_log(dbg);
    }
}

/* ============================================================================
 * Boot - Load Chain
 * ============================================================================ */

/* Boot feedback guard: a freshly-restored slot whose synth pulls audio in from
 * line-in/mic (e.g. Line In) would push the input straight to the speakers on
 * boot — runaway feedback if speakers are active and no cable is plugged. Jack
 * state is unknown to the shim at boot, so we can't evaluate the risk here.
 * Instead we BYPASS the synth (the existing, user-visible "B" glyph state that
 * Mute+JogClick toggles), which silences its render — and set feedback_hold as a
 * marker so the JS reconcile knows this bypass is the boot guard's (and may
 * auto-clear it once jack state is safe). The user keeps a discoverable, manual
 * way to enable it (un-bypass) regardless. Bypass is applied AFTER load_file, so
 * it isn't clobbered by the per-set mute-state load (which only touches `muted`).
 * We deliberately do not use `muted` here — that's the user's mix control. */
static void shadow_slot_apply_boot_feedback_hold(int i) {
    if (i < 0 || i >= SHADOW_CHAIN_INSTANCES) return;
    if (!shadow_chain_slots[i].instance || !shadow_plugin_v2 || !shadow_plugin_v2->get_param) return;
    char buf[8];
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[i].instance,
                                          "synth:consumes_line_input", buf, sizeof(buf));
    if (len <= 0) return;
    buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
    if (atoi(buf) == 1) {
        if (shadow_plugin_v2->set_param) {
            shadow_plugin_v2->set_param(shadow_chain_slots[i].instance, "synth:bypassed", "1");
        }
        shadow_chain_slots[i].feedback_hold = 1;
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "Shadow boot: slot %d consumes line-in — bypassed pending feedback check", i);
        shadow_log(msg);
    }
}

/* ---- Per-position FX state files, restored at boot -----------------------
 *
 * Master FX and the two send buses write the SAME file shape — the JS saver is
 * one function parameterised by bus — so they are restored by one function
 * parameterised the same way. Two copies of this JSON scraping is how the
 * sends would end up restoring `state` and not `params`, or the other way
 * round, with nothing to compare against.
 *
 * `send` is -1 for Master FX, else the bus index. `what` names the chain in
 * the log lines only. */
typedef struct { int send; int pos; } fx_boot_target_t;

static int fx_boot_load(const fx_boot_target_t *t, const char *dsp_path,
                        const char *config_json) {
    return (t->send < 0)
        ? shadow_master_fx_slot_load_with_config(t->pos, dsp_path, config_json)
        : shadow_send_fx_slot_load_with_config(t->send, t->pos, dsp_path, config_json);
}

static master_fx_slot_t *fx_boot_slot(const fx_boot_target_t *t) {
    return (t->send < 0) ? &shadow_master_fx_slots[t->pos]
                         : &shadow_send_fx_slots[t->send][t->pos];
}

static void fx_boot_restore_one(const char *state_path, const fx_boot_target_t *t,
                                const char *what) {
    FILE *mf = fopen(state_path, "r");
    if (!mf) return;

    fseek(mf, 0, SEEK_END);
    long msize = ftell(mf);
    fseek(mf, 0, SEEK_SET);

    if (msize <= 10) {
        fclose(mf);
        return;
    }

    char *mjson = malloc(msize + 1);
    if (!mjson) { fclose(mf); return; }
    size_t mnread = fread(mjson, 1, msize, mf);
    mjson[mnread] = '\0';
    fclose(mf);

    /* Extract module_path */
    char dsp_path[256] = "";
    {
        char *mp = strstr(mjson, "\"module_path\":");
        if (mp) {
            mp = strchr(mp, ':');
            if (mp) {
                mp++;
                while (*mp == ' ' || *mp == '"') mp++;
                char *end = mp;
                while (*end && *end != '"') end++;
                int len = end - mp;
                if (len > 0 && len < (int)sizeof(dsp_path) - 1) {
                    strncpy(dsp_path, mp, len);
                    dsp_path[len] = '\0';
                }
            }
        }
    }

    if (!dsp_path[0]) {
        free(mjson);
        return;
    }

    /* Extract plugin_id from params */
    char config_json_buf[512] = "";
    char *params_start = strstr(mjson, "\"params\":");
    if (params_start) {
        char *pid_key = strstr(params_start, "\"plugin_id\"");
        if (pid_key) {
            char *pc = strchr(pid_key + 11, ':');
            if (pc) {
                pc++;
                while (*pc == ' ') pc++;
                if (*pc == '"') {
                    pc++;
                    char *pe = strchr(pc, '"');
                    if (pe) {
                        int plen = pe - pc;
                        if (plen > 0 && plen < 256) {
                            char pid_val[256];
                            strncpy(pid_val, pc, plen);
                            pid_val[plen] = '\0';
                            snprintf(config_json_buf, sizeof(config_json_buf),
                                     "{\"plugin_id\":\"%s\"}", pid_val);
                        }
                    }
                }
            }
        }
    }

    int load_result = fx_boot_load(t, dsp_path,
        config_json_buf[0] ? config_json_buf : NULL);
    if (load_result != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s boot: failed to load %s", what, dsp_path);
        shadow_log(msg);
        free(mjson);
        return;
    }

    master_fx_slot_t *s = fx_boot_slot(t);

    /* Restore structured or opaque-string state. The saved file can be no
     * larger than msize, so one bounded buffer covers either representation. */
    int state_restored = 0;
    if (s->api && s->instance && s->api->set_param) {
        char *state_buf = malloc((size_t)msize + 1);
        if (state_buf) {
            int state_len = master_fx_saved_state_copy(
                mjson, state_buf, (size_t)msize + 1);
            if (state_len > 0) {
                s->api->set_param(s->instance, "state", state_buf);
                state_restored = 1;
            }
            free(state_buf);
        }
    }
    if (!state_restored && params_start && s->api && s->instance && s->api->set_param) {
        /* Fall back to individual params */
        char *obj_start = strchr(params_start, '{');
        if (obj_start) {
            int depth = 1;
            char *obj_end = obj_start + 1;
            while (*obj_end && depth > 0) {
                if (*obj_end == '{') depth++;
                else if (*obj_end == '}') depth--;
                obj_end++;
            }
            char *p = obj_start + 1;
            while (p < obj_end - 1) {
                char *kstart = strchr(p, '"');
                if (!kstart || kstart >= obj_end) break;
                kstart++;
                char *kend = strchr(kstart, '"');
                if (!kend || kend >= obj_end) break;

                char param_key[128];
                int klen = kend - kstart;
                if (klen >= (int)sizeof(param_key)) { p = kend + 1; continue; }
                strncpy(param_key, kstart, klen);
                param_key[klen] = '\0';

                char *colon = strchr(kend, ':');
                if (!colon || colon >= obj_end) break;
                colon++;
                while (*colon == ' ') colon++;

                char param_val[256];
                if (*colon == '"') {
                    colon++;
                    char *vend = strchr(colon, '"');
                    if (!vend || vend >= obj_end) break;
                    int vlen = vend - colon;
                    if (vlen >= (int)sizeof(param_val)) { p = vend + 1; continue; }
                    strncpy(param_val, colon, vlen);
                    param_val[vlen] = '\0';
                    p = vend + 1;
                } else {
                    char *vend = colon;
                    while (*vend && *vend != ',' && *vend != '}' && *vend != '\n') vend++;
                    int vlen = vend - colon;
                    if (vlen >= (int)sizeof(param_val)) { p = vend; continue; }
                    strncpy(param_val, colon, vlen);
                    param_val[vlen] = '\0';
                    while (vlen > 0 && (param_val[vlen-1] == ' ' || param_val[vlen-1] == '\r')) {
                        param_val[--vlen] = '\0';
                    }
                    p = vend;
                }

                if (strcmp(param_key, "plugin_id") != 0) {
                    s->api->set_param(s->instance, param_key, param_val);
                }
            }
        }
    }

    {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s boot: loaded %s%s",
                 what, s->module_id,
                 state_restored ? " (with state)" : (params_start ? " (with params)" : ""));
        shadow_log(msg);
    }
    free(mjson);
}

/* The two return levels and the A->B amount.
 *
 * They live in their own file rather than in a position's, because they belong
 * to the BUS and not to any position in it — filing them under position 0 (the
 * way the Master FX LFO snapshot is filed under fx1) would lose them the moment
 * that position is emptied, and an empty send with a return level up is a
 * perfectly ordinary state.
 *
 * Absent file, unparseable file and absent key all leave the BSS zero standing.
 * That is the only safe reading: a level this function invented would be a
 * level nobody set, on a bus that may have a reverb in it. */
static void shadow_send_levels_restore(const char *state_dir) {
    char path[256];
    snprintf(path, sizeof(path), "%s/send_levels.json", state_dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    for (int sb = 0; sb < SEND_BUSES; sb++) {
        char key[32];
        snprintf(key, sizeof(key), "\"send%d_return\"", sb + 1);
        const char *k = strstr(buf, key);
        if (!k) continue;
        const char *c = strchr(k, ':');
        if (!c) continue;
        int v = atoi(c + 1);
        if (v < 0) v = 0;
        if (v > BUS_MIX_SEND_LEVEL_MAX) v = BUS_MIX_SEND_LEVEL_MAX;
        shadow_send_return_level[sb] = v;
    }
    {
        const char *k = strstr(buf, "\"send1_to_send2\"");
        const char *c = k ? strchr(k, ':') : NULL;
        if (c) {
            int v = atoi(c + 1);
            if (v < 0) v = 0;
            if (v > BUS_MIX_SEND_LEVEL_MAX) v = BUS_MIX_SEND_LEVEL_MAX;
            shadow_send_a_to_b = v;
        }
    }
}

int shadow_inprocess_load_chain(void) {
    if (shadow_inprocess_ready) return 0;

    shadow_dsp_handle = dlopen(SHADOW_CHAIN_DSP_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!shadow_dsp_handle) {
        fprintf(stderr, "Shadow inprocess: failed to load %s: %s\n",
                SHADOW_CHAIN_DSP_PATH, dlerror());
        return -1;
    }

    uint8_t *global_mmap = host.global_mmap_addr_ptr ? *host.global_mmap_addr_ptr : NULL;

    memset(&shadow_host_api, 0, sizeof(shadow_host_api));
    shadow_host_api.api_version = MOVE_PLUGIN_API_VERSION;
    shadow_host_api.sample_rate = MOVE_SAMPLE_RATE;
    shadow_host_api.frames_per_block = MOVE_FRAMES_PER_BLOCK;
    shadow_host_api.mapped_memory = global_mmap;
    shadow_host_api.audio_out_offset = MOVE_AUDIO_OUT_OFFSET;
    shadow_host_api.audio_in_offset = MOVE_AUDIO_IN_OFFSET;
    shadow_host_api.log = shadow_log;
    shadow_host_api.get_bpm = host.get_bpm;  /* Tempo query for LFO sync */
    shadow_host_api.get_beat_position = host.get_beat_position;  /* transport phase for LFO sync */
    shadow_host_api.midi_inject_to_move = shadow_chain_midi_inject;
    shadow_host_api.slot_recv_channel = shadow_chain_slot_recv_channel;
    /* Outbound external MIDI. Previously left NULL by the memset above, which
     * is why chain knobs could be driven from a controller but never answered
     * one. Routed to the shim's ROUTE_EXTERNAL ring — the same audio-thread-safe
     * path overtake DSPs already use. */
    shadow_host_api.midi_send_external = host.midi_send_external;

    move_plugin_init_v2_fn init_v2 = (move_plugin_init_v2_fn)dlsym(
        shadow_dsp_handle, MOVE_PLUGIN_INIT_V2_SYMBOL);
    if (!init_v2) {
        fprintf(stderr, "Shadow inprocess: %s not found\n", MOVE_PLUGIN_INIT_V2_SYMBOL);
        dlclose(shadow_dsp_handle);
        shadow_dsp_handle = NULL;
        return -1;
    }

    shadow_plugin_v2 = init_v2(&shadow_host_api);
    if (!shadow_plugin_v2 || !shadow_plugin_v2->create_instance) {
        fprintf(stderr, "Shadow inprocess: chain v2 init failed\n");
        dlclose(shadow_dsp_handle);
        shadow_dsp_handle = NULL;
        shadow_plugin_v2 = NULL;
        return -1;
    }

    /* Look up optional chain exports for Link Audio routing + same-frame FX */
    shadow_chain_set_inject_audio = (void (*)(void *, int16_t *, int))
        dlsym(shadow_dsp_handle, "chain_set_inject_audio");
    shadow_chain_set_external_fx_mode = (void (*)(void *, int))
        dlsym(shadow_dsp_handle, "chain_set_external_fx_mode");
    shadow_chain_process_fx = (void (*)(void *, int16_t *, int))
        dlsym(shadow_dsp_handle, "chain_process_fx");
    shadow_chain_fx_requires_continuous = (int (*)(void *))
        dlsym(shadow_dsp_handle, "chain_fx_requires_continuous");
    shadow_chain_synth_requires_continuous = (int (*)(void *))
        dlsym(shadow_dsp_handle, "chain_synth_requires_continuous");
    /* Optional, and NULL on any chain built before the send buses landed: the
     * shim null-checks it and the sends simply receive nothing. */
    shadow_chain_drain_sends = (void (*)(void *, int16_t *const *, int, int, int))
        dlsym(shadow_dsp_handle, "chain_drain_sends");
    shadow_chain_drain_main_send =
        (void (*)(void *, int16_t *const *, int, const int16_t *, int, int))
        dlsym(shadow_dsp_handle, "chain_drain_main_send");
    shadow_chain_take_midi_tick_wake = (int (*)(void *))
        dlsym(shadow_dsp_handle, "chain_take_midi_tick_wake");
    shadow_chain_load_stage = (int (*)(void *, const char *, const char *))
        dlsym(shadow_dsp_handle, "chain_load_stage");
    shadow_chain_load_swap_step = (int (*)(void *, int))
        dlsym(shadow_dsp_handle, "chain_load_swap_step");
    shadow_chain_load_retire = (void (*)(void))
        dlsym(shadow_dsp_handle, "chain_load_retire");
    shadow_chain_set_scene_morph = (uint32_t (*)(void *, uint8_t, uint8_t, float, uint8_t, uint8_t))
        dlsym(shadow_dsp_handle, "chain_set_scene_morph");
    shadow_chain_take_lane_edit = (int (*)(void *, uint32_t *, int *))
        dlsym(shadow_dsp_handle, "chain_take_lane_edit");
    shadow_chain_set_clip_phase =
        (void (*)(void *, int, double, double, int, int, int, const double *))
        dlsym(shadow_dsp_handle, "chain_set_clip_phase");
    shadow_chain_set_clip_pass = (void (*)(void *, long))
        dlsym(shadow_dsp_handle, "chain_set_clip_pass");

    unified_log("shim", LOG_LEVEL_INFO, "chain dlsym: inject=%p ext_fx_mode=%p process_fx=%p same_frame=%d keep_alive=%p midi_wake=%p",
            (void*)shadow_chain_set_inject_audio,
            (void*)shadow_chain_set_external_fx_mode,
            (void*)shadow_chain_process_fx,
            (shadow_chain_set_external_fx_mode && shadow_chain_process_fx) ? 1 : 0,
            (void*)shadow_chain_fx_requires_continuous,
            (void*)shadow_chain_take_midi_tick_wake);
    unified_log("shim", LOG_LEVEL_INFO, "chain dlsym: synth_keep_alive=%p",
            (void*)shadow_chain_synth_requires_continuous);
    unified_log("shim", LOG_LEVEL_INFO, "chain dlsym: scene_morph=%p",
            (void*)shadow_chain_set_scene_morph);
    unified_log("shim", LOG_LEVEL_INFO,
            "chain dlsym: clip_phase=%p clip_pass=%p",
            (void*)shadow_chain_set_clip_phase, (void*)shadow_chain_set_clip_pass);
    unified_log("shim", LOG_LEVEL_INFO, "chain dlsym: drain_sends=%p drain_main_send=%p",
            (void*)shadow_chain_drain_sends,
            (void*)shadow_chain_drain_main_send);

    /* Set pages: read persisted page on boot */
    set_page_current = set_page_read_persisted();
    {
        char msg[128];
        snprintf(msg, sizeof(msg), "SetPage: boot page = %d", set_page_current + 1);
        shadow_log(msg);
    }

    /* Don't show page toast on boot — it only makes sense when user
     * switches pages.  Showing it on boot caused ghost overlays on soft
     * reboot because shadow_ui hasn't started rendering yet. */

    /* Run batch migration for per-set state support */
    shadow_batch_migrate_sets();

    /* Determine boot state directory */
    char boot_state_dir[512];
    snprintf(boot_state_dir, sizeof(boot_state_dir), "%s", SLOT_STATE_DIR);
    {
        FILE *asf = fopen(ACTIVE_SET_PATH, "r");
        if (asf) {
            char boot_uuid[128] = "";
            if (fgets(boot_uuid, sizeof(boot_uuid), asf)) {
                char *end = boot_uuid + strlen(boot_uuid) - 1;
                while (end > boot_uuid && (*end == '\n' || *end == '\r' || *end == ' ')) *end-- = '\0';
                if (boot_uuid[0]) {
                    char set_dir[512];
                    snprintf(set_dir, sizeof(set_dir), SET_STATE_DIR "/%s", boot_uuid);
                    char test_slot[768];
                    snprintf(test_slot, sizeof(test_slot), "%s/slot_0.json", set_dir);
                    char test_cfg[768];
                    snprintf(test_cfg, sizeof(test_cfg), "%s/shadow_chain_config.json", set_dir);
                    struct stat st;
                    if (stat(test_slot, &st) == 0 || stat(test_cfg, &st) == 0) {
                        snprintf(boot_state_dir, sizeof(boot_state_dir), "%s", set_dir);
                        snprintf(sampler_current_set_uuid, sizeof(sampler_current_set_uuid),
                                 "%s", boot_uuid);
                        char boot_name[128] = "";
                        if (fgets(boot_name, sizeof(boot_name), asf)) {
                            char *ne = boot_name + strlen(boot_name) - 1;
                            while (ne > boot_name && (*ne == '\n' || *ne == '\r' || *ne == ' ')) *ne-- = '\0';
                            if (boot_name[0]) {
                                snprintf(sampler_current_set_name, sizeof(sampler_current_set_name),
                                         "%s", boot_name);
                            }
                        }
                        char m[256];
                        snprintf(m, sizeof(m), "Boot: using per-set state dir %s", set_dir);
                        shadow_log(m);
                    }
                }
            }
            fclose(asf);
        }
    }

    shadow_chain_load_config();
    if (strcmp(boot_state_dir, SLOT_STATE_DIR) != 0) {
        shadow_load_config_from_dir(boot_state_dir);
    }

    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        shadow_chain_slots[i].instance = shadow_plugin_v2->create_instance(
            SHADOW_CHAIN_MODULE_DIR, NULL);
        if (!shadow_chain_slots[i].instance) {
            continue;
        }

        /* An empty track's Send A/B, from the set's shadow_chain_config.json
         * (shadow_load_config_from_dir). Staged BEFORE the autosave load below
         * so a slot that has a patch still takes its own main_sends from it. */
        for (int sb = 0; sb < 2; sb++) {
            if (!shadow_chain_slots[i].empty_send[sb] || !shadow_plugin_v2->set_param) continue;
            char ck[24], cv[8];
            snprintf(ck, sizeof(ck), "buses:main_send%d", sb + 1);
            snprintf(cv, sizeof(cv), "%d", shadow_chain_slots[i].empty_send[sb]);
            shadow_plugin_v2->set_param(shadow_chain_slots[i].instance, ck, cv);
        }

        /* Check for autosave file */
        char autosave_path[256];
        snprintf(autosave_path, sizeof(autosave_path),
                 "%s/slot_%d.json", boot_state_dir, i);
        FILE *af = fopen(autosave_path, "r");
        if (af) {
            fseek(af, 0, SEEK_END);
            long asize = ftell(af);
            fclose(af);
            if (asize > 10) {
                shadow_plugin_v2->set_param(
                    shadow_chain_slots[i].instance, "load_file", autosave_path);
                shadow_slot_activate(&shadow_chain_slots[i]);
                shadow_chain_slots[i].patch_index = -1;
                /* Query channel settings from loaded autosave */
                shadow_slot_refresh_default_fwd(i);
                shadow_apply_patch_channels(i);
                shadow_slot_apply_boot_feedback_hold(i);
                {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "Shadow inprocess: slot %d loaded from autosave", i);
                    shadow_log(msg);
                }
                continue;
            }
            /* The file is there and says EMPTY ("{}"). That is the answer: the
             * name lookup below is for a slot with no saved state at all. An
             * empty slot is named "Untitled", so with a preset of that name on
             * disk the lookup loaded it into every empty slot. */
            shadow_slot_deactivate(&shadow_chain_slots[i]);
            continue;
        }

        /* Fall back to name-based lookup from config */
        if (strcasecmp(shadow_chain_slots[i].patch_name, "none") == 0 ||
            shadow_chain_slots[i].patch_name[0] == '\0') {
            shadow_chain_slots[i].active = 0;
            shadow_chain_slots[i].patch_index = -1;
            continue;
        }
        int idx = shadow_chain_find_patch_index(shadow_chain_slots[i].instance,
                                                shadow_chain_slots[i].patch_name);
        shadow_chain_slots[i].patch_index = idx;
        if (idx >= 0 && shadow_plugin_v2->set_param) {
            char idx_str[16];
            snprintf(idx_str, sizeof(idx_str), "%d", idx);
            shadow_plugin_v2->set_param(shadow_chain_slots[i].instance, "load_patch", idx_str);
            shadow_slot_activate(&shadow_chain_slots[i]);
            shadow_slot_load_capture(i, idx);
            shadow_slot_refresh_default_fwd(i);
            shadow_apply_patch_channels(i);
            shadow_slot_apply_boot_feedback_hold(i);
        } else {
            char msg[128];
            snprintf(msg, sizeof(msg), "Shadow inprocess: patch not found: %s",
                     shadow_chain_slots[i].patch_name);
            shadow_log(msg);
        }
    }

    /* Restore Master FX and both send buses from their per-position state
     * files. One function serves all three chains — see fx_boot_restore_one. */
    for (int mfx = 0; mfx < MASTER_FX_SLOTS; mfx++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/master_fx_%d.json", boot_state_dir, mfx);
        char what[24];
        snprintf(what, sizeof(what), "MFX[%d]", mfx);
        fx_boot_target_t t = { -1, mfx };
        fx_boot_restore_one(path, &t, what);
    }

    /* The send chains, and then the three scalars that make them audible.
     *
     * Levels LAST, deliberately: shadow_send_bus_active() is what keeps an
     * unused send out of the mix path, and it answers true on a level alone.
     * Raising a return before its chain exists would put one frame of dry
     * accumulator through the master bus. */
    for (int sb = 0; sb < SEND_BUSES; sb++) {
        for (int i = 0; i < SEND_FX_SLOTS; i++) {
            char path[256];
            snprintf(path, sizeof(path), "%s/send_fx_%d_%d.json", boot_state_dir, sb, i);
            char what[24];
            snprintf(what, sizeof(what), "Send%c[%d]", (char)('A' + sb), i);
            fx_boot_target_t t = { sb, i };
            fx_boot_restore_one(path, &t, what);
        }
    }
    shadow_send_levels_restore(boot_state_dir);


    shadow_ui_state_refresh();

    /* Pre-create directories (chown to ableton so Move's UI can see them) */
    {
        struct stat st;
        if (stat(SAMPLER_RECORDINGS_DIR, &st) != 0) {
            const char *mkdir_argv[] = { "mkdir", "-p", SAMPLER_RECORDINGS_DIR, NULL };
            if (host.run_command) host.run_command(mkdir_argv);
            const char *chown_argv[] = { "chown", "-R", "ableton:users", SAMPLER_RECORDINGS_DIR, NULL };
            if (host.run_command) host.run_command(chown_argv);
        }
        if (stat(SKIPBACK_DIR, &st) != 0) {
            const char *mkdir_argv[] = { "mkdir", "-p", SKIPBACK_DIR, NULL };
            if (host.run_command) host.run_command(mkdir_argv);
            const char *chown_argv[] = { "chown", "-R", "ableton:users", SKIPBACK_DIR, NULL };
            if (host.run_command) host.run_command(chown_argv);
        }
        if (stat(SLOT_STATE_DIR, &st) != 0) {
            const char *mkdir_argv[] = { "mkdir", "-p", SLOT_STATE_DIR, NULL };
            if (host.run_command) host.run_command(mkdir_argv);
        }
        if (stat(SET_STATE_DIR, &st) != 0) {
            const char *mkdir_argv[] = { "mkdir", "-p", SET_STATE_DIR, NULL };
            if (host.run_command) host.run_command(mkdir_argv);
        }
    }

    shadow_inprocess_ready = 1;
    if (host.startup_modwheel_countdown) {
        *host.startup_modwheel_countdown = host.startup_modwheel_reset_frames;
    }
    shadow_control_t *ctrl = host.shadow_control_ptr ? *host.shadow_control_ptr : NULL;
    if (ctrl) {
        ctrl->shadow_ready = 1;
    }
    if (host.shadow_ui_enabled && *host.shadow_ui_enabled && host.launch_shadow_ui) {
        host.launch_shadow_ui();
    }
    shadow_log("Shadow inprocess: chain loaded");
    return 0;
}

/* ============================================================================
 * UI Request Handling
 * ============================================================================ */

void shadow_inprocess_handle_ui_request(void) {
    shadow_control_t *ctrl = host.shadow_control_ptr ? *host.shadow_control_ptr : NULL;
    if (!ctrl || !shadow_plugin_v2 || !shadow_plugin_v2->set_param) return;

    uint32_t request_id = ctrl->ui_request_id;
    if (request_id == shadow_ui_request_seen) return;
    /* Not consumed while a slot load is in flight: the clear below unloads
     * modules ON the callback, and would wait on the loader's _dl_load_lock.
     * See shadow_slot_load_post. Taken next frame instead. */
    if (shadow_slot_load_busy()) return;
    shadow_ui_request_seen = request_id;

    int slot = ctrl->ui_slot;
    int patch_index = ctrl->ui_patch_index;

    {
        char dbg[128];
        snprintf(dbg, sizeof(dbg), "UI request: slot=%d patch=%d instance=%p",
                 slot, patch_index, shadow_chain_slots[slot < SHADOW_CHAIN_INSTANCES ? slot : 0].instance);
        shadow_log(dbg);
    }

    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) return;
    if (patch_index < 0) return;
    if (!shadow_chain_slots[slot].instance) {
        shadow_log("UI request: slot instance is NULL, aborting");
        return;
    }

    /* Handle "none" special value */
    if (patch_index == SHADOW_PATCH_INDEX_NONE) {
        if (shadow_chain_slots[slot].fade.gain > 0.0f) {
            /* Slot is audible — defer clear until fade-out completes */
            shadow_chain_slots[slot].fade.target = 0.0f;
            shadow_chain_slots[slot].fade.pending_clear = 1;
            shadow_chain_slots[slot].fade.pending_patch = -1;
            shadow_log("UI request: deferring clear until fade-out");
            return;
        }
        /* Already silent — immediate teardown */
        shadow_slot_clear_all_modules(shadow_chain_slots[slot].instance);
        shadow_chain_slots[slot].active = 0;
        shadow_chain_slots[slot].patch_index = -1;
        capture_clear(&shadow_chain_slots[slot].capture);
        strncpy(shadow_chain_slots[slot].patch_name, "", sizeof(shadow_chain_slots[slot].patch_name) - 1);
        shadow_chain_slots[slot].patch_name[sizeof(shadow_chain_slots[slot].patch_name) - 1] = '\0';
        shadow_ui_state_t *ui_state = host.shadow_ui_state_ptr ? *host.shadow_ui_state_ptr : NULL;
        if (ui_state && slot < SHADOW_UI_SLOTS) {
            strncpy(ui_state->slot_names[slot], "", SHADOW_UI_NAME_LEN - 1);
            ui_state->slot_names[slot][SHADOW_UI_NAME_LEN - 1] = '\0';
        }
        return;
    }

    /* If slot is currently audible, defer load until fade-out completes */
    if (shadow_chain_slots[slot].fade.gain > 0.0f) {
        shadow_chain_slots[slot].fade.target = 0.0f;
        shadow_chain_slots[slot].fade.pending_patch = patch_index;
        shadow_chain_slots[slot].fade.pending_clear = 0;
        shadow_log("UI request: deferring load until fade-out");
        return;
    }

    if (shadow_plugin_v2->get_param) {
        char buf[32];
        int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                              "patch_count", buf, sizeof(buf));
        if (len > 0) {
            buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
            int patch_count = atoi(buf);
            if (patch_count > 0 && patch_index >= patch_count) {
                return;
            }
        }
    }

    char idx_str[16];
    snprintf(idx_str, sizeof(idx_str), "%d", patch_index);
    shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance, "load_patch", idx_str);
    shadow_chain_slots[slot].patch_index = patch_index;
    shadow_slot_activate(&shadow_chain_slots[slot]);

    if (shadow_plugin_v2->get_param) {
        char key[32];
        char buf[128];
        int len = 0;
        snprintf(key, sizeof(key), "patch_name_%d", patch_index);
        len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance, key, buf, sizeof(buf));
        if (len > 0) {
            buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
            strncpy(shadow_chain_slots[slot].patch_name, buf, sizeof(shadow_chain_slots[slot].patch_name) - 1);
            shadow_chain_slots[slot].patch_name[sizeof(shadow_chain_slots[slot].patch_name) - 1] = '\0';
        }
    }

    shadow_slot_load_capture(slot, patch_index);

    shadow_apply_patch_channels(slot);

    shadow_ui_state_update_slot(slot);

    /* Slot was silent — begin fade-in */
    shadow_chain_slots[slot].fade.target = 1.0f;
}

/* ============================================================================
 * Fade Completion Handler
 * ============================================================================ */

void shadow_process_fade_completions(void) {
    if (!shadow_plugin_v2 || !shadow_plugin_v2->set_param) return;
    /* These load and unload modules ON the callback; while the slot loader
     * holds glibc's _dl_load_lock that would block here behind a SCHED_OTHER
     * thread. The pending action is kept, so it simply runs a frame later. */
    if (shadow_slot_load_busy()) return;

    for (int slot = 0; slot < SHADOW_CHAIN_INSTANCES; slot++) {
        slot_fade_t *fade = &shadow_chain_slots[slot].fade;

        /* Only act when gain has reached zero and there's a pending action */
        if (fade->gain > 0.0f) continue;
        if (!fade->pending_clear && fade->pending_patch < 0) continue;
        if (!shadow_chain_slots[slot].instance) continue;

        if (fade->pending_clear) {
            /* Deferred clear: tear down DSP modules */
            shadow_slot_clear_all_modules(shadow_chain_slots[slot].instance);
            shadow_chain_slots[slot].active = 0;
            shadow_chain_slots[slot].patch_index = -1;
            capture_clear(&shadow_chain_slots[slot].capture);
            strncpy(shadow_chain_slots[slot].patch_name, "", sizeof(shadow_chain_slots[slot].patch_name) - 1);
            shadow_chain_slots[slot].patch_name[sizeof(shadow_chain_slots[slot].patch_name) - 1] = '\0';
            shadow_ui_state_t *ui_state = host.shadow_ui_state_ptr ? *host.shadow_ui_state_ptr : NULL;
            if (ui_state && slot < SHADOW_UI_SLOTS) {
                strncpy(ui_state->slot_names[slot], "", SHADOW_UI_NAME_LEN - 1);
                ui_state->slot_names[slot][SHADOW_UI_NAME_LEN - 1] = '\0';
            }
            fade->pending_clear = 0;
            shadow_log("Fade completion: slot cleared");

        } else if (fade->pending_patch >= 0) {
            int patch_index = fade->pending_patch;
            fade->pending_patch = -1;

            /* Validate patch index */
            if (shadow_plugin_v2->get_param) {
                char buf[32];
                int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                                      "patch_count", buf, sizeof(buf));
                if (len > 0) {
                    buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
                    int patch_count = atoi(buf);
                    if (patch_count > 0 && patch_index >= patch_count) {
                        shadow_log("Fade completion: patch index out of range");
                        continue;
                    }
                }
            }

            /* Load the patch */
            char idx_str[16];
            snprintf(idx_str, sizeof(idx_str), "%d", patch_index);
            shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance, "load_patch", idx_str);
            shadow_chain_slots[slot].patch_index = patch_index;
            shadow_slot_activate(&shadow_chain_slots[slot]);

            /* Read back patch name */
            if (shadow_plugin_v2->get_param) {
                char key[32];
                char buf[128];
                int len = 0;
                snprintf(key, sizeof(key), "patch_name_%d", patch_index);
                len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance, key, buf, sizeof(buf));
                if (len > 0) {
                    buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
                    strncpy(shadow_chain_slots[slot].patch_name, buf, sizeof(shadow_chain_slots[slot].patch_name) - 1);
                    shadow_chain_slots[slot].patch_name[sizeof(shadow_chain_slots[slot].patch_name) - 1] = '\0';
                }
            }

            shadow_slot_load_capture(slot, patch_index);

            shadow_apply_patch_channels(slot);

            shadow_ui_state_update_slot(slot);

            /* Begin fade-in */
            fade->target = 1.0f;

            {
                char dbg[128];
                snprintf(dbg, sizeof(dbg), "Fade completion: slot %d loaded patch %d, fading in", slot, patch_index);
                shadow_log(dbg);
            }
        }
    }
}

/* ============================================================================
 * Param Handling
 * ============================================================================ */

/*
 * AN EMPTY SLOT'S SENDS. A slot's Send A/B levels live in its module chain,
 * so a slot with no module had nowhere to keep one -- and its Move track (under
 * Move->Schwung) reached neither send bus. The shim keeps two levels for it:
 * `buses:main_send<N>` lands here while the slot has no chain instance (and in
 * the chain otherwise), `slot:empty_send<N>` is the save/restore spelling.
 *
 * EVERY SLOT HAS AN INSTANCE once the chain is up (boot creates all of them),
 * and an instance is what the mix drains, so the live level is the chain's.
 * `slot:empty_send<N>` therefore reads and writes THROUGH to the instance when
 * there is one. Kept as a plain mirror it saved 0 forever -- the UI writes
 * `buses:main_send<N>` straight to the chain -- and a restore wrote a value
 * nobody drains: an empty track's Send A/B came back at 0 on every re-entry.
 * Returns the send index 0/1, or -1.
 */
static int empty_send_index(int slot, const char *key) {
    if (strcmp(key, "slot:empty_send1") == 0) return 0;
    if (strcmp(key, "slot:empty_send2") == 0) return 1;
    if (!shadow_chain_slots[slot].instance) {
        if (strcmp(key, "buses:main_send1") == 0) return 0;
        if (strcmp(key, "buses:main_send2") == 0) return 1;
    }
    return -1;
}

int shadow_handle_slot_param_set(int slot, const char *key, const char *value) {
    {
        const int es = empty_send_index(slot, key);
        if (es >= 0) {
            int v = atoi(value);
            if (v < 0) v = 0;
            if (v > 127) v = 127;
            shadow_chain_slots[slot].empty_send[es] = (uint8_t)v;
            if (shadow_chain_slots[slot].instance && shadow_plugin_v2 &&
                shadow_plugin_v2->set_param) {
                char ck[24], cv[8];
                snprintf(ck, sizeof(ck), "buses:main_send%d", es + 1);
                snprintf(cv, sizeof(cv), "%d", v);
                shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance, ck, cv);
            }
            return 1;
        }
    }
    if (strcmp(key, "slot:pan") == 0 || strcmp(key, "slot:volume") == 0) {
        /* Armed, a level or pan turn is a scene LOCK, not a change. */
        char t[8];
        snprintf(t, sizeof(t), "slot%d", slot + 1);
        if (shadow_scene_host_edit_write(t, key + 5, value)) return 1;
        shadow_scene_host_note_write(t, key + 5, value);   /* a live turn: anchor it */
    }
    if (strcmp(key, "slot:pan") == 0) {
        float p = (float)atof(value);
        if (!(p >= -1.0f)) p = -1.0f;
        if (p > 1.0f) p = 1.0f;
        shadow_chain_slots[slot].pan = p;
        return 1;
    }
    if (strcmp(key, "slot:volume") == 0) {
        float vol = atof(value);
        if (vol < 0.0f) vol = 0.0f;
        if (vol > 4.0f) vol = 4.0f;
        shadow_chain_slots[slot].volume = vol;
        shadow_ui_state_update_slot(slot);
        return 1;
    }
    if (strcmp(key, "slot:muted") == 0) {
        shadow_apply_mute(slot, atoi(value));
        return 1;
    }
    if (strcmp(key, "set_aligned") == 0) {
        /* shadow_ui finished its SET_CHANGED switch to the generation it
         * names (slot index ignored). */
        shadow_set_pages_ack_aligned((uint32_t)strtoul(value ? value : "0", NULL, 10));
        return 1;
    }
    if (strcmp(key, "slot:move_mix") == 0) {
        /* All four slots at once, from Move's Song.abl on a set change (the
         * slot index is ignored). Pure assignment -- the UI did the file read.
         * With the live model the mixer was already taken from Move itself at
         * the set-load edge, and a file that is only the last SAVE must not
         * override it. */
        if (move_model_sync_active()) return 1;
        int muted[4], soloed[4];
        if (!shadow_parse_mix_state(value, muted, soloed)) {
            shadow_log("slot:move_mix: malformed value, ignored");
            return 1;   /* consumed: never forward a slot key to the plugin */
        }
        shadow_apply_mix_state(muted, soloed);
        return 1;
    }
    if (strcmp(key, "slot:move_outside_solo") == 0) {
        /* 1 if Song.abl has a track 5-8 soloed. Sent beside slot:move_mix on
         * a set change, and 0 when the file gives no answer. The live model
         * owns it while running (move_model_sync_apply_pending). */
        if (move_model_sync_active()) return 1;
        shadow_song_outside_solo = (value && atoi(value)) ? 1 : 0;
        return 1;
    }
    if (strcmp(key, "slot:feedback_hold") == 0) {
        /* JS clears the boot feedback guard once jack state is safe. Pure flag
         * write — the caller separately sets slot:muted to unmute (confirmed) or
         * leaves it muted (declined). Keeps the two decisions decoupled. */
        shadow_chain_slots[slot].feedback_hold = atoi(value) ? 1 : 0;
        return 1;
    }
    if (strcmp(key, "slot:soloed") == 0) {
        /* ADDITIVE: soloing a slot leaves the others soloed, and un-soloing one
         * keeps the rest -- several tracks can be soloed together (the E16
         * Mixer, Slot Settings). Move's own Shift+Mute+Track combo stays
         * exclusive (shadow_toggle_solo), because it solos Move's track too. */
        shadow_chain_slots[slot].soloed = atoi(value) ? 1 : 0;
        int n = 0;
        for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
            if (shadow_chain_slots[i].soloed) n++;
        shadow_solo_count = n;
        for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
            shadow_ui_state_update_slot(i);
        return 1;
    }
    if (strcmp(key, "slot:forward_channel") == 0) {
        int ch = atoi(value);
        if (ch < -2) ch = -2;
        if (ch > 15) ch = 15;
        shadow_chain_slots[slot].forward_channel = ch;
        shadow_ui_state_update_slot(slot);
        return 1;
    }
    if (strcmp(key, "slot:receive_channel") == 0) {
        int ch = atoi(value);
        if (ch == 0) {
            shadow_chain_slots[slot].channel = -1;
            shadow_ui_state_update_slot(slot);
        } else if (ch >= 1 && ch <= 16) {
            shadow_chain_slots[slot].channel = ch - 1;
            shadow_ui_state_update_slot(slot);
        }
        return 1;
    }
    if (strcmp(key, "slot:transpose") == 0) {
        int t = atoi(value);
        if (t < -12) t = -12;
        if (t > 12) t = 12;
        shadow_chain_slots[slot].transpose = t;
        shadow_ui_state_update_slot(slot);
        return 1;
    }
    return 0;
}

int shadow_handle_slot_param_get(int slot, const char *key, char *buf, int buf_len) {
    {
        const int es = empty_send_index(slot, key);
        if (es >= 0) {
            if (shadow_chain_slots[slot].instance && shadow_plugin_v2 &&
                shadow_plugin_v2->get_param) {
                char ck[24], cv[16];
                snprintf(ck, sizeof(ck), "buses:main_send%d", es + 1);
                int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                                      ck, cv, sizeof(cv));
                if (len > 0) {
                    cv[len < (int)sizeof(cv) ? len : (int)sizeof(cv) - 1] = '\0';
                    return snprintf(buf, buf_len, "%d", atoi(cv));
                }
            }
            return snprintf(buf, buf_len, "%d", shadow_chain_slots[slot].empty_send[es]);
        }
    }
    if (strcmp(key, "slot:volume") == 0 || strcmp(key, "slot:pan") == 0) {
        char t[8];
        snprintf(t, sizeof(t), "slot%d", slot + 1);
        int n = shadow_scene_host_read(t, key + 5, buf, buf_len);
        if (n >= 0) return n;
    }
    if (!strncmp(key, "slot:volume:", 12) || !strncmp(key, "slot:pan:", 9)) {
        char t[8];
        snprintf(t, sizeof(t), "slot%d", slot + 1);
        int n = scene_host_view(t, key + 5, buf, buf_len);
        if (n >= 0) return n;
    }
    if (strcmp(key, "slot:volume") == 0) {
        /* Four places, not two: a surface stepping the level in dB (the E16
         * Mixer) re-reads it, and two decimals put -30 dB half a dB off. */
        return snprintf(buf, buf_len, "%.4f", shadow_chain_slots[slot].volume);
    }
    if (strcmp(key, "slot:pan") == 0) {
        return snprintf(buf, buf_len, "%.3f", shadow_chain_slots[slot].pan);
    }
    if (strcmp(key, "slot:muted") == 0) {
        return snprintf(buf, buf_len, "%d", shadow_chain_slots[slot].muted);
    }
    if (strcmp(key, "slot:feedback_hold") == 0) {
        return snprintf(buf, buf_len, "%d", shadow_chain_slots[slot].feedback_hold);
    }
    if (strcmp(key, "slot:soloed") == 0) {
        return snprintf(buf, buf_len, "%d", shadow_chain_slots[slot].soloed);
    }
    if (strcmp(key, "slot:forward_channel") == 0) {
        return snprintf(buf, buf_len, "%d", shadow_chain_slots[slot].forward_channel);
    }
    if (strcmp(key, "slot:receive_channel") == 0) {
        int ch = shadow_chain_slots[slot].channel;
        return snprintf(buf, buf_len, "%d", (ch < 0) ? 0 : ch + 1);
    }
    if (strcmp(key, "slot:transpose") == 0) {
        return snprintf(buf, buf_len, "%d", shadow_chain_slots[slot].transpose);
    }
    if (strcmp(key, "active_set") == 0) {
        /* "uuid\nname\ngen": the UI writes active_set.txt from the first two
         * and acks `set_aligned` with the third -- read together, so the
         * generation it acks is the one belonging to the name it switched to. */
        return snprintf(buf, buf_len, "%s\n%s\n%u",
                        sampler_current_set_uuid, sampler_current_set_name,
                        shadow_set_pages_published_gen());
    }
    return -1;
}

/* Direct set_param without touching shadow_param_t shared memory.
 * Called from web UI ring buffer drain — safe to call alongside JS requests.
 * Handles slot-level params (slot:volume, etc.) and plugin params (synth:cutoff). */
/* Forward decl — defined later in this file; needed by the master_fx branch
 * of shadow_direct_set_param below. */
static void mfx_lfo_update_base_from_set_param(int slot_idx,
                                               const char *key,
                                               const char *value);

/* A STEP P-LOCK BECOMES A PHASE HERE, AND ONLY HERE.
 *
 * "<target> <param> <step> <value>" in; "<target> <param> <phase> <value>"
 * out, for the chain's `lanes:plock`. The gesture knows a STEP BUTTON and the
 * chain understands only a PHASE, and the facts that bridge them live on this
 * side: the step editor's page origin, the step grid and the clip's length,
 * all read from Move's live model (shadow_lanes_step_phase). So the
 * arithmetic happens once -- neither the UI nor the chain
 * carries a copy. This feature has already paid twice for computing one fact
 * in two places.
 *
 * CALLED FROM BOTH PARAM PATHS. `shadow_direct_set_param` serves the web UI's
 * ring buffer; the SHM handler serves the shadow UI and the test daemon. The
 * first version of this lived in the direct path only, so the key the actual
 * gesture would use fell through to the chain -- which does not serve
 * `plock_step` -- and was silently dropped. Measured: no log line at all,
 * because the branch was never reached.
 *
 * Refusals are LOGGED with the reason, because a gesture that does nothing is
 * indistinguishable from one that worked until the loop comes round.
 *
 * Returns 1 with `out` filled, else 0. */
/* WHY THE LAST P-LOCK WAS REFUSED, per slot, readable as `lanes:plock_reason`.
 *
 * The refusal is SILENT BY CONSTRUCTION and the comment at the call site said
 * "with the reason logged", which was not true and could not be: this runs on
 * the SPI callback, where shadow_log() is a no-op. So a p-lock that did
 * nothing offered exactly one bit -- `lanes:plocked` staying 0 -- and five
 * different causes produce that bit. It cost a session: a p-lock refused for
 * NO_BAR on every single-bar clip was indistinguishable, from outside, from
 * one refused for MULTI_PAGE, and the first defect hid the second.
 *
 * Same argument as the always-on `param-slow` line naming its KEY rather than
 * reporting that something was slow. Zero is STEP_PLOCK_OK, so a slot that has
 * never refused reads 0 -- which is also what a success leaves, deliberately:
 * the question this answers is "why did the one I just did not take", and a
 * stale reason surviving a success is how that gets answered wrongly. */
static int g_plock_last_reason[SHADOW_CHAIN_INSTANCES];
/* The lock map's pending query, per slot. See lanes:step_locks_query. */
static char g_step_locks_query[SHADOW_CHAIN_INSTANCES][544];
/* Must equal LANE_MIN_POINT_BEATS (lane_store.h): "a point ON this step" has
 * to mean the same thing to the map as it does to the write that made it. */
#define STEP_LOCKS_POINT_WINDOW 0.01

const char *shadow_lanes_plock_reason_name(int rc) {
    switch (rc) {
        case STEP_PLOCK_OK:           return "ok";
        case STEP_PLOCK_NO_BAR:       return "no_bar";
        case STEP_PLOCK_NO_GRID:      return "no_grid";
        case STEP_PLOCK_BAD_INDEX:    return "bad_index";
        case STEP_PLOCK_MULTI_PAGE:   return "multi_page";
        case STEP_PLOCK_OUTSIDE_CLIP: return "outside_clip";
        case STEP_PLOCK_NO_CLIP:      return "no_clip";
        case STEP_PLOCK_NO_MODEL:     return "no_model";
        default:                      return "unknown";
    }
}

/* WHERE IN THE CLIP IS A HELD STEP BUTTON, in quarters.
 *
 * Lifted whole out of the p-lock translate so that the WRITE and the READ
 * cannot disagree about what step 5 means. Everything it needs is host-side
 * and nowhere else: the page origin (the clip's step-editor scroll), the grid
 * and the clip's length, all from the live model. Returns a STEP_PLOCK_* code and writes *out_phase on OK.
 *
 * It exists because holding a step now asks a second question -- "what value
 * is locked here" -- and answering that from a second copy of this
 * arithmetic is how this feature has already been bitten twice. */
static int shadow_lanes_step_phase(uint8_t slot, int step, double *out_phase,
                                   double *out_clip_len, double *out_step_len)
{
    /* A HELD STEP'S CLIP TIME, from the live model: the page's left edge
     * (the clip's own step-editor scroll) plus the button, at the song's step
     * grid. The strip decode, the bar/page arithmetic and the file's aged
     * scroll it replaces each failed somewhere -- a one-bar clip draws no
     * thickening, a new clip is in no file, 11/8 has no whole bar per page.
     *
     * The clip is the one Move's step editor shows: the track's PlayingState
     * clip (the selected one while stopped). The button stays a BUTTON read --
     * it is the user's finger, not an inference. */
    if (!out_phase) return STEP_PLOCK_BAD_INDEX;
    *out_phase = NAN;
    static move_model_t m;
    move_model_get(&m);                     /* torn: the last good snapshot */
    if (!m.valid || !move_model_sync_active()) return STEP_PLOCK_NO_MODEL;
    if (slot >= SHADOW_CHAIN_INSTANCES) return STEP_PLOCK_NO_CLIP;
    const mm_track_t *T = &m.track[slot];
    const int cs = (T->mode == 1) ? T->playing_slot : -1;
    if (cs < 0 || cs >= MM_SLOTS || !T->slot[cs].exists) return STEP_PLOCK_NO_CLIP;
    const mm_clip_t *c = &T->slot[cs];
    if (!(m.step_beats > 0.0)) return STEP_PLOCK_NO_GRID;
    if (!(c->scroll >= 0.0)) return STEP_PLOCK_NO_BAR;          /* not a MIDI clip */
    const double clip_len = c->loop_on ? c->loop_end : c->region_end;
    double phase = 0.0;
    const int rc = step_plock_phase_from_scroll(c->scroll, step, m.step_beats,
                                                m.step_triplet, clip_len, &phase);
    if (out_clip_len) *out_clip_len = clip_len;
    if (out_step_len) *out_step_len = m.step_beats;
    if (rc == STEP_PLOCK_OK) *out_phase = phase;
    else if (slot < SHADOW_CHAIN_INSTANCES) {
        char msg[128];
        snprintf(msg, sizeof(msg), "lanes: step %d has no phase (reason %d, scroll %.3f grid %.4f%s len %.3f)",
                 step, rc, c->scroll, m.step_beats, m.step_triplet ? "t" : "", clip_len);
        shadow_log(msg);
    }
    return rc;
}

void shim_step_mark_used(int step);
__attribute__((weak)) void shim_step_mark_used(int step) { (void)step; }

/* WHICH KEY SPENT THE PRESS. "I tap a step and no note appears" was traced to
 * presses being marked used by a p-lock, which only asks whether a component
 * write arrived while a step was held -- it never recorded WHICH. Without the
 * key, "a write landed" and "the write I expected landed" are the same line.
 * Weak for the same reason as the mark itself. */
void shim_step_note_plock_key(const char *key);
__attribute__((weak)) void shim_step_note_plock_key(const char *key) { (void)key; }

/* Moved ABOVE the translate that uses it, rather than forward-declared: a
 * declaration matching `^static int shadow_component_param_split` is a
 * SECOND hit for the awk range tests/host/test_plock_from_write.sh lifts
 * this function with, and the range then ran to the wrong closing brace. */
static int shadow_component_param_split(const char *key)
{
    if (!key) return 0;
    const char *c = strchr(key, ':');
    if (!c || c == key) return 0;
    size_t n = (size_t)(c - key);
    if (n == 5 && strncmp(key, "synth", 5) == 0) return (int)n;
    if (n > 2 && strncmp(key, "fx", 2) == 0) {
        for (size_t i = 2; i < n; i++) if (key[i] < '0' || key[i] > '9') return 0;
        return (int)n;
    }
    if (n > 7 && strncmp(key, "midi_fx", 7) == 0) {
        for (size_t i = 7; i < n; i++) if (key[i] < '0' || key[i] > '9') return 0;
        return (int)n;
    }
    return 0;
}

static int shadow_lanes_plock_step_translate(uint8_t slot, const char *value,
                                             char *out, int out_len) {
    char target[16] = {0}, param[32] = {0};
    int step = -1, consumed = 0;
    if (!value || !out || out_len <= 0 ||
        sscanf(value, "%15s %31s %d %n", target, param, &step, &consumed) < 3 ||
        consumed <= 0 || !value[consumed]) {
        shadow_log("lanes: plock_step needs \"<target> <param> <step> <value>\"");
        /* Never reached step_plock_phase, so it has no code of its own; it is
         * still a refusal the caller is owed a name for. */
        if (slot < SHADOW_CHAIN_INSTANCES) g_plock_last_reason[slot] = -1;
        return 0;
    }
    /* AND THE TARGET MUST BE A COMPONENT. The backstop to the UI's own gate,
     * here because the cost of the UI being wrong is the user's step buttons:
     * this translate marks the press SPENT, so a `lanes:step_locks_query`
     * arriving as a p-lock took the note toggle away with nothing on screen to
     * explain it. Same rule as shadow_component_param_split -- reused rather
     * than restated, since a second copy is what let the UI disagree. */
    {
        char probe[64];
        int pn = snprintf(probe, sizeof(probe), "%s:x", target);
        if (pn <= 0 || (size_t)pn >= sizeof(probe) ||
            shadow_component_param_split(probe) <= 0) {
            shadow_log("lanes: plock_step target is not a chain component");
            if (slot < SHADOW_CHAIN_INSTANCES) g_plock_last_reason[slot] = -1;
            return 0;
        }
    }
    double phase = 0.0, step_len = 0.0;
    int rc = shadow_lanes_step_phase(slot, step, &phase, NULL, &step_len);
    if (slot < SHADOW_CHAIN_INSTANCES) g_plock_last_reason[slot] = rc;
    if (rc != STEP_PLOCK_OK) return 0;
    /* THE PRESS IS SPENT, and it is marked HERE because this is the one place
     * every p-lock passes through: the write-time gesture, the host's
     * param-pages io writing `lanes:plock_step`, and the test bus all arrive
     * at this translate. Marking it at the write-time site alone left the
     * other two replaying the press to Move as a tap -- measured on hardware,
     * a fast lock through `plock_step` still took the clip from 34 notes to
     * 35, which is the defect this was supposed to fix, surviving in the paths
     * the fix did not cover. */
    /* AND IT NAMES ITSELF. A press marked used by THIS path with no write-time
     * key was what separated "a p-lock spent the press" from "something else
     * did" -- see shim_step_note_plock_key. The value carries target, param
     * and step, which is what says whether the lock belonged to this press. */
    shim_step_note_plock_key(value);
    shim_step_mark_used(step);
    /* THE SPAN RIDES WITH THE PHASE. A p-lock is an edit to ONE STEP: it ends
     * where the step ends and the parameter goes back to whatever is
     * underneath -- the recorded curve, or the knob. Without it a single lock
     * stood for the rest of the loop AND backwards over everything before it,
     * so one lock at step 4 was the whole bar. */
    snprintf(out, (size_t)out_len, "%s %s %.17g %.17g %s", target, param, phase,
             step_len > 0.0 ? step_len : 0.0, value + consumed);
    return 1;
}

/* Defined in schwung_shim.c; see its comment for the two guards it owns.
 *
 * WEAK, so the tests/host units that compile this file WITHOUT the shim still
 * link -- there are several, and they exist to exercise chain management, not
 * the gesture. The shim's definition is strong and wins wherever both are
 * present, so the device never sees this one. A test that wants the gesture
 * supplies its own. */
int shim_plock_held_step(void);
__attribute__((weak)) int shim_plock_held_step(void) { return -1; }

/* IS THIS A CHAIN COMPONENT'S PARAMETER, and if so where does it split?
 *
 * `synth:cutoff`, `fx3:mix`, `midi_fx1:rate` -- the three addresses a lane can
 * name as its target. Returns the offset of the ':' or 0. Deliberately NOT a
 * general "has a colon" test: `lanes:`, `slot:`, `buses:` and the rest share
 * that shape and are not parameters of anything. */

/* THE READ HALF OF THE P-LOCK GESTURE: what does the lane hold on the step
 * currently under the user's finger?
 *
 * `key` is `<target>:<param>:held` and `split` is the offset of the FIRST
 * colon, so the target and param are carved out of it exactly as the write
 * path does. Writes "" or "<value> <exact>" into `out` and returns its length,
 * or -1 for "this is not a key I serve" so the caller falls through to the
 * plugin.
 *
 * EVERY "NO" IS THE EMPTY STRING, deliberately and at every step: no step
 * held, more than one, a step the strip cannot place, no lane on that
 * parameter, or a lane with nothing to say at that phase. Not one of those is
 * the value 0.0, and a UI that turned any of them into a number would show an
 * unautomated knob someone else's value the moment a step went down.
 *
 * The phase comes from shadow_lanes_step_phase -- the same function the WRITE
 * uses -- so the value you see on a held step is by construction the one a
 * turn would replace. */
static int shadow_lanes_held_value(uint8_t slot, const char *key, int held_at,
                                   char *out, int out_len)
{
    if (!key || !out || out_len <= 0 || held_at <= 0) return -1;
    int split = shadow_component_param_split(key);
    if (split <= 0 || split >= held_at) return -1;
    if (slot >= SHADOW_CHAIN_INSTANCES) return -1;
    if (!shadow_plugin_v2 || !shadow_plugin_v2->set_param ||
        !shadow_plugin_v2->get_param) return -1;
    if (!shadow_chain_slots[slot].active || !shadow_chain_slots[slot].instance)
        return -1;

    out[0] = '\0';
    int step = shim_plock_held_step();
    if (step < 0) return 0;
    double phase = 0.0, clip_len = 0.0;
    if (shadow_lanes_step_phase(slot, step, &phase, &clip_len, NULL) != STEP_PLOCK_OK)
        return 0;

    /* A GET cannot carry three arguments, so the question is a SET and the
     * answer is read back -- see the `probe` verb in chain_lanes.c. */
    static char q[SHADOW_PARAM_KEY_LEN + 64];
    /* THE WINDOW GOES WITH THE QUESTION. The chain's own live geometry is
     * zero-length whenever the transport is stopped, and lane_eval answers
     * nothing for a zero window -- so without this every p-lock on a stopped
     * clip read as "nothing locked here", which is precisely the state this
     * gesture is used in. [0, clip_len) rather than the loop window, because
     * Move's strip shows bars outside the loop and a value stored on a step
     * you can SEE should be shown on it. */
    int n = snprintf(q, sizeof(q), "%.*s %.*s %.17g 0 %.17g",
                     split, key,
                     held_at - split - 1, key + split + 1, phase,
                     clip_len > 0.0 ? clip_len : 0.0);
    if (n <= 0 || (size_t)n >= sizeof(q)) return 0;
    shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance,
                                "lanes:probe", q);
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                          "lanes:probe", out, out_len);
    if (len < 0) { out[0] = '\0'; return 0; }
    if (len >= out_len) len = out_len - 1;
    out[len] = '\0';
    return len;
}

/* WHICH OF THE SIXTEEN VISIBLE STEPS CARRY A LOCK -- the lock map.
 *
 * A lock is invisible until you hold its step, so finding one you made
 * earlier meant holding all sixteen and watching for an inverted band, on a
 * page that might not even be the page it lives on. This answers it in one
 * read, as two 16-bit masks:
 *
 *   union   any lane of this clip has a point on that step
 *   page    one of the parameters the UI named has a point on that step
 *
 * The second is what separates "there is a lock here" from "there is a lock
 * here I can edit from where I am standing", which is the half that is
 * missing entirely today.
 *
 * IT WALKS STEPS, NOT PHASES. Every step's phase comes from
 * shadow_lanes_step_phase -- the same function the write and the `:held` read
 * use -- so the map cannot disagree with them about which step is which. The
 * alternative, inverting the grid arithmetic to turn a phase back into a step,
 * is a second implementation of the one thing this feature has been bitten by
 * duplicating.
 *
 * A step with no phase (outside the clip, a bar the strip cannot name) simply
 * contributes no bit: absent, rather than guessed.
 *
 * Cost is one chain get_param for the phases plus 16 phase computations, none
 * of which touch the param channel. Called on a gesture, not per frame. */
static int shadow_lanes_step_locks(uint8_t slot, const char *query,
                                   char *out, int out_len)
{
    if (!out || out_len <= 0) return -1;
    out[0] = '\0';
    if (slot >= SHADOW_CHAIN_INSTANCES) return -1;
    if (!shadow_plugin_v2 || !shadow_plugin_v2->get_param) return -1;
    if (!shadow_chain_slots[slot].active || !shadow_chain_slots[slot].instance) return -1;

    /* "<target> <k1,k2,...>" -- the page's keys, so the second mask can be
     * about what is under the user's hands. An empty query still answers the
     * union, which is the useful half on its own. */
    char qtarget[16] = {0}, qkeys[512] = {0};
    if (query) sscanf(query, "%15s %511s", qtarget, qkeys);

    static char phases[SHADOW_PARAM_VALUE_LEN];
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                          "lanes:phases", phases, sizeof(phases));
    if (len < 0) return -1;                      /* the read did not serve */
    if (len >= (int)sizeof(phases)) len = (int)sizeof(phases) - 1;
    phases[len] = '\0';

    /* The sixteen step phases, once. */
    double step_phase[16];
    int step_ok[16];
    for (int i = 0; i < 16; i++) {
        double ph = 0.0;
        step_ok[i] = (shadow_lanes_step_phase(slot, i, &ph, NULL, NULL) == STEP_PLOCK_OK);
        step_phase[i] = ph;
    }

    unsigned uni = 0, pag = 0;
    const char *line = phases;
    while (*line) {
        const char *eol = strchr(line, '\n');
        if (!eol) eol = line + strlen(line);
        char ltarget[16] = {0}, lparam[32] = {0};
        int consumed = 0;
        if (sscanf(line, "%15s %31s %n", ltarget, lparam, &consumed) == 2 && consumed > 0) {
            /* Is this lane's parameter one the UI named? Compared as a whole
             * token between commas, so `cut` cannot match `cutoff`. */
            int on_page = 0;
            if (qkeys[0] && strcmp(ltarget, qtarget) == 0) {
                const char *p = qkeys;
                const size_t n = strlen(lparam);
                while (*p) {
                    const char *c = strchr(p, ',');
                    size_t seg = c ? (size_t)(c - p) : strlen(p);
                    if (seg == n && strncmp(p, lparam, n) == 0) { on_page = 1; break; }
                    if (!c) break;
                    p = c + 1;
                }
            }
            const char *cur = line + consumed;
            while (cur < eol) {
                char *end = NULL;
                double ph = strtod(cur, &end);
                if (end == cur) break;
                for (int i = 0; i < 16; i++) {
                    if (!step_ok[i]) continue;
                    double d = ph - step_phase[i];
                    if (d < 0) d = -d;
                    /* The same window the chain replaces a point in, named
                     * here rather than included: shadow_chain_mgmt.c does not
                     * otherwise know the lane store, and pulling its header in
                     * for one constant would drag the whole type in with it.
                     * Pinned against the real one by tests/host. */
                    if (d < STEP_LOCKS_POINT_WINDOW) {
                        uni |= (1u << i);
                        if (on_page) pag |= (1u << i);
                        break;
                    }
                }
                cur = end;
            }
        }
        if (!*eol) break;
        line = eol + 1;
    }
    return snprintf(out, (size_t)out_len, "%u %u", uni, pag);
}

/* SAY THAT ONE LANDED, so the UI can draw a mark.
 *
 * The gesture had no confirmation on any screen. It is silent by nature -- a
 * p-lock changes nothing you can hear until the loop comes round to that step
 * -- so "did that work?" had no answer, and eight correct p-locks on hardware
 * were reported as the feature not working. That is a worse failure than a
 * refusal, because a refusal at least has `lanes:plock_reason`.
 *
 * ASKED OF THE CHAIN, not assumed from "we forwarded it": the write can still
 * be refused for a parameter the module does not declare or a full store, and
 * a mark drawn for a p-lock that did not land is how a user learns to
 * distrust the mark. `lanes:plocked` is the chain's own answer to exactly
 * this question.
 *
 * The counter is never reset here. The UI compares it for INEQUALITY and owns
 * the mark's lifetime; clearing it from this side would be the writer
 * deciding how long the reader gets to look. */
static void shadow_lanes_plock_confirm(uint8_t slot)
{
    if (slot >= SHADOW_CHAIN_INSTANCES) return;
    if (!shadow_plugin_v2 || !shadow_plugin_v2->get_param) return;
    if (!shadow_chain_slots[slot].instance) return;
    char landed[8] = {0};
    int n = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                        "lanes:plocked", landed, sizeof(landed));
    if (n <= 0 || landed[0] != '1') return;
    shadow_control_t *ctrl = host.shadow_control_ptr ? *host.shadow_control_ptr : NULL;
    if (ctrl) ctrl->plock_seq++;
}

/* WHICH SLOTS ARE BEING DRIVEN BY A LANE, into the SHM lamp the UI reads.
 *
 * Polled rather than pushed because `driving` is a per-block property of the
 * chain's own lanes and nothing edges it: a lane stops driving by simply not
 * being asked again, so there is no event to publish from. The poll is bounded
 * (LANE_MAX per slot, a flag test each) and runs at LANES_DRIVING_PUBLISH_FRAMES,
 * not per frame -- it lights a lamp.
 *
 * Answers ZERO for a slot whose read fails, deliberately: the lamp must go out
 * when we cannot say, never latch on. That is the opposite of the tri-state
 * rule for a CONTRACT read -- a contract we cannot read must not produce a
 * plan, while a lamp we cannot read must not keep claiming something is
 * happening. */
void shadow_lanes_publish_driving(void)
{
    shadow_control_t *ctrl = host.shadow_control_ptr ? *host.shadow_control_ptr : NULL;
    if (!ctrl) return;
    uint8_t mask = 0;
    if (shadow_plugin_v2 && shadow_plugin_v2->get_param) {
        for (int slot = 0; slot < SHADOW_CHAIN_INSTANCES && slot < 8; slot++) {
            if (!shadow_chain_slots[slot].active ||
                !shadow_chain_slots[slot].instance) continue;
            char n[8] = {0};
            int rn = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                                 "lanes:driving", n, sizeof(n));
            if (rn > 0 && n[0] && n[0] != '0') mask |= (uint8_t)(1u << slot);
        }
    }
    ctrl->lanes_driving_mask = mask;

    /* AND WHILE WE ARE HERE, THE DIAGNOSTIC TRACE -- see lane_trace.h for why
     * it is sampled in-process instead of polled over the param channel. This
     * is the one place that already holds a slot's instance on the callback
     * and already calls its get_param, so the trace costs one more bounded
     * getter call per armed sample and no new walk.
     *
     * Armed by the worker (lane_trace_armed), never by an access() here: the
     * callback does no file I/O. Silent and free when disarmed. */
    if (lane_trace_armed() && shadow_plugin_v2 && shadow_plugin_v2->get_param &&
        lane_trace_should_sample(ctrl->shim_counter)) {
        for (int slot = 0; slot < SHADOW_CHAIN_INSTANCES && slot < 8; slot++) {
            if (!shadow_chain_slots[slot].active ||
                !shadow_chain_slots[slot].instance) continue;
            char line[LANE_TRACE_LINE_MAX];
            line[0] = '\0';
            int rn = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                                 "lanes:diag", line, sizeof(line));
            if (rn <= 0) continue;
            /* A getter answers snprintf-style, so `rn` can exceed the buffer.
             * The buffer is already terminated either way; trusting `rn` is
             * how a length becomes an over-read. */
            line[sizeof(line) - 1] = '\0';
            /* A slot with no lanes answers a head and nothing else. Recording
             * those is 2.4 MB a minute of "nothing happened" across four
             * slots, which buries the take. A lane appears in the answer the
             * moment it is created, so nothing is missed by skipping them. */
            if (!strchr(line, '\n')) continue;
            lane_trace_push(lane_trace_ring(), ctrl->shim_counter,
                            (uint32_t)slot, line);
        }
    }
}

/* A COMPONENT WRITE MADE WHILE A STEP IS HELD IS A P-LOCK.
 *
 * Decided here rather than in the UI because every UI's writes pass through
 * here, and a module drawing its own screen from `ui_chain.js` has no host io
 * to hook -- which is why 9W9 could record automation but never p-lock.
 *
 * The live write still happens: a p-lock sets the value AND stores it, exactly
 * as turning the knob without a step held would sound. This only ADDS the
 * breakpoint.
 *
 * `shim_plock_held_step()` owns both guards (exactly one step, shadow display
 * up); see its comment. */
static int shadow_lanes_plock_from_write(uint8_t slot, const char *key,
                                         const char *value)
{
    if (!key || !value) return 0;
    int step = shim_plock_held_step();
    if (step < 0) return 0;
    int split = shadow_component_param_split(key);
    if (split <= 0) return 0;
    if (slot >= SHADOW_CHAIN_INSTANCES) return 0;
    if (!shadow_chain_slots[slot].active || !shadow_chain_slots[slot].instance)
        return 0;
    if (!shadow_plugin_v2 || !shadow_plugin_v2->set_param) return 0;

    /* A RECORDING PASS IS NEVER CONVERTED.
     *
     * A p-lock writes a RECTANGLE at one phase; a recorded sweep writes a
     * slope across a span -- into the SAME lane. So while a take is running,
     * a held step (stale, or simply still down from the p-lock before it)
     * would punch stepped points through the sweep as it is being recorded,
     * which is how this whole mechanism came out on its first attempt: not
     * "the p-lock did nothing" but "the automation got worse".
     *
     * Asked of the chain rather than reconstructed here, because the answer
     * is the record branch's own condition (`lane_is_recording`, chain_lanes.c)
     * and a host-side copy of it would be free to disagree. A failed read is
     * NOT a no -- `get_param` answering < 0 means the chain did not serve the
     * key, and converting on the strength of that is exactly the tri-state
     * mistake documented in CLAUDE.md -- so anything but a clear "0" refuses.
     *
     * Costs two nothing-calls per component write WHILE A STEP IS HELD, which
     * is a gesture, not a stream. */
    if (!shadow_plugin_v2->get_param) return 0;
    char rec[8] = {0};
    int rn = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                         "lanes:recording", rec, sizeof(rec));
    if (rn < 0 || rec[0] != '0') return 0;

    /* STATIC for the same reason the plock_step forward is: a
     * SHADOW_PARAM_VALUE_LEN buffer on the SPI callback's stack is what the
     * param-contract raise had to undo once already. */
    static char req[SHADOW_PARAM_VALUE_LEN];
    static char fwd[SHADOW_PARAM_VALUE_LEN];
    int n = snprintf(req, sizeof(req), "%.*s %s %d %s",
                     split, key, key + split + 1, step, value);
    if (n <= 0 || (size_t)n >= sizeof(req)) return 0;
    if (!shadow_lanes_plock_step_translate(slot, req, fwd, sizeof(fwd))) return 0;
    shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance,
                                "lanes:plock", fwd);
    shadow_lanes_plock_confirm(slot);
    /* DID IT LAND? The caller suppresses the live write on a 1, so a refused
     * p-lock must never report one: an unknown parameter or a full store would
     * otherwise turn a knob into a dead knob -- no lock, no sound, no reason.
     * `lanes:plocked` is the chain's own answer, the same one the mark uses. */
    char landed[8] = {0};
    int ln = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                         "lanes:plocked", landed, sizeof(landed));
    if (!(ln > 0 && landed[0] == '1')) return 0;

    /* THE PRESS IS SPENT, AND ONLY NOW.
     *
     * It wrote a lock, so its release must not also be replayed to Move as a
     * tap -- a gesture under STEP_TAP_MS otherwise both locked a value and
     * toggled the note off. But these two ran BEFORE the answer above, so a
     * REFUSED lock spent the press as well: the knob correctly kept working
     * and the step silently did not toggle its note. One gesture, two
     * consumers, and the half that failed took the other half's input with
     * it. Every refusal now leaves the press to Move, which is what a
     * disarmed build needs to be genuinely inert and what an unknown
     * parameter or a full store needed all along. */
    shim_step_note_plock_key(key);
    shim_step_mark_used(step);
    return 1;
}

void shadow_direct_set_param(uint8_t slot, const char *key, const char *value) {

    /* Master FX params (web set-ring path). Web-originated sets arrive here via
     * shadow_drain_web_param_set, which bypasses shadow_param. Without explicit
     * master_fx routing these keys fall through to the chain-slot plugin below
     * (the wrong target) and are silently dropped — so dragging a Master FX
     * param in the remote UI changed nothing on-device. Mirror the fxN:/bypass
     * routing from the shadow_param handler. (LFO sub-params and shim-special
     * keys like resample_bridge still go through the shadow_param path, not
     * here — the remote UI's param knobs only emit master_fx:fxN:<key>.) */
    if (strncmp(key, "master_fx:", 10) == 0) {
        const char *fx_key = key + 10;
        int mfx_slot = -1;
        const char *param_key = fx_key;
        /* Cap-derived: master_fx_key.h is told how many slots exist rather
         * than a ladder restating it as "fx1:".."fx4:". A key past the range
         * leaves mfx_slot at -1 and is dropped below — which used to be the
         * SILENT failure a cap raise produced here, since nothing logs it. */
        master_fx_route_param_key(fx_key, MASTER_FX_SLOTS, &mfx_slot, &param_key);

        if (mfx_slot >= 0) {
            master_fx_slot_t *mfx = &shadow_master_fx_slots[mfx_slot];
            if (strcmp(param_key, "bypassed") == 0) {
                mfx->bypassed = (value[0] && atoi(value)) ? 1 : 0;
            } else if (shadow_scene_bus_edit_write(0, mfx_slot, param_key, value)) {
                /* armed: the write became a scene lock */
            } else if (mfx->api && mfx->instance && mfx->api->set_param) {
                mfx->api->set_param(mfx->instance, param_key, value);
                mfx_lfo_update_base_from_set_param(mfx_slot, param_key, value);
                shadow_scene_bus_note_write(0, mfx_slot, param_key, value);
            }
            if (host.on_param_changed) host.on_param_changed(slot, key, value);
        }
        /* Unrecognized master_fx:* keys (lfo*, specials): don't misroute to the
         * chain-slot plugin below — leave for the shadow_param path. */
        return;
    }

    /* Try slot-level params first */
    if (shadow_handle_slot_param_set(slot, key, value)) {
        if (host.on_param_changed) host.on_param_changed(slot, key, value);
        return;
    }

    if (strcmp(key, "lanes:plock_step") == 0) {
        /* STATIC, not a stack local: a SHADOW_PARAM_VALUE_LEN buffer on the
         * SPI callback's stack is what the param-contract raise had to undo
         * once already (a 1.2 MB frame), and tests/host pins it. Single
         * writer, and the forward completes before the next request. */
        static char fwd[SHADOW_PARAM_VALUE_LEN];
        if (shadow_lanes_plock_step_translate(slot, value, fwd, sizeof(fwd)) &&
            shadow_plugin_v2 && shadow_plugin_v2->set_param &&
            slot < SHADOW_CHAIN_INSTANCES &&
            shadow_chain_slots[slot].active &&
            shadow_chain_slots[slot].instance) {
            shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance,
                                        "lanes:plock", fwd);
            /* Same mark as the other two paths. All THREE confirm, or the
             * gesture reports itself on some screens and not others -- which
             * is the shape of the bug this whole feature keeps rediscovering. */
            shadow_lanes_plock_confirm(slot);
        }
        return;
    }

    /* Forward to plugin set_param */
    if (shadow_plugin_v2 && shadow_plugin_v2->set_param &&
        slot < SHADOW_CHAIN_INSTANCES &&
        shadow_chain_slots[slot].active &&
        shadow_chain_slots[slot].instance) {
        /* Same rule as the SHM path: while a step is held this write IS the
         * p-lock, and the live value is left alone. Only a landed one
         * suppresses the write. */
        if (!shadow_lanes_plock_from_write(slot, key, value)) {
            shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance, key, value);
            if (host.on_param_changed) host.on_param_changed(slot, key, value);
        }
    }
}

int shadow_param_publish_response(uint32_t req_id) {
    shadow_param_t *param = host.shadow_param_ptr ? *host.shadow_param_ptr : NULL;
    if (!param) return 0;
    if (param->request_id != req_id) {
        return 0;
    }

    /* Notify web UI of param changes (SET requests only, skip web-originated).
     * Web-originated requests use req_id >= 0xFFFF0000. */
    if (param->request_type == 1 && host.on_param_changed &&
        req_id < 0xFFFF0000) {
        host.on_param_changed(param->slot, param->key, param->value);
    }

    param->response_id = req_id;
    /* Release-store: ensure prior writes to value / error / result_len /
     * response_id are globally visible BEFORE the reader observes
     * response_ready = 1. Plain volatile store is not enough — on
     * weakly-ordered ARMv8 the per-CPU store buffer is free to commit
     * the flag write ahead of the field writes, and the reader's poll
     * would then see response_ready = 1 with stale fields. */
    __atomic_store_n(&param->response_ready, 1, __ATOMIC_RELEASE);
    /* Plain store is intentional here: the response side's cross-process
     * visibility rides the response_ready release above. The acquire/release
     * discipline on request_type (see the __ATOMIC_ACQUIRE load in the SPI
     * thread) exists only to publish the trace_id / parent_span_id the
     * requester writes before raising request_type — which the response path
     * doesn't touch. Don't "fix" this to a plain read on the request side. */
    param->request_type = 0;
    return 1;
}

/* ============================================================================
 * Master FX LFO Engine
 * ============================================================================ */

#define MFX_LFO_INT_RATE_LIMIT_MS 50

/* LFO param metadata for LFO-to-LFO modulation */
typedef struct {
    const char *key;
    float min_val;
    float max_val;
    int is_float;
} lfo_param_meta_t;

static const lfo_param_meta_t mfx_lfo_param_meta[] = {
    { "depth",       -1.0f, 1.0f,  1 },
    { "rate_hz",      0.1f, 20.0f, 1 },
    { "phase_offset", 0.0f, 1.0f,  1 },
};
#define MFX_LFO_PARAM_META_COUNT 3

static const lfo_param_meta_t *mfx_lfo_find_param_meta(const char *key) {
    for (int j = 0; j < MFX_LFO_PARAM_META_COUNT; j++) {
        if (strcmp(mfx_lfo_param_meta[j].key, key) == 0) return &mfx_lfo_param_meta[j];
    }
    return NULL;
}

static const char *mfx_json_skip_ws(const char *p) {
    while (p && *p &&
           (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        p++;
    }
    return p;
}

static const char *mfx_json_find_object_end(const char *obj_start) {
    if (!obj_start || *obj_start != '{') return NULL;

    int depth = 0;
    int in_string = 0;
    int escaped = 0;

    for (const char *p = obj_start; *p; p++) {
        if (in_string) {
            if (escaped) {
                escaped = 0;
            } else if (*p == '\\') {
                escaped = 1;
            } else if (*p == '"') {
                in_string = 0;
            }
            continue;
        }

        if (*p == '"') {
            in_string = 1;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            depth--;
            if (depth == 0) return p;
        }
    }

    return NULL;
}

static int mfx_json_get_string_field(const char *obj_start,
                                     const char *obj_end,
                                     const char *field,
                                     char *out,
                                     size_t out_len) {
    if (!obj_start || !obj_end || !field || !out || out_len == 0) return 0;

    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", field);
    size_t needle_len = strlen(needle);

    const char *cursor = obj_start;
    while (cursor && cursor < obj_end) {
        const char *pos = strstr(cursor, needle);
        if (!pos || pos >= obj_end) break;

        const char *p = mfx_json_skip_ws(pos + needle_len);
        if (!p || p >= obj_end || *p != ':') {
            cursor = pos + needle_len;
            continue;
        }

        p = mfx_json_skip_ws(p + 1);
        if (!p || p >= obj_end || *p != '"') {
            cursor = pos + needle_len;
            continue;
        }
        p++;

        size_t n = 0;
        int escaped = 0;
        while (p < obj_end && *p) {
            if (!escaped && *p == '"') break;
            if (!escaped && *p == '\\') {
                escaped = 1;
                p++;
                continue;
            }
            if (n < out_len - 1) out[n++] = *p;
            escaped = 0;
            p++;
        }
        out[n] = '\0';
        return 1;
    }

    return 0;
}

static int mfx_json_get_number_field(const char *obj_start,
                                     const char *obj_end,
                                     const char *field,
                                     float *out) {
    if (!obj_start || !obj_end || !field || !out) return 0;

    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", field);
    size_t needle_len = strlen(needle);

    const char *cursor = obj_start;
    while (cursor && cursor < obj_end) {
        const char *pos = strstr(cursor, needle);
        if (!pos || pos >= obj_end) break;

        const char *p = mfx_json_skip_ws(pos + needle_len);
        if (!p || p >= obj_end || *p != ':') {
            cursor = pos + needle_len;
            continue;
        }

        p = mfx_json_skip_ws(p + 1);
        if (!p || p >= obj_end) break;

        char *endptr = NULL;
        float val = strtof(p, &endptr);
        if (endptr && endptr != p && endptr <= obj_end) {
            *out = val;
            return 1;
        }

        cursor = pos + needle_len;
    }

    return 0;
}

static int mfx_chain_params_lookup_numeric_meta(const char *chain_params,
                                                const char *param_key,
                                                float *out_min,
                                                float *out_max,
                                                int *out_is_float);
static int mfx_chain_params_lookup_default_value(const char *chain_params,
                                                 const char *param_key,
                                                 float *out_default);

static uint64_t mfx_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int mfx_lfo_refresh_runtime_chain_params(int slot_idx, master_fx_slot_t *mfx) {
    if (slot_idx < 0 || slot_idx >= MASTER_FX_SLOTS || !mfx || !mfx->instance ||
        !mfx->api || !mfx->api->get_param) {
        return 0;
    }

    uint64_t now_ms = mfx_now_ms();
    if (mfx_runtime_chain_params_cached[slot_idx] &&
        (now_ms - mfx_runtime_chain_params_last_fetch_ms[slot_idx]) < MFX_RUNTIME_CHAIN_PARAMS_REFRESH_MS) {
        return 1;
    }
    if (!mfx_runtime_chain_params_cached[slot_idx] &&
        mfx_runtime_chain_params_last_fetch_ms[slot_idx] > 0 &&
        (now_ms - mfx_runtime_chain_params_last_fetch_ms[slot_idx]) < MFX_RUNTIME_CHAIN_PARAMS_REFRESH_MS) {
        return 0;
    }

    int len = mfx->api->get_param(
        mfx->instance,
        "chain_params",
        mfx_runtime_chain_params_cache[slot_idx],
        MFX_RUNTIME_CHAIN_PARAMS_MAX
    );
    mfx_runtime_chain_params_last_fetch_ms[slot_idx] = now_ms;
    if (len <= 0) {
        return 0;
    }

    int n = len;
    if (n >= MFX_RUNTIME_CHAIN_PARAMS_MAX) n = MFX_RUNTIME_CHAIN_PARAMS_MAX - 1;
    mfx_runtime_chain_params_cache[slot_idx][n] = '\0';
    mfx_runtime_chain_params_cached[slot_idx] = 1;
    return 1;
}

static int mfx_lfo_try_runtime_chain_params_meta(int slot_idx,
                                                 master_fx_slot_t *mfx,
                                                 const char *param_key,
                                                 float *out_min,
                                                 float *out_max,
                                                 int *out_is_float) {
    if (!mfx_lfo_refresh_runtime_chain_params(slot_idx, mfx)) {
        return 0;
    }

    return mfx_chain_params_lookup_numeric_meta(
        mfx_runtime_chain_params_cache[slot_idx],
        param_key,
        out_min,
        out_max,
        out_is_float
    );
}

static int mfx_lfo_try_runtime_chain_params_default(int slot_idx,
                                                    master_fx_slot_t *mfx,
                                                    const char *param_key,
                                                    float *out_default) {
    if (!mfx_lfo_refresh_runtime_chain_params(slot_idx, mfx)) {
        return 0;
    }

    return mfx_chain_params_lookup_default_value(
        mfx_runtime_chain_params_cache[slot_idx],
        param_key,
        out_default
    );
}

static int mfx_chain_params_lookup_numeric_meta(const char *chain_params,
                                                const char *param_key,
                                                float *out_min,
                                                float *out_max,
                                                int *out_is_float) {
    if (!chain_params || !param_key || !param_key[0] ||
        !out_min || !out_max || !out_is_float) {
        return 0;
    }

    const char *p = chain_params;
    while (p && *p) {
        const char *obj_start = strchr(p, '{');
        if (!obj_start) break;
        const char *obj_end = mfx_json_find_object_end(obj_start);
        if (!obj_end) break;

        char key_buf[64] = {0};
        if (mfx_json_get_string_field(obj_start, obj_end, "key", key_buf, sizeof(key_buf)) &&
            strcmp(key_buf, param_key) == 0) {
            char type_buf[16] = {0};
            if (mfx_json_get_string_field(obj_start, obj_end, "type", type_buf, sizeof(type_buf))) {
                if (strcmp(type_buf, "int") == 0 ||
                    strcmp(type_buf, "enum") == 0 ||
                    strcmp(type_buf, "bool") == 0) {
                    *out_is_float = 0;
                } else if (strcmp(type_buf, "float") == 0) {
                    *out_is_float = 1;
                }
            }

            /* Keep existing defaults when min/max are missing. */
            (void)mfx_json_get_number_field(obj_start, obj_end, "min", out_min);
            (void)mfx_json_get_number_field(obj_start, obj_end, "max", out_max);
            return 1;
        }

        p = obj_end + 1;
    }

    return 0;
}

static int mfx_chain_params_lookup_default_value(const char *chain_params,
                                                 const char *param_key,
                                                 float *out_default) {
    if (!chain_params || !param_key || !param_key[0] || !out_default) {
        return 0;
    }

    const char *p = chain_params;
    while (p && *p) {
        const char *obj_start = strchr(p, '{');
        if (!obj_start) break;
        const char *obj_end = mfx_json_find_object_end(obj_start);
        if (!obj_end) break;

        char key_buf[64] = {0};
        if (mfx_json_get_string_field(obj_start, obj_end, "key", key_buf, sizeof(key_buf)) &&
            strcmp(key_buf, param_key) == 0) {
            return mfx_json_get_number_field(obj_start, obj_end, "default", out_default);
        }

        p = obj_end + 1;
    }

    return 0;
}

static void mfx_lfo_update_base_from_set_param(int slot_idx,
                                               const char *param_key,
                                               const char *val_str) {
    if (slot_idx < 0 || slot_idx >= MASTER_FX_SLOTS || !param_key || !param_key[0] || !val_str) {
        return;
    }

    char *endptr = NULL;
    float parsed = strtof(val_str, &endptr);
    if (!endptr || endptr == val_str) {
        return;
    }

    /* Sized by MASTER_FX_TARGET_KEY_LEN, not by hand: this is strcmp'd
     * against lfo_state_t.target, so a truncated format compares unequal and
     * the LFO's base value silently stops tracking the knob. */
    char target_key[MASTER_FX_TARGET_KEY_LEN];
    snprintf(target_key, sizeof(target_key), "fx%d", slot_idx + 1);
    for (int i = 0; i < MASTER_FX_LFO_COUNT; i++) {
        lfo_state_t *lfo = &shadow_master_fx_lfos[i];
        if (strcmp(lfo->target, target_key) != 0) continue;
        if (strcmp(lfo->param, param_key) != 0) continue;
        mfx_lfo_base_value[i] = parsed;
        mfx_lfo_base_valid[i] = 1;
    }
}

static int mfx_param_strip_suffix(const char *param_key,
                                  const char *suffix,
                                  char *out,
                                  size_t out_len) {
    if (!param_key || !suffix || !out || out_len < 2) return 0;
    size_t key_len = strlen(param_key);
    size_t suffix_len = strlen(suffix);
    if (key_len <= suffix_len) return 0;
    if (strcmp(param_key + key_len - suffix_len, suffix) != 0) return 0;

    size_t bare_len = key_len - suffix_len;
    if (bare_len >= out_len) return 0;
    memcpy(out, param_key, bare_len);
    out[bare_len] = '\0';
    return 1;
}

void shadow_master_fx_lfo_tick(int frames) {
    static uint64_t last_emit_ms[MASTER_FX_LFO_COUNT] = {0};
    float sample_rate = 44100.0f;

    for (int i = 0; i < MASTER_FX_LFO_COUNT; i++) {
        lfo_state_t *lfo = &shadow_master_fx_lfos[i];
        if (!lfo->enabled || lfo->target[0] == '\0' || lfo->param[0] == '\0') continue;

        /* Parse target: "fx<N>" for FX slots, "lfo1"/"lfo2" for the other LFO.
         *
         * The FX arm was a CHARACTER range, target[2] in '1'..'4' — invisible
         * to a grep for the cap or for "<= 4", and capped at nine slots
         * forever since it only ever read one digit. A target past the range
         * left target_slot at -1, fell into the `else { continue; }` below,
         * and the LFO silently stopped modulating. Cap-derived now. */
        int target_slot = master_fx_route_target(lfo->target, MASTER_FX_SLOTS);
        int target_lfo = -1;
        if (target_slot < 0 &&
            lfo->target[0] == 'l' && lfo->target[1] == 'f' && lfo->target[2] == 'o' &&
            lfo->target[3] >= '1' && lfo->target[3] <= '2') {
            target_lfo = lfo->target[3] - '1';
            if (target_lfo == i) continue;  /* Skip self-targeting */
        }

        /* Validate target */
        master_fx_slot_t *mfx = NULL;
        const lfo_param_meta_t *lfo_meta = NULL;
        if (target_slot >= 0 && target_slot < MASTER_FX_SLOTS) {
            mfx = &shadow_master_fx_slots[target_slot];
            if (!mfx->instance || !mfx->api || !mfx->api->set_param) continue;
        } else if (target_lfo >= 0) {
            lfo_meta = mfx_lfo_find_param_meta(lfo->param);
            if (!lfo_meta) continue;
        } else {
            continue;
        }

        /* Phase: when a transport is running, lock to song position (writing
         * lfo->phase keeps continuity — on stop, free-run resumes from the
         * locked phase instead of jumping). Otherwise free-run as before. */
        double bp = -1.0;
        if (lfo->sync && host.get_beat_position)
            bp = host.get_beat_position();
        if (lfo->sync && bp >= 0.0) {
            lfo->phase = lfo_synced_phase(bp, lfo->rate_div);
        } else {
            float rate_hz;
            if (lfo->sync) {
                float bpm = 120.0f;
                if (host.get_bpm) bpm = host.get_bpm();
                rate_hz = lfo_sync_rate_hz(bpm, lfo->rate_div);
            } else {
                rate_hz = lfo->rate_hz;
            }
            lfo->phase = lfo_advance_phase(lfo->phase, rate_hz, frames, sample_rate);
        }

        /* Compute waveform with phase offset */
        double effective_phase = fmod(lfo->phase + (double)lfo->phase_offset, 1.0);
        float signal = lfo_compute_shape(lfo->shape, effective_phase, lfo);

        /* Determine param min/max and type */
        float p_min = 0.0f, p_max = 1.0f;
        int p_is_float = 1;
        int have_meta = 0;

        if (target_lfo >= 0) {
            /* LFO-to-LFO: use hardcoded metadata */
            p_min = lfo_meta->min_val;
            p_max = lfo_meta->max_val;
            p_is_float = lfo_meta->is_float;
            have_meta = 1;
        } else if (mfx->chain_params_cached && mfx->chain_params_cache[0]) {
            have_meta = mfx_chain_params_lookup_numeric_meta(
                mfx->chain_params_cache,
                lfo->param,
                &p_min,
                &p_max,
                &p_is_float
            );
        }
        if (!have_meta && target_slot >= 0) {
            have_meta = mfx_lfo_try_runtime_chain_params_meta(
                target_slot,
                mfx,
                lfo->param,
                &p_min,
                &p_max,
                &p_is_float
            );
        }

        /* Rate-limit int/enum updates */
        if (!p_is_float) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now_ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            if (now_ms - last_emit_ms[i] < MFX_LFO_INT_RATE_LIMIT_MS) continue;
            last_emit_ms[i] = now_ms;
        }

        /* Snapshot base value */
        if (!mfx_lfo_base_valid[i]) {
            if (target_lfo >= 0) {
                /* Read current value from target LFO struct */
                lfo_state_t *tgt = &shadow_master_fx_lfos[target_lfo];
                if (strcmp(lfo->param, "depth") == 0) mfx_lfo_base_value[i] = tgt->depth;
                else if (strcmp(lfo->param, "rate_hz") == 0) mfx_lfo_base_value[i] = tgt->rate_hz;
                else if (strcmp(lfo->param, "phase_offset") == 0) mfx_lfo_base_value[i] = tgt->phase_offset;
                else continue;
                mfx_lfo_base_valid[i] = 1;
            } else {
                int snapped = 0;
                if (mfx->api->get_param) {
                    char val_buf[64] = {0};
                    int got = mfx->api->get_param(mfx->instance, lfo->param, val_buf, sizeof(val_buf));
                    if (got > 0) {
                        mfx_lfo_base_value[i] = strtof(val_buf, NULL);
                        mfx_lfo_base_valid[i] = 1;
                        snapped = 1;
                    }
                }
                if (!snapped) {
                    float fallback_base = (p_min + p_max) * 0.5f;
                    int have_default = 0;
                    if (mfx->chain_params_cached && mfx->chain_params_cache[0]) {
                        have_default = mfx_chain_params_lookup_default_value(
                            mfx->chain_params_cache,
                            lfo->param,
                            &fallback_base
                        );
                    }
                    if (!have_default && target_slot >= 0) {
                        (void)mfx_lfo_try_runtime_chain_params_default(
                            target_slot,
                            mfx,
                            lfo->param,
                            &fallback_base
                        );
                    }
                    if (fallback_base < p_min) fallback_base = p_min;
                    if (fallback_base > p_max) fallback_base = p_max;
                    mfx_lfo_base_value[i] = fallback_base;
                    mfx_lfo_base_valid[i] = 1;
                }
            }
        }

        float mod_signal = signal;
        if (!lfo->bipolar) {
            mod_signal = (signal + 1.0f) * 0.5f;
        }

        float base = mfx_lfo_base_value[i];
        float range_span = p_max - p_min;
        float range_scale = lfo->bipolar ? (0.5f * range_span) : range_span;
        float modulated = base + (mod_signal * lfo->depth) * range_scale;

        /* Clamp */
        if (modulated < p_min) modulated = p_min;
        if (modulated > p_max) modulated = p_max;
        if (!p_is_float) modulated = roundf(modulated);

        /* Apply */
        if (target_lfo >= 0) {
            /* Directly modify target LFO struct */
            lfo_state_t *tgt = &shadow_master_fx_lfos[target_lfo];
            if (strcmp(lfo->param, "depth") == 0) tgt->depth = modulated;
            else if (strcmp(lfo->param, "rate_hz") == 0) tgt->rate_hz = modulated;
            else if (strcmp(lfo->param, "phase_offset") == 0) tgt->phase_offset = modulated;
        } else {
            char mod_str[32];
            if (p_is_float) {
                snprintf(mod_str, sizeof(mod_str), "%.6f", modulated);
            } else {
                snprintf(mod_str, sizeof(mod_str), "%d", (int)modulated);
            }
            mfx->api->set_param(mfx->instance, lfo->param, mod_str);
        }
    }
}

/* ============================================================================
 * Slot activation probe
 * ============================================================================ */

/*
 * Does this chain instance hold ANY loaded component — synth, audio FX, or
 * MIDI FX, in any position?  That is the whole of what "active" means to the
 * shim: an active slot gets mixed and gets MIDI dispatched to it, an inactive
 * one is silent.  A MIDI-FX-only slot in Pre mode has neither synth nor audio
 * FX and still must activate, which is why this is an OR over all three.
 *
 * THREE reads, not one per FX position.  The FX caps are 8 and 8, so probing
 * "fx1_module".."fx8_module" and "midi_fx1_module".."midi_fx8_module" would
 * cost seventeen get_param calls.  Every caller of this function runs inside
 * the SPI callback (~900us budget per frame — see docs/REALTIME_SAFETY.md), so
 * a cap-proportional probe is not acceptable there.  Instead the chain DSP
 * already publishes `fx_count` and `midi_fx_count` as single keys, which
 * collapses each list to one read and — just as importantly — means the caps
 * are never named on this side and so cannot drift out of sync with
 * chain_internal.h.  This is strictly CHEAPER than the five-key probe it
 * replaces while covering four times as many positions.
 *
 * Why a count is a sound "anything loaded" test even though the lists are
 * sparse: both counts are HIGH-WATER MARKS, not compacted lengths (see the
 * contract comment on v2_load_midi_fx_slot in chain_midi.c).  A chain whose
 * only module sits in fx5 — key index 5, array slot 4 — reports fx_count == 5
 * with positions 0..3 NULL, so a hole never hides a loaded module.  In the
 * other direction, clearing a position trims the trailing NULLs off the mark,
 * so the count falls back to 0 exactly when the last module goes away.
 *
 * One known way the mark can outlive its module, recorded rather than fixed:
 * v2_load_audio_fx_slot unloads the previous occupant BEFORE it can fail, and
 * its failure paths return -1 without re-trimming — so a slot that held fx1
 * and is handed a broken module reports fx_count == 1 over a NULL handle, and
 * this probe answers "loaded" for what is really an empty slot.  The honest
 * fix is a trim on those DSP failure paths, deliberately not done from here:
 * it belongs in chain_host.c, and the cost if it is ever hit is an empty slot
 * being mixed, i.e. silence.  Note the code this replaced activated on the
 * write alone in the same case, so this is not a regression.
 *
 * These are direct in-process calls into the dlopen'd chain host, not param
 * SHM round-trips; each is a strcmp walk plus an snprintf, well under a
 * microsecond.
 */
int shadow_slot_has_loaded_component(const plugin_api_v2_t *pv2, void *instance)
{
    if (!pv2 || !pv2->get_param || !instance) return 0;

    static const char *probe_keys[] = {
        "synth_module",   /* name string: non-empty means loaded */
        "fx_count",       /* integer: > 0 means at least one audio FX */
        "midi_fx_count"   /* integer: > 0 means at least one MIDI FX */
    };

    for (size_t k = 0; k < sizeof(probe_keys) / sizeof(probe_keys[0]); k++) {
        char buf[64];
        int len = pv2->get_param(instance, probe_keys[k], buf, sizeof(buf));
        if (len <= 0) continue;
        buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
        if (buf[0] == '\0') continue;
        if (k == 0) return 1;           /* a synth name */
        if (atoi(buf) > 0) return 1;    /* a non-zero list length */
    }
    return 0;
}

/*
 * Tear down every module in a chain instance — synth, all audio FX, all MIDI
 * FX — so a cleared slot is genuinely empty.
 *
 * The two callers used to write synth:module, fx1:module and fx2:module and
 * stop, which left fx3..fx8 and every MIDI FX loaded and still processing.
 * That was survivable only while the activation probe was equally short-
 * sighted; now that shadow_slot_has_loaded_component() sees the whole list, a
 * leftover fx5 would re-activate the slot the caller just cleared.
 *
 * Reads the list lengths rather than looping to the caps, for the same reason
 * the probe does: the caps stay in chain_internal.h and are not restated here.
 * Walks downward so the high-water marks trim as they go.
 *
 * COST, stated plainly because it is not small and both callers run inside the
 * SPI callback (~900us per frame — docs/REALTIME_SAFETY.md):
 *
 * An already-empty slot costs three calls.  A FULL chain costs up to seventeen
 * teardowns in a single frame, and the expensive ones are exactly the loaded
 * positions — each is a destroy_instance plus a dlclose, and dlclose runs the
 * library's destructors and munmaps it.  That is a materially bigger burst
 * than the at-most-three this replaced.  This project has a documented history
 * of audio dropouts traced to work done in this callback, so do not read the
 * cap-independence above as a claim that the work itself is cheap: it is the
 * COUNTING that is cheap, not the clearing.
 *
 * It is accepted deliberately.  Clearing correctly requires it — the
 * alternative is the previous behaviour, where fx3..fx8 survived a clear and
 * re-activated the slot — and it fires only on a deliberate user action
 * (patch -> None, or a fade-out completing), never per frame.
 *
 * If clearing a full chain ever audibly clicks, the fix is to hand the
 * teardown to the worker thread and let the callback only mark the slot
 * inactive.  It is NOT to go back to clearing two positions.
 */
static void shadow_slot_clear_all_modules(void *instance)
{
    if (!shadow_plugin_v2 || !shadow_plugin_v2->set_param || !instance) return;

    shadow_plugin_v2->set_param(instance, "synth:module", "");

    static const struct { const char *count_key, *fmt; } lists[] = {
        { "fx_count",      "fx%d:module"      },
        { "midi_fx_count", "midi_fx%d:module" }
    };
    for (size_t l = 0; l < sizeof(lists) / sizeof(lists[0]); l++) {
        int n = 0;
        if (shadow_plugin_v2->get_param) {
            char buf[16];
            int len = shadow_plugin_v2->get_param(instance, lists[l].count_key,
                                                  buf, sizeof(buf));
            if (len > 0) {
                buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
                n = atoi(buf);
            }
        }
        for (int i = n; i >= 1; i--) {   /* keys are 1-based */
            char key[32];
            snprintf(key, sizeof(key), lists[l].fmt, i);
            shadow_plugin_v2->set_param(instance, key, "");
        }
    }
}

/* param.serve span context: emitted on every return path of the handler below
 * via __attribute__((cleanup)), parented to the JS param.get span propagated
 * through the param SHM. No-op when tracing is off (ps.on == 0). */
/*
 * DEFINED HERE, not in shim_worker.c beside the other shim globals, because
 * this one runs the other way: the SPI callback in this file is the producer
 * and the worker is only the consumer. Keeping it with the producer also means
 * the two tests that link shadow_chain_mgmt.c without the worker
 * (test_master_fx_permute, test_master_fx_cache_ownership) need no stub.
 *
 * Threshold set STATICALLY rather than by a runtime init: a zero threshold
 * means "record everything" to param_slow_record, so an init call would leave
 * a boot window in which the 4-entry ring fills with ordinary ~10us serves —
 * and the ring drops oldest, so the one slow serve during boot (a cold cache
 * is where the 111ms kit load lives) is exactly the one that would be evicted.
 */
param_slow_t shim_param_slow = { .threshold_us = PARAM_SLOW_THRESHOLD_US };

typedef struct {
    uint32_t nid; int on; uint64_t t0, trace_id, parent_id;
    /* Always-on half — see pserve_emit. Separate from `t0` because that one
     * only exists when tracing is armed, and this measurement must not be. */
    struct timespec  w0;
    shadow_param_t  *sp;
    uint8_t          req_type;
} pserve_span_t;

/*
 * Emit the trace span (when armed) and, ALWAYS, attribute a serve that ate the
 * frame.
 *
 * The attribution is deliberately not behind a debug flag. A module doing
 * blocking work in set_param is the steady state — ~150 confirmed violations
 * across 113 catalogued modules — so the question is never "shall we go
 * looking", it is "which key was it this time", and a flag you have to arm
 * before you can answer that is a flag nobody has armed when the glitch
 * happens. Cost is two vDSO clock reads (~340ns each, measured — not the
 * ~1.8us syscall) on a 2902us frame, and past the threshold one bounded
 * string copy. No formatting, no logging: the worker does both.
 */
static void pserve_emit(pserve_span_t *ps) {
    if (ps->on)
        schwung_trace_span_explicit(ps->nid, ps->t0, schwung_trace_now_ns(),
                                    ps->trace_id, ps->parent_id);

    if (!ps->sp) return;
    struct timespec w1;
    clock_gettime(CLOCK_MONOTONIC, &w1);
    /* The borrow is handled in param_slow_elapsed_us -- see there for what the
     * obvious form reports instead. */
    const uint32_t us = param_slow_elapsed_us(&ps->w0, &w1);
    if (us < PARAM_SLOW_THRESHOLD_US) return;

    /* SHADOW_PARAM_REQ: 1 = set, 2 = get. Read from the request rather than
     * from the response, which a GET has already overwritten by now. */
    param_slow_record(&shim_param_slow, ps->sp->key, ps->sp->slot,
                      ps->req_type == 1, us);
}

/*
 * Serve a loaded FX position's ui_hierarchy into `shadow_param`: ask the plugin
 * first, then fall back to the module.json snapshot at s->module_path.
 *
 * Master FX and the global send buses are the SAME editor reading the SAME kind
 * of position (a master_fx_slot_t), so the answer is sourced the same way for
 * both — and it lives in one function rather than two copies for the reason the
 * chain_params / state scrapers next door record in their own war stories: a
 * copied module.json walk drifts, and a UI contract that drifts reads as "this
 * module has no hierarchy" with nothing logged. An audio-FX DSP almost never
 * implements a ui_hierarchy get_param (it is declared in module.json), so the
 * fallback is the path that actually answers; a send had no branch here at all,
 * so the generic get_param passthrough returned served-empty and the send
 * editor could not plan its pages — the "can't load UI on a send" report.
 *
 * Writes value/error/result_len and NEVER publishes: the caller owns the
 * response. On total failure it sets error 12 (a read failure, i.e. null to
 * JS), the code the Master FX path has always returned here.
 */
static void fx_slot_serve_ui_hierarchy(master_fx_slot_t *s, shadow_param_t *shadow_param) {
    if (s && s->api && s->instance && s->api->get_param) {
        int len = s->api->get_param(s->instance, "ui_hierarchy",
                                    shadow_param->value, SHADOW_PARAM_VALUE_LEN);
        if (len > 2) {
            shadow_param->error = 0;
            shadow_param->result_len = len;
            return;
        }
    }
    /* Fall back to reading ui_hierarchy from module.json */
    char module_dir[256];
    strncpy(module_dir, s ? s->module_path : "", sizeof(module_dir) - 1);
    module_dir[sizeof(module_dir) - 1] = '\0';
    char *last_slash = strrchr(module_dir, '/');
    if (last_slash) *last_slash = '\0';

    char json_path[512];
    snprintf(json_path, sizeof(json_path), "%s/module.json", module_dir);

    FILE *f = fopen(json_path, "r");
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size > 0 && size < 65536) {
            char *json = malloc(size + 1);
            if (json) {
                size_t nread = fread(json, 1, size, f);
                json[nread] = '\0';

                const char *ui_hier = strstr(json, "\"ui_hierarchy\"");
                if (ui_hier) {
                    const char *obj_start = strchr(ui_hier + 14, '{');
                    if (obj_start) {
                        int depth = 1;
                        const char *obj_end = obj_start + 1;
                        while (*obj_end && depth > 0) {
                            if (*obj_end == '{') depth++;
                            else if (*obj_end == '}') depth--;
                            obj_end++;
                        }
                        int len = (int)(obj_end - obj_start);
                        if (len > 0 && len < SHADOW_PARAM_VALUE_LEN - 1) {
                            memcpy(shadow_param->value, obj_start, len);
                            shadow_param->value[len] = '\0';
                            shadow_param->error = 0;
                            shadow_param->result_len = len;
                            free(json);
                            fclose(f);
                            return;
                        }
                    }
                }
                free(json);
            }
        }
        fclose(f);
    }
    shadow_param->error = 12;
    shadow_param->result_len = -1;
}

/*
 * What the shim does after a write has been forwarded to a slot's chain host:
 * activate the slot for a module that just arrived, refresh its default
 * forward channel, and tell the UI. Split out of the param handler so the
 * synchronous path and the off-callback slot load (shadow_slot_load_tick) run
 * ONE copy of it — a second copy is exactly how a set restore ended up
 * leaving a slot inactive once before.
 *
 * Runs on the SPI thread, after the instance is back in shadow_chain_slots[].
 */
static void shadow_slot_after_forwarded_write(int slot, const char *key, const char *value)
{
    if (strcmp(key, "synth:module") == 0) {
        if (value[0] != '\0') {
            shadow_slot_activate(&shadow_chain_slots[slot]);
            shadow_slot_refresh_default_fwd(slot);
            shadow_ui_state_update_slot(slot);
        }
    }
    /* Any FX position, not just the first two: a slot whose only
     * module lands in fx5 or midi_fx4 must activate too, or it is
     * never mixed.  The shape test costs no IPC; the confirming probe
     * is three in-process reads and only runs on a module write to an
     * inactive slot, which is a user action, not a per-frame one. */
    if (!shadow_chain_slots[slot].active &&
        shadow_key_is_fx_module(key) &&
        value[0] != '\0' &&
        shadow_slot_has_loaded_component(shadow_plugin_v2,
                                         shadow_chain_slots[slot].instance)) {
        shadow_slot_activate(&shadow_chain_slots[slot]);
    }
    if (strcmp(key, "load_file") == 0) {
        shadow_slot_refresh_default_fwd(slot);   /* the set-restore path, too */
        /* JS uses load_file on SET_CHANGED to restore slots from
         * per-set state. Unlike synth:module / fx*:module /
         * load_patch, load_file does not pass through the
         * explicit-activation branches above — so without this
         * the slot stays inactive until lazy activation fires on
         * a matching MIDI event. If MIDI never hits the slot's
         * channel post-load (or the query races the instance
         * state), the slot remains silent even though the patch
         * and synth are correctly loaded in the DSP. Query the
         * instance and activate eagerly to mirror the other load
         * paths. */
        /* Five unrolled probes used to live here, one per FX position,
         * and they saw only fx1/fx2/midi_fx1/midi_fx2 — a set whose
         * only module sat in fx5 restored silent.  Extending them
         * position-by-position to the caps would put SEVENTEEN reads
         * on a handler that runs in the SPI callback.  The shared
         * probe covers all eight of each in three. */
        if (shadow_slot_has_loaded_component(shadow_plugin_v2,
                                             shadow_chain_slots[slot].instance)) {
            shadow_slot_activate(&shadow_chain_slots[slot]);
            shadow_ui_state_update_slot(slot);
        }
    }
    /* The set switch empties every slot with this before it loads the new
     * set's. Left active, a slot that stays empty kept whatever fade state
     * the old set gave it instead of passing Move's track through. */
    if (strcmp(key, "clear") == 0) {
        shadow_slot_deactivate(&shadow_chain_slots[slot]);
        capture_clear(&shadow_chain_slots[slot].capture);
    }
    if (strcmp(key, "load_patch") == 0 ||
        strcmp(key, "patch") == 0) {
        int idx = atoi(value);
        if (idx < 0 || idx == SHADOW_PATCH_INDEX_NONE) {
            shadow_chain_slots[slot].active = 0;
            shadow_chain_slots[slot].patch_index = -1;
            capture_clear(&shadow_chain_slots[slot].capture);
            shadow_chain_slots[slot].patch_name[0] = '\0';
        } else {
            shadow_slot_activate(&shadow_chain_slots[slot]);
            shadow_chain_slots[slot].patch_index = idx;
            shadow_slot_load_capture(slot, idx);

            shadow_slot_refresh_default_fwd(slot);
        }
        shadow_ui_state_update_slot(slot);
    }

    if (shadow_midi_out_log_enabled()) {
        if (strcmp(key, "synth:module") == 0 ||
            shadow_key_is_fx_module(key)) {
            shadow_midi_out_logf("param_set: slot=%d key=%s val=%s active=%d",
                slot, key, value, shadow_chain_slots[slot].active);
        }
    }
}

/* ============================================================================
 * Slot module loads — off the SPI callback
 * ============================================================================
 *
 * See slot_load_job.h for why, and for the shape. In short: a slot's module
 * writes used to block the SPI callback for as long as the chain host's
 * dlopen + create_instance + state restore took (432 ms measured for one
 * `load_file`), silencing the whole device. Now a one-module write
 * (synth:module, fxN:module, midi_fxN:module) is STAGED on a loader thread and
 * swapped with a 20 ms fade of THAT module alone, everything else in the slot
 * running throughout (chain_synth_load.c, chain_fx_load.c); a whole-patch
 * load fades the slot out, PARKS its chain instance — pointer taken out of
 * shadow_chain_slots[] — hands it to the loader, and fades it back in.
 *
 * WHY PARKING IS ENOUGH ON THE RT SIDE (the PARK kind). Every chain host entry point the shim
 * calls (render_block, on_midi, set_param, get_param, process_fx, the drains,
 * the clip-phase and lane hooks) starts with `if (!inst) return`, and the
 * shim's own loops already skip a NULL instance, because a slot whose
 * create_instance failed at boot has always been one. So nothing on the
 * callback can reach the instance while the loader owns it, without a gate on
 * any of the ~130 reader sites.
 *
 * WHAT IS PAUSED WHILE A LOAD IS IN FLIGHT, and why each one:
 *   - the param channel: the load's own request is unanswered, so no client
 *     can claim it (shadow_param_claim needs request_type == 0). Same as when
 *     the callback blocked, minus the device going silent.
 *   - fade-completion loads and UI patch requests (shadow_process_fade_
 *     completions, shadow_inprocess_handle_ui_request): both load or unload
 *     modules ON the callback, and dlopen/dlclose there would wait on glibc's
 *     _dl_load_lock, held by the loader at SCHED_OTHER, with no priority
 *     inheritance — the hiccup back by another route. They retry next frame.
 *   - Move-model chain commands (schwung_shim.c): popped and dropped for a
 *     NULL instance otherwise, which would lose a lane edit for the parked
 *     slot. Left queued instead.
 *
 * THE LOADER IS ITS OWN THREAD, not the shim worker loop: that one sleeps
 * 200 ms between passes and runs a ~1.4 s set scan, and a module pick
 * answered with the default 100 ms param deadline must not wait behind
 * either. The thread is created in shim_worker.c (shim_slot_loader_start,
 * from shim init) and demotes itself to SCHED_OTHER on cores 0-2 — never a
 * pthread_create from the callback, which would inherit FIFO 70, and never
 * from this file (tests/host/test_fx_load_off_callback.sh).
 *
 * Consequence worth knowing: a thread a module creates from create_instance
 * now inherits SCHED_OTHER, not FIFO 70. That is the documented contract
 * (docs/REALTIME_SAFETY.md: set your priority explicitly) and what bus FX
 * inserts have always got; a module that relied on inheriting 70 for an audio
 * thread was relying on the bug.
 */
static struct {
    volatile int state;                      /* SLOT_LOAD_* */
    int kind;                                /* SLOT_LOAD_KIND_* */
    int slot;
    uint32_t req_id;
    void *instance;                          /* PARK: the parked instance; STAGED: the live one */
    char key[SHADOW_PARAM_KEY_LEN];
    int fade_blocks;                         /* PARK: blocks waited for the fade-out */
    float saved_fade_target;                 /* PARK: the fade target before ours */
    struct timespec t_post;                  /* RT stamps; loader reports */
    double stage_ms;                         /* loader → loader, for the retire log */
} slot_load_job;
/* The job's value, beside it rather than in it: 128 KB, and BSS. */
static char slot_load_value[SHADOW_PARAM_VALUE_LEN];

static volatile int slot_load_running = 0;  /* loader thread is up */

/* True from the post until the old module (STAGED) or the parked instance
 * (PARK) is fully dealt with — so it includes the retire, whose dlclose holds
 * _dl_load_lock just as a dlopen does. */
int shadow_slot_load_busy(void) {
    return __atomic_load_n(&slot_load_job.state, __ATOMIC_ACQUIRE) != SLOT_LOAD_IDLE;
}

/* The slot a PARK job currently holds, or -1. While parked the slot was faded
 * out first, so the mixer passes nothing for it — not even Move's own track,
 * which would otherwise jump back in DRY halfway through a fade. */
int shadow_slot_load_parked_slot(void) {
    int st = __atomic_load_n(&slot_load_job.state, __ATOMIC_ACQUIRE);
    if (slot_load_job.kind != SLOT_LOAD_KIND_PARK) return -1;
    return (st == SLOT_LOAD_WORKING || st == SLOT_LOAD_DONE) ? slot_load_job.slot : -1;
}

static double slot_load_ms_since(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (double)(t1.tv_sec - t0->tv_sec) * 1000.0 +
           (double)(t1.tv_nsec - t0->tv_nsec) / 1e6;
}

/* LOADER THREAD, once per wake. */
static void shadow_slot_load_run(void) {
    int st = __atomic_load_n(&slot_load_job.state, __ATOMIC_ACQUIRE);

    if (st == SLOT_LOAD_RETIRING) {
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (shadow_chain_load_retire) shadow_chain_load_retire();
        double retire_ms = slot_load_ms_since(&t0);
        int slot = slot_load_job.slot;
        double stage_ms = slot_load_job.stage_ms;
        char key[SHADOW_PARAM_KEY_LEN];
        memcpy(key, slot_load_job.key, sizeof(key));
        __atomic_store_n(&slot_load_job.state, SLOT_LOAD_IDLE, __ATOMIC_RELEASE);
        unified_log("shim", LOG_LEVEL_INFO,
                    "slot-load: slot %d %s staged in %.1f ms, old module "
                    "retired in %.1f ms, all off the SPI callback", slot, key, stage_ms, retire_ms);
        return;
    }
    if (st != SLOT_LOAD_WORKING) return;

    double queued_ms = slot_load_ms_since(&slot_load_job.t_post);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (slot_load_job.kind == SLOT_LOAD_KIND_STAGED) {
        /* The live instance: the stage reads only its module_dir and host API,
         * both fixed at create, while the callback keeps rendering it. */
        shadow_chain_load_stage(slot_load_job.instance, slot_load_job.key, slot_load_value);
        slot_load_job.stage_ms = slot_load_ms_since(&t0);
        __atomic_store_n(&slot_load_job.state, SLOT_LOAD_DONE, __ATOMIC_RELEASE);
        return;   /* logged after the retire, with both numbers */
    }

    if (shadow_plugin_v2 && shadow_plugin_v2->set_param && slot_load_job.instance)
        shadow_plugin_v2->set_param(slot_load_job.instance,
                                    slot_load_job.key, slot_load_value);
    double load_ms = slot_load_ms_since(&t0);

    /* Copied out BEFORE the release: after it, RT may reuse the job. */
    int slot = slot_load_job.slot;
    char key[SHADOW_PARAM_KEY_LEN];
    memcpy(key, slot_load_job.key, sizeof(key));
    __atomic_store_n(&slot_load_job.state, SLOT_LOAD_DONE, __ATOMIC_RELEASE);

    /* This thread may log; the callback may not. */
    unified_log("shim", LOG_LEVEL_INFO,
                "slot-load: slot %d %s took %.1f ms off the SPI callback "
                "(queued %.1f ms, slot parked)", slot, key, load_ms, queued_ms);
}

void shadow_slot_load_start(void) {
    if (shim_slot_loader_start(shadow_slot_load_run))
        __atomic_store_n(&slot_load_running, 1, __ATOMIC_RELEASE);
    else
        unified_log("shim", LOG_LEVEL_ERROR,
                    "slot-load: no loader thread; slot module loads stay on the SPI callback");
}

/* RT. PARK FIRST, then publish to the loader: from the NULL store on, nothing
 * on the callback reaches the instance. */
static void shadow_slot_load_park_and_wake(void) {
    shadow_chain_slots[slot_load_job.slot].instance = NULL;
    __atomic_store_n(&slot_load_job.state, SLOT_LOAD_WORKING, __ATOMIC_RELEASE);
    shim_slot_loader_wake();
}

/*
 * RT. Take a load off the callback. Returns 1 if the request is now the
 * loader's (the caller must NOT answer it), 0 if the caller should fall back
 * to the synchronous write — no loader thread, or (impossible while the
 * channel is held, but cheap to refuse) one already in flight.
 */
static int shadow_slot_load_post(int slot, uint32_t req_id,
                                 const char *key, const char *value) {
    if (!__atomic_load_n(&slot_load_running, __ATOMIC_ACQUIRE)) return 0;
    if (shadow_slot_load_busy()) return 0;
    void *inst = shadow_chain_slots[slot].instance;
    if (!inst) return 0;

    int staged = slot_load_key_is_staged(key) &&
                 shadow_chain_load_stage && shadow_chain_load_swap_step &&
                 shadow_chain_load_retire;
    /* RE-PICKING THE SAME MODULE IS PARKED, not staged. Staging builds the new
     * instance while the old one lives, and some modules allow ONE per device
     * (JE-8086's pipeline flock refuses the second create_instance). The old
     * order — unload, then load — is what a reload of the same module needs. */
    if (staged && slot_load_key_is_synth_swap(key) &&
        shadow_plugin_v2 && shadow_plugin_v2->get_param) {
        char cur[128];
        int n = shadow_plugin_v2->get_param(inst, "synth_module", cur, sizeof(cur));
        if (n > 0 && n < (int)sizeof(cur)) {
            cur[n] = '\0';
            if (strcmp(cur, value) == 0) staged = 0;
        }
    }

    slot_load_job.kind = staged ? SLOT_LOAD_KIND_STAGED : SLOT_LOAD_KIND_PARK;
    slot_load_job.slot = slot;
    slot_load_job.req_id = req_id;
    slot_load_job.instance = inst;
    slot_load_job.fade_blocks = 0;
    slot_load_job.saved_fade_target = shadow_chain_slots[slot].fade.target;
    slot_load_job.stage_ms = 0.0;
    strncpy(slot_load_job.key, key, sizeof(slot_load_job.key) - 1);
    slot_load_job.key[sizeof(slot_load_job.key) - 1] = '\0';
    strncpy(slot_load_value, value, sizeof(slot_load_value) - 1);
    slot_load_value[sizeof(slot_load_value) - 1] = '\0';
    clock_gettime(CLOCK_MONOTONIC, &slot_load_job.t_post);

    if (staged) {
        /* NOT parked: the slot plays on, old module and all, while it stages. */
        __atomic_store_n(&slot_load_job.state, SLOT_LOAD_WORKING, __ATOMIC_RELEASE);
        shim_slot_loader_wake();
        return 1;
    }
    if (shadow_chain_slots[slot].fade.gain > 0.0f) {
        /* Audible: fade the slot out first, park when it is down. */
        shadow_chain_slots[slot].fade.target = 0.0f;
        __atomic_store_n(&slot_load_job.state, SLOT_LOAD_FADING, __ATOMIC_RELEASE);
        return 1;
    }
    shadow_slot_load_park_and_wake();
    return 1;
}

/* RT. Answer the request held since the post. */
static void shadow_slot_load_answer(shadow_param_t *shadow_param) {
    /* publish_response refuses a request_id that is not ours — but nothing
     * can have replaced it, since the channel was never released. */
    if (!shadow_param) return;
    shadow_param->error = 0;
    shadow_param->result_len = 0;
    shadow_param_publish_response(slot_load_job.req_id);
}

/*
 * RT, every frame, from the top of the param handler. Returns 1 while the
 * load's own request is still held (serve nothing this frame), 0 otherwise —
 * including during a STAGED retire, when the channel is free again and only a
 * second LOAD has to wait (see the handler).
 */
static int shadow_slot_load_tick(shadow_param_t *shadow_param) {
    int st = __atomic_load_n(&slot_load_job.state, __ATOMIC_ACQUIRE);
    if (st == SLOT_LOAD_IDLE || st == SLOT_LOAD_RETIRING) return 0;
    if (st == SLOT_LOAD_WORKING) return 1;
    int slot = slot_load_job.slot;

    if (st == SLOT_LOAD_FADING) {
        if (shadow_chain_slots[slot].fade.gain > 0.0f &&
            ++slot_load_job.fade_blocks <= SLOT_LOAD_FADE_MAX_BLOCKS)
            return 1;
        shadow_slot_load_park_and_wake();
        return 1;
    }

    /* SLOT_LOAD_DONE */
    if (slot_load_job.kind == SLOT_LOAD_KIND_STAGED) {
        /* Fade the outgoing module (only) out, then swap. 0 until it has. */
        if (!shadow_chain_load_swap_step(shadow_chain_slots[slot].instance, 0))
            return 1;
        shadow_slot_after_forwarded_write(slot, slot_load_job.key, slot_load_value);
        __atomic_store_n(&slot_load_job.state, SLOT_LOAD_RETIRING, __ATOMIC_RELEASE);
        shim_slot_loader_wake();
        shadow_slot_load_answer(shadow_param);
        return 0;
    }

    /* PARK: reinstall, restore the fade we took, then the same activation the
     * synchronous path runs (which may itself set the target to 1). */
    shadow_chain_slots[slot].instance = slot_load_job.instance;
    slot_load_job.instance = NULL;
    shadow_chain_slots[slot].fade.target = slot_load_job.saved_fade_target;
    shadow_slot_after_forwarded_write(slot, slot_load_job.key, slot_load_value);
    __atomic_store_n(&slot_load_job.state, SLOT_LOAD_IDLE, __ATOMIC_RELEASE);
    shadow_slot_load_answer(shadow_param);
    return 0;
}

void shadow_inprocess_handle_param_request(void) {
    /* FIRST, and unconditionally: a finished FX load is installed here because
     * this is the one chain-manager function the shim calls every SPI frame,
     * and the install must happen on the SPI thread — it is the only writer of
     * the live position structs, which is what lets every reader of them stay
     * unguarded. It is a handful of pointer stores; there is no request to
     * serve for it and nothing below may gate it. */
    shadow_fx_load_install_tick();

    shadow_param_t *shadow_param = host.shadow_param_ptr ? *host.shadow_param_ptr : NULL;
    if (!shadow_param) return;

    /* A slot module load in flight holds the channel: its request is answered
     * by this call on the frame the loader finishes, and nothing else is
     * served until then. See shadow_slot_load_post. */
    if (shadow_slot_load_tick(shadow_param)) return;

    /* Acquire-load pairs with shadow_ui's release-store of request_type, so
     * the trace context (and key/value) it wrote first are visible here. */
    uint8_t req_type = __atomic_load_n(&shadow_param->request_type, __ATOMIC_ACQUIRE);
    if (req_type == 0) return;
    /* A client has claimed the channel but has not finished filling in the
     * request. The key, slot and request_id are still whatever the PREVIOUS
     * request left there, so serving this would answer a garbage request —
     * and publish_response would then clear request_type, releasing a claim
     * its owner still believes it holds. Come back next frame. */
    if (req_type == SHADOW_PARAM_CLAIMED) return;
    /* A second LOAD waits out the first's tail (a STAGED job's retire, whose
     * dlclose still holds the loader). Left pending, served a frame later;
     * everything else is served as usual. */
    if (req_type == 1 && shadow_slot_load_busy() &&
        slot_load_key_is_async(shadow_param->key))
        return;
    uint32_t req_id = shadow_param->request_id;

    /* Span the actual servicing of this request (all return paths below),
     * correlated to the JS param.get span via the SHM-propagated context. */
    pserve_span_t _ps __attribute__((cleanup(pserve_emit))) =
        {0, 0, 0, 0, 0, {0, 0}, shadow_param, req_type};
    clock_gettime(CLOCK_MONOTONIC, &_ps.w0);
    if (atomic_load_explicit(&schwung_trace_on, memory_order_relaxed)) {
        static uint32_t s_pserve_nid = 0;       /* SPI thread only → no init race */
        if (!s_pserve_nid) s_pserve_nid = schwung_trace_intern("param.serve");
        _ps.nid       = s_pserve_nid;
        /* Both GET and SET now stamp trace context before the release-store
         * (shadow_set_param_common / js_shadow_get_param), and the test daemon
         * zeroes it, so every producer leaves these fields meaning what they
         * say. A 0/0 pair still mints a fresh root, which is what an untraced
         * or unstamped producer gets. (Before the SET path stamped, these held
         * a prior GET's context and had to be ignored on a SET to avoid a
         * phantom parent.) */
        _ps.trace_id  = shadow_param->trace_id;
        _ps.parent_id = shadow_param->parent_span_id;
        _ps.t0        = schwung_trace_now_ns();
        _ps.on        = 1;
    }

    /* Handle shim-specific params (jack:*, suspend_overtake, passthrough) */
    if (host.handle_param_special) {
        const char *key = shadow_param->key;
        if (strncmp(key, "jack:", 5) == 0 ||
            strcmp(key, "suspend_overtake") == 0 ||
            strcmp(key, "passthrough") == 0) {
            if (host.handle_param_special(req_type, req_id)) {
                shadow_param_publish_response(req_id);
                return;
            }
        }
    }

    /* ---- Scenes on a bus: "master_fx:scenes:<verb>", "send<N>:scenes:<verb>".
     * Ahead of the send route, which would take "send1:scenes:lock" for a
     * bus-level key, and of the master_fx route, which would take it for a
     * position. */
    if (scene_bus_route_request(shadow_param, req_type, req_id)) return;

    /* ---- Global send buses: "send<N>:fx<M>:<param>" and "send<N>:<param>" --
     *
     * Routed through send_fx_key.h with both caps passed in, so this handler
     * holds no copy of either and raising one widens it automatically. An
     * unmatched key falls THROUGH to the handlers below with nothing written —
     * the opposite of the master_fx block's else-branch, which assigns slot 0
     * and is why an out-of-range "fx5:cutoff" used to be written into a
     * different running module under a garbage key.
     *
     * SHAPE: `send<N>:fx<M>:module` loads and unloads a position, through the
     * same fx_slot_load_impl the Master FX loader uses. There are deliberately
     * no insert / remove / move verbs: a send position is emptied by writing
     * "" into it, exactly as a Master FX position is emptied by picking None,
     * and until a send editor offers reordering there is no permutation to get
     * wrong. `send<N>:fx<M>:name` stays read-only for the same reason
     * `master_fx:fxN:name` is — the identity is a consequence of the module
     * write, not a thing to assign. */
    {
        int send_idx = -1, send_fx = -1;
        const char *send_param = NULL;
        if (send_fx_route(shadow_param->key, SEND_BUSES, SEND_FX_SLOTS,
                          &send_idx, &send_fx, &send_param)) {
            int is_set = (req_type == 1);
            int handled = 1;

            if (send_fx < 0) {
                /* Bus-level keys. */
                char scene_t[8];
                snprintf(scene_t, sizeof(scene_t), "send%d", send_idx + 1);
                int scene_n = 0;
                if (!is_set && (!strncmp(send_param, "return:", 7) || !strncmp(send_param, "to_send2:", 9)) &&
                    (scene_n = scene_host_view(scene_t, send_param, shadow_param->value,
                                               SHADOW_PARAM_VALUE_LEN)) >= 0) {
                    shadow_param->error = 0;
                    shadow_param->result_len = scene_n;
                    shadow_param_publish_response(req_id);
                    return;
                }
                if ((strcmp(send_param, "return") == 0 || strcmp(send_param, "to_send2") == 0) &&
                    (is_set ? shadow_scene_host_edit_write(scene_t, send_param, shadow_param->value)
                            : (scene_n = shadow_scene_host_read(scene_t, send_param, shadow_param->value,
                                                                SHADOW_PARAM_VALUE_LEN)) >= 0)) {
                    /* Armed: a lock, and its read answers the lock. */
                    shadow_param->error = 0;
                    shadow_param->result_len = is_set ? 0 : scene_n;
                } else if (strcmp(send_param, "return") == 0) {
                    if (is_set) {
                        shadow_scene_host_note_write(scene_t, send_param, shadow_param->value);
                        int v = atoi(shadow_param->value);
                        if (v < 0) v = 0;
                        if (v > BUS_MIX_SEND_LEVEL_MAX) v = BUS_MIX_SEND_LEVEL_MAX;
                        shadow_send_return_level[send_idx] = v;
                        shadow_param->error = 0;
                        shadow_param->result_len = 0;
                    } else {
                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d",
                                 shadow_send_return_level[send_idx]);
                        shadow_param->error = 0;
                        shadow_param->result_len = strlen(shadow_param->value);
                    }
                } else if (send_idx == 0 && strcmp(send_param, "to_send2") == 0) {
                    if (is_set) shadow_scene_host_note_write(scene_t, send_param, shadow_param->value);
                    /* The A->B feed, named from its SOURCE end because that is
                     * where it is taken — post send A's chain, at A's return
                     * level. The _Static_assert beside the mix-path special
                     * case is what stops this key quietly meaning something
                     * else if SEND_BUSES is ever raised past two. */
                    if (is_set) {
                        int v = atoi(shadow_param->value);
                        if (v < 0) v = 0;
                        if (v > BUS_MIX_SEND_LEVEL_MAX) v = BUS_MIX_SEND_LEVEL_MAX;
                        shadow_send_a_to_b = v;
                        shadow_param->error = 0;
                        shadow_param->result_len = 0;
                    } else {
                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d",
                                 shadow_send_a_to_b);
                        shadow_param->error = 0;
                        shadow_param->result_len = strlen(shadow_param->value);
                    }
                } else if (strcmp(send_param, "fx_count") == 0) {
                    /* A send publishes no dynamic length -- its chain is the
                     * full array with holes -- but the editor asks, so answer
                     * the cap rather than let the key fall through unserved and
                     * be read as a failure. Read-only, as the master's is. */
                    if (is_set) {
                        shadow_param->error = 14;
                        shadow_param->result_len = -1;
                    } else {
                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d",
                                 SEND_FX_SLOTS);
                        shadow_param->error = 0;
                        shadow_param->result_len = strlen(shadow_param->value);
                    }
                } else if (strcmp(send_param, "fx:insert") == 0 ||
                           strcmp(send_param, "fx:remove") == 0 ||
                           strcmp(send_param, "fx:move") == 0) {
                    /* THE SHAPE VERBS, spelled and behaving exactly as the
                     * master's so the editor's one shared emitter differs
                     * between the two targets only in the prefix its key()
                     * adds. Ids are 1-BASED on the wire; the C is 0-based.
                     *
                     * Refused (error 15), never queued, while a staged load is
                     * in flight: a permutation moves the positions a staged
                     * realisation is stamped against, so the install would put
                     * the incoming module wherever the shift had left that
                     * index. Same rule, same code, as the master block. */
                    if (!is_set) {
                        shadow_param->error = 14;
                        shadow_param->result_len = -1;
                    } else if (shadow_fx_load_any_in_flight()) {
                        shadow_param->error = 15;
                        shadow_param->result_len = 0;
                    } else {
                        int ok = 0;
                        if (send_param[3] == 'm') {          /* fx:move */
                            const char *arrow = strchr(shadow_param->value, '>');
                            if (arrow) {
                                int from = atoi(shadow_param->value);
                                int to = atoi(arrow + 1);
                                if (from >= 1 && to >= 1) {
                                    ok = shadow_send_fx_move(send_idx, from - 1, to - 1);
                                }
                            }
                        } else {
                            int at = atoi(shadow_param->value);
                            if (at >= 1) {
                                ok = (send_param[3] == 'i')
                                     ? shadow_send_fx_insert(send_idx, at - 1)
                                     : shadow_send_fx_remove(send_idx, at - 1);
                            }
                        }
                        shadow_param->error = ok ? 0 : 15;
                        shadow_param->result_len = 0;
                    }
                } else if (strcmp(send_param, "modules") == 0) {
                    /* The whole send chain's ids and paths in ONE answer, the
                     * same shape and the same serializer as master_fx:modules.
                     *
                     * THE SHIM SAYS WHAT IS LOADED, and it says it once. The
                     * Master FX in-file mirror never saw a write made straight
                     * to the shim — an overtake tool, a Remote UI client — and
                     * wrote {} over it, losing the whole master chain on the
                     * next boot. A send chain is written to by exactly the same
                     * routes, so it gets exactly the same answer.
                     *
                     * Positional and never compacted: entry i IS position i,
                     * holes included. Read-only, because what is loaded is a
                     * consequence of the module writes. */
                    if (is_set) {
                        shadow_param->error = 14;
                        shadow_param->result_len = -1;
                    } else {
                        size_t len = 0;
                        int ok = master_fx_snapshot_begin(shadow_param->value,
                                                          SHADOW_PARAM_VALUE_LEN, &len);
                        for (int i = 0; ok && i < SEND_FX_SLOTS; i++) {
                            /* Through the pending namer, so a position mid-load
                             * is reported as the module it is BECOMING. Naming
                             * the outgoing one puts the previous module back in
                             * the state file on the very next autosave, which
                             * is the shape of the bug reported from hardware. */
                            int f = shadow_fx_load_flat_send(send_idx, i);
                            ok = master_fx_snapshot_append(shadow_param->value,
                                                           SHADOW_PARAM_VALUE_LEN, &len, i,
                                                           shadow_fx_load_pending_name(f, 0),
                                                           shadow_fx_load_pending_name(f, 1));
                        }
                        if (ok) ok = master_fx_snapshot_end(shadow_param->value,
                                                            SHADOW_PARAM_VALUE_LEN, &len);
                        if (ok) {
                            shadow_param->error = 0;
                            shadow_param->result_len = (int)len;
                        } else {
                            /* Refuse rather than truncate. A short array parses
                             * fine and reads as "these positions are empty",
                             * which is the erase this path exists to prevent. */
                            shadow_param->value[0] = '\0';
                            shadow_param->error = 12;
                            shadow_param->result_len = -1;
                        }
                    }
                } else {
                    handled = 0;
                }
            } else {
                master_fx_slot_t *sfx = &shadow_send_fx_slots[send_idx][send_fx];
                /* Where this position is in the async loader. A module write is
                 * accepted and served later (see shadow_fx_load_request), so
                 * every other key has to be able to say "not yet" rather than
                 * describe the outgoing module as though it were the incoming
                 * one. */
                const int send_flat = shadow_fx_load_flat_send(send_idx, send_fx);
                const int send_lstate = shadow_fx_load_state(send_flat);

                if (strcmp(send_param, "bypassed") == 0) {
                    /* Host-side at the render loop, exactly as Master FX does
                     * it, so the key never reaches the sub-plugin. */
                    if (is_set) {
                        sfx->bypassed = (shadow_param->value[0] &&
                                         atoi(shadow_param->value)) ? 1 : 0;
                        shadow_param->error = 0;
                        shadow_param->result_len = 0;
                    } else {
                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d",
                                 sfx->bypassed ? 1 : 0);
                        shadow_param->error = 0;
                        shadow_param->result_len = strlen(shadow_param->value);
                    }
                } else if (strcmp(send_param, "is_loading") == 0 ||
                           strcmp(send_param, "load_error") == 0) {
                    /* THE THREE STATES, and the reason the load had to move off
                     * the callback rather than merely get faster: a failed load
                     * must not look like one still running, and neither may look
                     * like a module that is there. The component entry gate
                     * (src/shared/component_load_gate.mjs) already holds on an
                     * exact "1" from is_loading; load_error is what turns the
                     * hold into a report instead of a wait that never ends.
                     *
                     * Answered HERE and never delegated to the plugin: a
                     * position mid-load has no plugin to ask. */
                    if (is_set) {
                        shadow_param->error = 14;
                        shadow_param->result_len = -1;
                    } else {
                        int on = (send_param[0] == 'i')
                                 ? (send_lstate == FX_LOAD_LOADING)
                                 : (send_lstate == FX_LOAD_FAILED);
                        shadow_param->value[0] = on ? '1' : '0';
                        shadow_param->value[1] = '\0';
                        shadow_param->error = 0;
                        shadow_param->result_len = 1;
                    }
                } else if (strcmp(send_param, "module") == 0 ||
                           strcmp(send_param, "name") == 0) {
                    if (is_set) {
                        if (send_param[0] == 'm') {
                            /* An empty value unloads, which is how the editor
                             * spells None — see the loader.
                             *
                             * ACCEPTED, NOT LOADED. This is the SPI callback,
                             * so the dlopen happens on the worker; error 0 here
                             * means the request was taken, and `is_loading`
                             * above is what says whether it has landed. Error 7
                             * is kept for a request that can never be served —
                             * the same code master_fx:fxN:module answers with,
                             * so one shared emitter still reports one thing. */
                            int r = shadow_fx_load_request(send_flat,
                                                           shadow_param->value);
                            shadow_param->error = (r == 0) ? 0 : 7;
                            shadow_param->result_len = 0;
                        } else {
                            /* :name is READ-ONLY, as master_fx:fxN:name is. */
                            shadow_param->error = 14;
                            shadow_param->result_len = -1;
                        }
                    } else {
                        /* The module ARRIVING, not the one on its way out and
                         * not "" — see shadow_fx_load_pending_name and the
                         * comment on fx_load_req_t::req_id. */
                        const char *v = shadow_fx_load_pending_name(
                            send_flat, send_param[0] == 'm');
                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%s", v);
                        shadow_param->error = 0;
                        shadow_param->result_len = strlen(shadow_param->value);
                    }
                } else if (send_lstate == FX_LOAD_LOADING) {
                    /* Everything else, while the module is arriving: SERVED AND
                     * EMPTY. Not null — the channel answered — and not the
                     * outgoing module's value, which is what would let a stale
                     * contract be believed and latched. */
                    shadow_param->value[0] = '\0';
                    shadow_param->error = 0;
                    shadow_param->result_len = 0;
                } else if (!is_set && strcmp(send_param, "chain_params") == 0) {
                    /* The knob grid's param metadata, asked of the plugin first
                     * and answered from the module.json snapshot when it has
                     * none — the same order master_fx:fxN:chain_params uses,
                     * because the editor is the same editor.
                     *
                     * chain_params_cache IS guarded here (chain_params_cached &&
                     * chain_params_cache && chain_params_cache[0]) for the same
                     * reason it is on the Master FX path: no position can be
                     * loaded while its buffer is missing (the loader refuses)
                     * and chain_params_cached is only ever set by that loader —
                     * so the guard is defensive, not load-bearing, but it stays. */
                    if (sfx->api && sfx->instance && sfx->api->get_param) {
                        int len = sfx->api->get_param(sfx->instance, "chain_params",
                                                      shadow_param->value,
                                                      SHADOW_PARAM_VALUE_LEN);
                        if (len > 2) {
                            shadow_param->error = 0;
                            shadow_param->result_len = len;
                            shadow_param_publish_response(req_id);
                            return;
                        }
                    }
                    if (sfx->chain_params_cached && sfx->chain_params_cache &&
                        sfx->chain_params_cache[0]) {
                        int len = (int)strlen(sfx->chain_params_cache);
                        if (len < SHADOW_PARAM_VALUE_LEN - 1) {
                            memcpy(shadow_param->value, sfx->chain_params_cache, len + 1);
                            shadow_param->error = 0;
                            shadow_param->result_len = len;
                            shadow_param_publish_response(req_id);
                            return;
                        }
                    }
                    /* "[]" is SERVED-BUT-EMPTY, not a failed read — an empty
                     * position has no params and that is a real answer. */
                    shadow_param->value[0] = '[';
                    shadow_param->value[1] = ']';
                    shadow_param->value[2] = '\0';
                    shadow_param->error = 0;
                    shadow_param->result_len = 2;
                } else if (!is_set && strcmp(send_param, "ui_hierarchy") == 0) {
                    /* The knob grid's level/widget contract, sourced exactly as
                     * master_fx:fxN:ui_hierarchy is — plugin first, then the
                     * module.json snapshot. Without this branch the read fell
                     * through to the generic plugin passthrough below, which an
                     * audio-FX DSP answers with -1 (the hierarchy lives in
                     * module.json, not the plugin), so the send served "" and
                     * the editor planned no pages: the "can't load UI on a send"
                     * report. The fallback shared with Master FX is what fixes
                     * it. */
                    fx_slot_serve_ui_hierarchy(sfx, shadow_param);
                } else if (sfx->instance && sfx->api) {
                    if (is_set) {
                        if (shadow_scene_bus_edit_write(send_idx + 1, send_fx, send_param,
                                                        shadow_param->value)) {
                            shadow_param->error = 0;     /* armed: became a lock */
                            shadow_param->result_len = 0;
                        } else if (sfx->api->set_param) {
                            sfx->api->set_param(sfx->instance, send_param,
                                                shadow_param->value);
                            shadow_scene_bus_note_write(send_idx + 1, send_fx, send_param,
                                                        shadow_param->value);
                            shadow_param->error = 0;
                            shadow_param->result_len = 0;
                        } else {
                            shadow_param->error = 14;
                            shadow_param->result_len = -1;
                        }
                    } else {
                        /* `<param>:base` is the knob -- what a save reads --
                         * even armed, when the plain read answers the lock. */
                        char base_param[64];
                        const int is_base = mfx_param_strip_suffix(send_param, ":base", base_param,
                                                                   sizeof(base_param));
                        const char *read_param = is_base ? base_param : send_param;
                        int n = is_base
                            ? shadow_scene_bus_read_base(send_idx + 1, send_fx, base_param,
                                                         shadow_param->value, SHADOW_PARAM_VALUE_LEN)
                            : shadow_scene_bus_read(send_idx + 1, send_fx, send_param,
                                                    shadow_param->value, SHADOW_PARAM_VALUE_LEN);
                        const int is_state = strcmp(send_param, "state") == 0;
                        if (is_state) shadow_scene_bus_state_begin(send_idx + 1, send_fx);
                        if (n < 0)
                            n = sfx->api->get_param
                              ? sfx->api->get_param(sfx->instance, read_param,
                                                    shadow_param->value,
                                                    SHADOW_PARAM_VALUE_LEN)
                              : -1;
                        if (is_state) shadow_scene_bus_state_end(send_idx + 1, send_fx);
                        if (n >= 0) {
                            shadow_param->error = 0;
                            shadow_param->result_len = (int)strlen(shadow_param->value);
                        } else {
                            /* Served, produced nothing. "" is a real answer and
                             * must not be confused with a read that never
                             * completed — see the three-answer rule. */
                            shadow_param->value[0] = '\0';
                            shadow_param->error = 0;
                            shadow_param->result_len = 0;
                        }
                    }
                } else {
                    /* An empty position. Answer emptily rather than reach into
                     * a NULL instance. */
                    shadow_param->value[0] = '\0';
                    shadow_param->error = 0;
                    shadow_param->result_len = 0;
                }
            }

            if (handled) {
                shadow_param_publish_response(req_id);
                return;
            }
        }
    }

    /* Handle master FX chain params */
    if (strncmp(shadow_param->key, "master_fx:", 10) == 0) {
        const char *fx_key = shadow_param->key + 10;

        /* Handle master FX LFO params: master_fx:lfo1:*, master_fx:lfo2:* */
        if (strncmp(fx_key, "lfo1:", 5) == 0 || strncmp(fx_key, "lfo2:", 5) == 0) {
            int lfo_idx = (fx_key[3] == '1') ? 0 : 1;
            const char *lfo_param = fx_key + 5;
            lfo_state_t *lfo = &shadow_master_fx_lfos[lfo_idx];
            char scene_t[12];
            snprintf(scene_t, sizeof(scene_t), "mfx_lfo%d", lfo_idx + 1);
            const int scene_f = mfx_lfo_field_index(lfo_param);
            const int scene_driven = scene_f >= 0 && mfx_lfo_scene[lfo_idx][scene_f].on;
            float scene_morph = 0.0f;
            if (scene_driven) scene_morph = mfx_lfo_field_get(lfo, scene_f);
            /* The field a scene drives holds the MORPH: a save must see the
             * user's value, so those go back in for the config read only. */
            float scene_held[8];
            const int scene_is_config = (req_type == 2 && strcmp(lfo_param, "config") == 0);
            if (scene_is_config) {
                for (int f = 0; f < 8; f++) {
                    scene_held[f] = mfx_lfo_field_get(lfo, f);
                    if (mfx_lfo_scene[lfo_idx][f].on) mfx_lfo_field_put(lfo, f, mfx_lfo_scene[lfo_idx][f].base);
                }
            }

            int scene_view_n;
            if (req_type == 2 &&
                (scene_view_n = scene_host_view(scene_t, lfo_param, shadow_param->value,
                                                SHADOW_PARAM_VALUE_LEN)) >= 0) {
                shadow_param->error = 0;
                shadow_param->result_len = scene_view_n;
            } else if (req_type == 1 && shadow_scene_host_edit_write(scene_t, lfo_param, shadow_param->value)) {
                /* Armed: a scene lock, not a change. */
                shadow_param->error = 0;
                shadow_param->result_len = 0;
            } else if (req_type == 2 &&
                       shadow_scene_host_read(scene_t, lfo_param, shadow_param->value, SHADOW_PARAM_VALUE_LEN) >= 0) {
                shadow_param->error = 0;
                shadow_param->result_len = strlen(shadow_param->value);
            } else if (req_type == 2 && scene_driven) {
                snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%.2f", mfx_lfo_scene[lfo_idx][scene_f].base);
                shadow_param->error = 0;
                shadow_param->result_len = strlen(shadow_param->value);
            } else if (req_type == 1) {  /* SET */
                /* A live turn on a field a scene drives: anchor it. */
                if (scene_driven) shadow_scene_host_note_write(scene_t, lfo_param, shadow_param->value);
                if (strcmp(lfo_param, "enabled") == 0) {
                    lfo->enabled = atoi(shadow_param->value);
                    if (lfo->enabled) {
                        if (lfo->rate_hz < 0.1f) lfo->rate_hz = 1.0f;
                        if (lfo->depth == 0.0f && !lfo->target[0] && !lfo->param[0]) {
                            lfo->depth = 0.5f;
                        }
                    }
                } else if (strcmp(lfo_param, "shape") == 0) {
                    lfo->shape = atoi(shadow_param->value);
                    if (lfo->shape < 0) lfo->shape = 0;
                    if (lfo->shape >= LFO_NUM_SHAPES) lfo->shape = LFO_NUM_SHAPES - 1;
                } else if (strcmp(lfo_param, "rate_hz") == 0) {
                    lfo->rate_hz = strtof(shadow_param->value, NULL);
                    if (lfo->rate_hz < 0.1f) lfo->rate_hz = 0.1f;
                    if (lfo->rate_hz > 20.0f) lfo->rate_hz = 20.0f;
                } else if (strcmp(lfo_param, "rate_div") == 0) {
                    lfo->rate_div = atoi(shadow_param->value);
                    if (lfo->rate_div < 0) lfo->rate_div = 0;
                    if (lfo->rate_div >= LFO_NUM_DIVISIONS) lfo->rate_div = LFO_NUM_DIVISIONS - 1;
                } else if (strcmp(lfo_param, "sync") == 0) {
                    lfo->sync = atoi(shadow_param->value);
                    if (lfo->sync && lfo->rate_div == 0) lfo->rate_div = 15;  /* Default to 1/1 */
                } else if (strcmp(lfo_param, "depth") == 0) {
                    lfo->depth = strtof(shadow_param->value, NULL);
                    if (lfo->depth < -1.0f) lfo->depth = -1.0f;
                    if (lfo->depth > 1.0f) lfo->depth = 1.0f;
                } else if (strcmp(lfo_param, "polarity") == 0) {
                    lfo->bipolar = atoi(shadow_param->value) ? 1 : 0;
                } else if (strcmp(lfo_param, "phase_offset") == 0) {
                    lfo->phase_offset = strtof(shadow_param->value, NULL);
                    if (lfo->phase_offset < 0.0f) lfo->phase_offset = 0.0f;
                    if (lfo->phase_offset > 1.0f) lfo->phase_offset = 1.0f;
                } else if (strcmp(lfo_param, "target") == 0) {
                    strncpy(lfo->target, shadow_param->value, sizeof(lfo->target) - 1);
                    lfo->target[sizeof(lfo->target) - 1] = '\0';
                    mfx_lfo_base_valid[lfo_idx] = 0;  /* Re-snapshot base */
                } else if (strcmp(lfo_param, "target_param") == 0) {
                    strncpy(lfo->param, shadow_param->value, sizeof(lfo->param) - 1);
                    lfo->param[sizeof(lfo->param) - 1] = '\0';
                    mfx_lfo_base_valid[lfo_idx] = 0;  /* Re-snapshot base */
                }
                if (scene_driven) {
                    /* The user's turn is the new BASE; the field keeps the
                     * morph, which the next frame re-derives from it. */
                    mfx_lfo_scene[lfo_idx][scene_f].base = mfx_lfo_field_get(lfo, scene_f);
                    mfx_lfo_field_put(lfo, scene_f, scene_morph);
                }
                shadow_param->error = 0;
                shadow_param->result_len = 0;
            } else if (req_type == 2) {  /* GET */
                char result[256] = {0};
                if (strcmp(lfo_param, "enabled") == 0) {
                    snprintf(result, sizeof(result), "%d", lfo->enabled);
                } else if (strcmp(lfo_param, "shape") == 0) {
                    snprintf(result, sizeof(result), "%d", lfo->shape);
                } else if (strcmp(lfo_param, "rate_hz") == 0) {
                    snprintf(result, sizeof(result), "%.2f", lfo->rate_hz);
                } else if (strcmp(lfo_param, "rate_div") == 0) {
                    snprintf(result, sizeof(result), "%d", lfo->rate_div);
                } else if (strcmp(lfo_param, "sync") == 0) {
                    snprintf(result, sizeof(result), "%d", lfo->sync);
                } else if (strcmp(lfo_param, "depth") == 0) {
                    snprintf(result, sizeof(result), "%.2f", lfo->depth);
                } else if (strcmp(lfo_param, "polarity") == 0) {
                    snprintf(result, sizeof(result), "%d", lfo->bipolar);
                } else if (strcmp(lfo_param, "phase_offset") == 0) {
                    snprintf(result, sizeof(result), "%.2f", lfo->phase_offset);
                } else if (strcmp(lfo_param, "target") == 0) {
                    snprintf(result, sizeof(result), "%s", lfo->target);
                } else if (strcmp(lfo_param, "target_param") == 0) {
                    snprintf(result, sizeof(result), "%s", lfo->param);
                } else if (strcmp(lfo_param, "config") == 0) {
                    snprintf(result, sizeof(result),
                        "{\"enabled\":%d,\"shape\":%d,\"rate_hz\":%.2f,\"rate_div\":%d,"
                        "\"sync\":%d,\"depth\":%.2f,\"polarity\":%d,\"phase_offset\":%.2f,"
                        "\"target\":\"%s\",\"target_param\":\"%s\","
                        "\"division_table_version\":%d}",
                        lfo->enabled, lfo->shape, lfo->rate_hz, lfo->rate_div,
                        lfo->sync, lfo->depth, lfo->bipolar, lfo->phase_offset,
                        lfo->target, lfo->param, LFO_NUM_DIVISIONS);
                }
                strncpy(shadow_param->value, result, SHADOW_PARAM_VALUE_LEN - 1);
                shadow_param->value[SHADOW_PARAM_VALUE_LEN - 1] = '\0';
                shadow_param->error = 0;
                shadow_param->result_len = strlen(result);
            }
            if (scene_is_config)
                for (int f = 0; f < 8; f++) mfx_lfo_field_put(lfo, f, scene_held[f]);
            shadow_param_publish_response(req_id);
            return;
        }

        int mfx_slot = -1;
        int has_slot_prefix = 0;
        const char *param_key = fx_key;

        /* Parse slot prefix. Cap-derived via master_fx_key.h — read the
         * else-branch before touching this.
         *
         * Unlike the web set-ring path above, an unmatched key here is NOT
         * dropped: it falls through to slot 0 with the whole key as its param
         * name, because the un-prefixed master_fx:* keys (lfo*, specials,
         * resample_bridge) legitimately land there. That makes an out-of-range
         * "fx5:cutoff" a MISROUTE rather than a no-op — it would be written
         * into whatever module is running in slot 0, under a garbage key. That
         * is why the range must come from MASTER_FX_SLOTS and not from a
         * hand-written ladder that a cap raise leaves behind. */
        has_slot_prefix = master_fx_route_param_key(fx_key, MASTER_FX_SLOTS,
                                                    &mfx_slot, &param_key);
        if (!has_slot_prefix) { mfx_slot = 0; param_key = fx_key; }

        /* Delegate shim-specific params (resample_bridge, link_audio_*, jack:*, suspend_overtake) */
        if (!has_slot_prefix && host.handle_param_special) {
            if (strcmp(param_key, "resample_bridge") == 0 ||
                strcmp(param_key, "link_audio_routing") == 0 ||
                strcmp(param_key, "link_audio_publish") == 0 ||
                strcmp(param_key, "latency_comp_enabled") == 0 ||
                strcmp(param_key, "system_link_enabled") == 0 ||
                strcmp(param_key, "usbc_out_persist") == 0 ||
                strcmp(param_key, "usbc_out_source") == 0 ||
                strcmp(param_key, "midi_channel") == 0 ||
                strcmp(param_key, "skipback_save") == 0 ||
                strcmp(param_key, "filter") == 0 ||
                strncmp(param_key, "jack:", 5) == 0 ||
                strcmp(param_key, "suspend_overtake") == 0) {
                if (host.handle_param_special(req_type, req_id)) {
                    shadow_param_publish_response(req_id);
                    return;
                }
            }
        }

        master_fx_slot_t *mfx = &shadow_master_fx_slots[mfx_slot];

        /* Bypass: handled host-side at the MFX render loop. Caught before the
         * generic plugin set_param/get_param dispatch so the key never reaches
         * the sub-plugin (which doesn't know about it). */
        if (has_slot_prefix && strcmp(param_key, "bypassed") == 0) {
            if (req_type == 1) {  /* SET */
                mfx->bypassed = (shadow_param->value[0] && atoi(shadow_param->value)) ? 1 : 0;
                shadow_param->error = 0;
                shadow_param->result_len = 0;
            } else if (req_type == 2) {  /* GET */
                snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d", mfx->bypassed ? 1 : 0);
                shadow_param->error = 0;
                shadow_param->result_len = strlen(shadow_param->value);
            }
            shadow_param_publish_response(req_id);
            return;
        }

        /* ---- Where this position is in the async loader ---------------------
         *
         * The mirror of the send block above, key for key, because the editor
         * is the same editor. `module` writes are ACCEPTED and served on the
         * worker (shadow_fx_load_request), so while one is in flight this
         * position must not describe the module that is on its way OUT: a
         * named module with a hierarchy is what makes the component entry gate
         * open an editor for the wrong contract, and then latch it. */
        if (has_slot_prefix) {
            const int mfx_flat = shadow_fx_load_flat_master(mfx_slot);
            const int mfx_lstate = shadow_fx_load_state(mfx_flat);
            int is_state_key = (strcmp(param_key, "is_loading") == 0 ||
                                strcmp(param_key, "load_error") == 0);
            if (is_state_key) {
                if (req_type == 1) {
                    shadow_param->error = 14;
                    shadow_param->result_len = -1;
                } else {
                    int on = (param_key[0] == 'i')
                             ? (mfx_lstate == FX_LOAD_LOADING)
                             : (mfx_lstate == FX_LOAD_FAILED);
                    shadow_param->value[0] = on ? '1' : '0';
                    shadow_param->value[1] = '\0';
                    shadow_param->error = 0;
                    shadow_param->result_len = 1;
                }
                shadow_param_publish_response(req_id);
                return;
            }
            if (mfx_lstate == FX_LOAD_LOADING) {
                int is_name = (strcmp(param_key, "name") == 0);
                int is_module = (strcmp(param_key, "module") == 0);
                /* A module write is the one thing that may still LAND mid-load:
                 * it replaces the request. */
                if (!(req_type == 1 && is_module)) {
                    if (req_type == 2 && (is_name || is_module)) {
                        /* The module ARRIVING — see shadow_fx_load_pending_name. */
                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%s",
                                 shadow_fx_load_pending_name(mfx_flat, is_module));
                        shadow_param->result_len = strlen(shadow_param->value);
                    } else {
                        /* Everything else: SERVED AND EMPTY. Not null — the
                         * channel answered — and not the outgoing module's
                         * value, which is a contract that would be believed
                         * and then latched. */
                        shadow_param->value[0] = '\0';
                        shadow_param->result_len = 0;
                    }
                    shadow_param->error = 0;
                    shadow_param_publish_response(req_id);
                    return;
                }
            }
        }

        /* ---- Shape: the length, and the three verbs that change it ----------
         *
         * Spelled to match the slot chain's `fx:insert` / `fx:remove` /
         * `fx:move` / `fx_count` byte for byte, so the editor's one shared
         * emitter differs between the two targets only in the `master_fx:`
         * prefix its key() adds. A separate spelling here is how the two
         * editors drift apart, which is the whole point of this work.
         *
         * Ids are 1-BASED on the wire, matching "fx1".."fx8"; the C below is
         * 0-based. Caught before the generic dispatch so the key can never
         * reach a sub-plugin, and gated on !has_slot_prefix so a module that
         * happens to expose a param called "insert" is unaffected. */
        if (!has_slot_prefix) {
            int is_count  = (strcmp(param_key, "fx_count") == 0);
            int is_insert = (strcmp(param_key, "fx:insert") == 0);
            int is_remove = (strcmp(param_key, "fx:remove") == 0);
            int is_move   = (strcmp(param_key, "fx:move") == 0);

            if (is_count) {
                if (req_type == 2) {  /* GET */
                    snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d",
                             shadow_master_fx_count());
                    shadow_param->error = 0;
                    shadow_param->result_len = strlen(shadow_param->value);
                } else {
                    /* Read-only: the count is a consequence of the verbs, and
                     * a writable length could name a position past what is
                     * loaded, or hide one that is. */
                    shadow_param->error = 14;
                    shadow_param->result_len = -1;
                }
                shadow_param_publish_response(req_id);
                return;
            }

            /* The whole chain's ids and paths in ONE answer.
             *
             * The alternative the saver used first was `fxN:name` and
             * `fxN:module` per position: 8 + N round trips at ~2.8ms, landing
             * on the autosave frame. It also made the id and the path two
             * independent reads, and a state file that pairs one position's id
             * with another's path restores the wrong module without a word —
             * the boot loader parses module_path and never reads module_id.
             *
             * Read-only for the same reason fx_count is: what is loaded is a
             * consequence of the module writes, not a thing to assign. */
            if (strcmp(param_key, "modules") == 0) {
                if (req_type == 2) {  /* GET */
                    size_t len = 0;
                    int ok = master_fx_snapshot_begin(shadow_param->value,
                                                      SHADOW_PARAM_VALUE_LEN, &len);
                    for (int i = 0; ok && i < MASTER_FX_SLOTS; i++) {
                        /* module_id / module_path UNGATED, exactly as fxN:name
                         * and fxN:module answer them — slot_unload clears both,
                         * so `instance` adds nothing here except a second
                         * definition of "loaded" that could drift from theirs. */
                        int f = shadow_fx_load_flat_master(i);
                        ok = master_fx_snapshot_append(shadow_param->value,
                                                       SHADOW_PARAM_VALUE_LEN, &len, i,
                                                       shadow_fx_load_pending_name(f, 0),
                                                       shadow_fx_load_pending_name(f, 1));
                    }
                    if (ok) ok = master_fx_snapshot_end(shadow_param->value,
                                                        SHADOW_PARAM_VALUE_LEN, &len);
                    if (ok) {
                        shadow_param->error = 0;
                        shadow_param->result_len = (int)len;
                    } else {
                        /* Refuse rather than truncate. A short array parses
                         * fine and reads as "these positions are empty", which
                         * is the erase this whole path exists to prevent. */
                        shadow_param->value[0] = '\0';
                        shadow_param->error = 12;
                        shadow_param->result_len = -1;
                    }
                } else {
                    shadow_param->error = 14;
                    shadow_param->result_len = -1;
                }
                shadow_param_publish_response(req_id);
                return;
            }

            if (is_insert || is_remove || is_move) {
                if (req_type != 1) {  /* GET */
                    shadow_param->error = 14;
                    shadow_param->result_len = -1;
                    shadow_param_publish_response(req_id);
                    return;
                }
                /* A PERMUTATION MOVES THE POSITIONS a staged realisation is
                 * stamped against, so it cannot run while one is in flight —
                 * the install would put the incoming module wherever the shift
                 * had left that index. Refused (error 15) rather than queued:
                 * the editor already reports a refused verb, and a queued one
                 * would reorder a chain the user has since changed. */
                int ok = 0;
                if (shadow_fx_load_any_in_flight()) {
                    shadow_param->error = 15;
                    shadow_param->result_len = 0;
                    shadow_param_publish_response(req_id);
                    return;
                }
                if (is_move) {
                    /* "1>3" — one write, because two (remove then insert)
                     * would be two permutations with a torn chain between
                     * them, audible on the SPI callback. */
                    const char *arrow = strchr(shadow_param->value, '>');
                    if (arrow) {
                        int from = atoi(shadow_param->value);
                        int to = atoi(arrow + 1);
                        if (from >= 1 && to >= 1) {
                            ok = shadow_master_fx_move(from - 1, to - 1);
                        }
                    }
                } else {
                    int at = atoi(shadow_param->value);
                    if (at >= 1) {
                        ok = is_insert ? shadow_master_fx_insert(at - 1)
                                       : shadow_master_fx_remove(at - 1);
                    }
                }
                shadow_param->error = ok ? 0 : 15;
                shadow_param->result_len = 0;
                shadow_param_publish_response(req_id);
                return;
            }
        }

        if (req_type == 1) {  /* SET */
            if (strcmp(param_key, "module") == 0) {
                /* ACCEPTED, NOT LOADED — see the send block and
                 * shadow_fx_load_request. This handler runs on the SPI
                 * callback; the dlopen does not. Error 7 stays for a request
                 * that can never be served. */
                int result = shadow_fx_load_request(
                    shadow_fx_load_flat_master(mfx_slot), shadow_param->value);
                shadow_param->error = (result == 0) ? 0 : 7;
                shadow_param->result_len = 0;
            } else if (strcmp(param_key, "param") == 0 && mfx->api && mfx->instance) {
                char *eq = strchr(shadow_param->value, '=');
                if (eq && mfx->api->set_param) {
                    *eq = '\0';
                    if (!shadow_scene_bus_edit_write(0, mfx_slot, shadow_param->value, eq + 1)) {
                        mfx->api->set_param(mfx->instance, shadow_param->value, eq + 1);
                        mfx_lfo_update_base_from_set_param(mfx_slot, shadow_param->value, eq + 1);
                        shadow_scene_bus_note_write(0, mfx_slot, shadow_param->value, eq + 1);
                    }
                    *eq = '=';
                    shadow_param->error = 0;
                } else {
                    shadow_param->error = 8;
                }
                shadow_param->result_len = 0;
            } else if (mfx->api && mfx->instance && mfx->api->set_param) {
                if (!shadow_scene_bus_edit_write(0, mfx_slot, param_key, shadow_param->value)) {
                    mfx->api->set_param(mfx->instance, param_key, shadow_param->value);
                    mfx_lfo_update_base_from_set_param(mfx_slot, param_key, shadow_param->value);
                    shadow_scene_bus_note_write(0, mfx_slot, param_key, shadow_param->value);
                }
                shadow_param->error = 0;
                shadow_param->result_len = 0;
            } else {
                shadow_param->error = 9;
                shadow_param->result_len = -1;
            }
        } else if (req_type == 2) {  /* GET */
            if (has_slot_prefix) {
                char bare_param[64];
                /* MASTER_FX_TARGET_KEY_LEN — see the note at
                 * mfx_lfo_update_base_from_set_param. */
                char target_key[MASTER_FX_TARGET_KEY_LEN];
                snprintf(target_key, sizeof(target_key), "fx%d", mfx_slot + 1);

                if (mfx_param_strip_suffix(param_key, ":modulated", bare_param, sizeof(bare_param))) {
                    int modulated = 0;
                    for (int i = 0; i < MASTER_FX_LFO_COUNT; i++) {
                        lfo_state_t *lfo = &shadow_master_fx_lfos[i];
                        if (!lfo->enabled) continue;
                        if (strcmp(lfo->target, target_key) != 0) continue;
                        if (strcmp(lfo->param, bare_param) != 0) continue;
                        modulated = 1;
                        break;
                    }
                    snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d", modulated);
                    shadow_param->error = 0;
                    shadow_param->result_len = strlen(shadow_param->value);
                    shadow_param_publish_response(req_id);
                    return;
                }

                if (mfx_param_strip_suffix(param_key, ":base", bare_param, sizeof(bare_param))) {
                    for (int i = 0; i < MASTER_FX_LFO_COUNT; i++) {
                        lfo_state_t *lfo = &shadow_master_fx_lfos[i];
                        if (!lfo->enabled) continue;
                        if (strcmp(lfo->target, target_key) != 0) continue;
                        if (strcmp(lfo->param, bare_param) != 0) continue;
                        if (!mfx_lfo_base_valid[i]) break;

                        snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%.6f", mfx_lfo_base_value[i]);
                        shadow_param->error = 0;
                        shadow_param->result_len = strlen(shadow_param->value);
                        shadow_param_publish_response(req_id);
                        return;
                    }

                    /* A SCENE-driven param: the plugin holds the morph (or,
                     * armed, the audition), and :base is what a save reads. */
                    {
                        int n = shadow_scene_bus_read_base(0, mfx_slot, bare_param, shadow_param->value,
                                                           SHADOW_PARAM_VALUE_LEN);
                        if (n >= 0) {
                            shadow_param->error = 0;
                            shadow_param->result_len = n;
                            shadow_param_publish_response(req_id);
                            return;
                        }
                    }

                    if (mfx->api && mfx->instance && mfx->api->get_param) {
                        int len = mfx->api->get_param(mfx->instance, bare_param,
                                                       shadow_param->value, SHADOW_PARAM_VALUE_LEN);
                        if (len >= 0) {
                            shadow_param->error = 0;
                            shadow_param->result_len = len;
                        } else {
                            shadow_param->error = 10;
                            shadow_param->result_len = -1;
                        }
                    } else {
                        shadow_param->error = 11;
                        shadow_param->result_len = -1;
                    }
                    shadow_param_publish_response(req_id);
                    return;
                }
            }

            if (strcmp(param_key, "module") == 0) {
                strncpy(shadow_param->value, mfx->module_path, SHADOW_PARAM_VALUE_LEN - 1);
                shadow_param->value[SHADOW_PARAM_VALUE_LEN - 1] = '\0';
                shadow_param->error = 0;
                shadow_param->result_len = strlen(shadow_param->value);
            } else if (strcmp(param_key, "name") == 0) {
                strncpy(shadow_param->value, mfx->module_id, SHADOW_PARAM_VALUE_LEN - 1);
                shadow_param->value[SHADOW_PARAM_VALUE_LEN - 1] = '\0';
                shadow_param->error = 0;
                shadow_param->result_len = strlen(shadow_param->value);
            } else if (strcmp(param_key, "error") == 0) {
                shadow_param->value[0] = '\0';
                shadow_param->error = 0;
                shadow_param->result_len = 0;
                if (mfx->api && mfx->instance && mfx->api->get_param) {
                    int len = mfx->api->get_param(mfx->instance, "load_error",
                                                   shadow_param->value, SHADOW_PARAM_VALUE_LEN);
                    if (len > 0) {
                        shadow_param->result_len = len;
                    }
                }
            } else if (strcmp(param_key, "chain_params") == 0) {
                if (mfx->api && mfx->instance && mfx->api->get_param) {
                    int len = mfx->api->get_param(mfx->instance, "chain_params",
                                                   shadow_param->value, SHADOW_PARAM_VALUE_LEN);
                    if (len > 2) {
                        shadow_param->error = 0;
                        shadow_param->result_len = len;
                        shadow_param_publish_response(req_id);
                        return;
                    }
                }
                if (mfx->chain_params_cached && mfx->chain_params_cache[0]) {
                    int len = strlen(mfx->chain_params_cache);
                    if (len < SHADOW_PARAM_VALUE_LEN - 1) {
                        memcpy(shadow_param->value, mfx->chain_params_cache, len + 1);
                        shadow_param->error = 0;
                        shadow_param->result_len = len;
                        shadow_param_publish_response(req_id);
                        return;
                    }
                }
                shadow_param->value[0] = '[';
                shadow_param->value[1] = ']';
                shadow_param->value[2] = '\0';
                shadow_param->error = 0;
                shadow_param->result_len = 2;
            } else if (strcmp(param_key, "ui_hierarchy") == 0) {
                /* Same source for Master FX and the send buses — see the helper. */
                fx_slot_serve_ui_hierarchy(mfx, shadow_param);
            } else if (mfx->api && mfx->instance && mfx->api->get_param) {
                /* A scene-driven param answers its base (or, armed, its lock). */
                int len = shadow_scene_bus_read(0, mfx_slot, param_key,
                                                shadow_param->value, SHADOW_PARAM_VALUE_LEN);
                const int is_state = strcmp(param_key, "state") == 0;
                if (is_state) shadow_scene_bus_state_begin(0, mfx_slot);  /* save the knob, not the morph */
                if (len < 0)
                    len = mfx->api->get_param(mfx->instance, param_key,
                                              shadow_param->value, SHADOW_PARAM_VALUE_LEN);
                if (is_state) shadow_scene_bus_state_end(0, mfx_slot);
                if (len >= 0) {
                    shadow_param->error = 0;
                    shadow_param->result_len = len;
                } else {
                    shadow_param->error = 10;
                    shadow_param->result_len = -1;
                }
            } else {
                shadow_param->error = 11;
                shadow_param->result_len = -1;
            }
        } else {
            shadow_param->error = 6;
            shadow_param->result_len = -1;
        }
        shadow_param_publish_response(req_id);
        return;
    }

    /* Handle overtake DSP params - delegate to shim */
    if (strncmp(shadow_param->key, "overtake_dsp:", 13) == 0) {
        if (host.handle_param_special && host.handle_param_special(req_type, req_id)) {
            shadow_param_publish_response(req_id);
            return;
        }
        /* Fallback if no handler */
        shadow_param->error = 13;
        shadow_param->result_len = -1;
        shadow_param_publish_response(req_id);
        return;
    }

    int slot = shadow_param->slot;
    if (slot < 0 || slot >= SHADOW_CHAIN_INSTANCES) {
        shadow_param->error = 1;
        shadow_param->result_len = -1;
        shadow_param_publish_response(req_id);
        return;
    }

    /* Handle slot-level params first */
    if (req_type == 1) {
        if (shadow_handle_slot_param_set(slot, shadow_param->key, shadow_param->value)) {
            shadow_param->error = 0;
            shadow_param->result_len = 0;
            shadow_param_publish_response(req_id);
            return;
        }
    }
    else if (req_type == 2) {
        int len = shadow_handle_slot_param_get(slot, shadow_param->key,
                                                shadow_param->value, SHADOW_PARAM_VALUE_LEN);
        if (len >= 0) {
            shadow_param->error = 0;
            shadow_param->result_len = len;
            shadow_param_publish_response(req_id);
            return;
        }
    }

    /* Not a slot param - forward to plugin */
    if (!shadow_plugin_v2 || !shadow_chain_slots[slot].instance) {
        shadow_param->error = 2;
        shadow_param->result_len = -1;
        shadow_param_publish_response(req_id);
        return;
    }

    if (req_type == 1) {  /* SET param */
        if (shadow_plugin_v2->set_param) {
            char key_copy[SHADOW_PARAM_KEY_LEN];
            static char value_copy[SHADOW_PARAM_VALUE_LEN];
            strncpy(key_copy, shadow_param->key, sizeof(key_copy) - 1);
            key_copy[sizeof(key_copy) - 1] = '\0';
            strncpy(value_copy, shadow_param->value, sizeof(value_copy) - 1);
            value_copy[sizeof(value_copy) - 1] = '\0';

            /* A `<prefix>:module` write is where the chain host dlopens the
             * sub-plugin and calls its create_instance — synchronously, right
             * here, on the SPI callback. So it is also the only moment at
             * which a thread the module spawns can be attributed to it by
             * name. Name it for the RT-thread audit across the call and clear
             * it after; costs a bounded strcmp per param write when the audit
             * is disarmed, which is every normal session. */
            if (strcmp(key_copy, "synth:module") == 0 ||
                shadow_key_is_fx_module(key_copy)) {
                shim_rt_audit_note_module(value_copy[0] ? value_copy : "(unload)");
            }

            /* REMOVE WHAT IS LOCKED ON THE HELD STEP: "" for all of it, or
             * "<target> <param>" for one parameter. Same translation as the
             * write, through the same function, so the step a clear removes
             * from is by construction the step a p-lock would have written to.
             *
             * Refused if no single step is held or the step has no phase --
             * and a refusal forwards NOTHING, because `lanes:clear_point`
             * with a missing phase would be read as phase 0 and take the
             * downbeat's automation instead. */
            /* The lock map's query: "<target> <k1,k2,...>", kept per slot
             * until the next one. A GET cannot carry arguments, so the
             * question is a SET and the answer is read back -- the same shape
             * `lanes:probe` uses, for the same reason. */
            if (strcmp(key_copy, "lanes:step_locks_query") == 0) {
                if (slot < SHADOW_CHAIN_INSTANCES) {
                    strncpy(g_step_locks_query[slot], value_copy,
                            sizeof(g_step_locks_query[0]) - 1);
                    g_step_locks_query[slot][sizeof(g_step_locks_query[0]) - 1] = '\0';
                }
                shadow_param->error = 0;
                shadow_param->result_len = 0;
                shadow_param_publish_response(req_id);
                return;
            }
            if (strcmp(key_copy, "lanes:clear_step") == 0) {
                int cstep = shim_plock_held_step();
                double cphase = 0.0;
                if (cstep >= 0 &&
                    shadow_lanes_step_phase(slot, cstep, &cphase, NULL, NULL) == STEP_PLOCK_OK) {
                    /* Clearing is also something the press DID, so its release
                     * must not toggle a note on the way out. */
                    shim_step_mark_used(cstep);
                    static char cfwd[SHADOW_PARAM_VALUE_LEN];
                    snprintf(cfwd, sizeof(cfwd), "%.17g%s%s", cphase,
                             value_copy[0] ? " " : "", value_copy);
                    strncpy(key_copy, "lanes:clear_point", sizeof(key_copy) - 1);
                    key_copy[sizeof(key_copy) - 1] = '\0';
                    strncpy(value_copy, cfwd, SHADOW_PARAM_VALUE_LEN - 1);
                    value_copy[SHADOW_PARAM_VALUE_LEN - 1] = '\0';
                } else {
                    shadow_param->error = 0;
                    shadow_param->result_len = 0;
                    shadow_param_publish_response(req_id);
                    return;
                }
            }

            /* The gesture's key, translated before the forward: the chain
             * serves `lanes:plock` (a phase) and not `plock_step` (a step
             * button), so without this it falls through and is dropped. */
            if (strcmp(key_copy, "lanes:plock_step") == 0) {
                static char plock_fwd[SHADOW_PARAM_VALUE_LEN];
                if (shadow_lanes_plock_step_translate(slot, value_copy,
                                                      plock_fwd,
                                                      sizeof(plock_fwd))) {
                    strncpy(key_copy, "lanes:plock", sizeof(key_copy) - 1);
                    key_copy[sizeof(key_copy) - 1] = '\0';
                    strncpy(value_copy, plock_fwd, SHADOW_PARAM_VALUE_LEN - 1);
                    value_copy[SHADOW_PARAM_VALUE_LEN - 1] = '\0';
                } else {
                    /* Refused. The reason is NOT logged -- this is the SPI
                     * callback and shadow_log() is a no-op here -- it is
                     * recorded for `lanes:plock_reason`. Answer the request
                     * rather than forwarding a key the chain will not serve:
                     * `lanes:plocked` stays 0 and the caller can see it. */
                    shadow_param->error = 0;
                    shadow_param->result_len = 0;
                    shadow_param_publish_response(req_id);
                    return;
                }
            }

            /* A COMPONENT WRITE MADE WHILE A STEP IS HELD IS A P-LOCK AND
             * NOTHING ELSE -- it does not also move the live value.
             *
             * This is the path a module's own `ui_chain.js` writes through,
             * which is why the gesture is decided here and not in the host's
             * param-pages io (see shadow_lanes_plock_from_write), and it runs
             * BEFORE the live write so it can replace it. Elektron's rule:
             * holding a trig and turning edits that step, and the track's own
             * value is left where it was. Applying both -- which is what the
             * first version did -- means one gesture silently changing two
             * things, and the one you did not ask for is the one that plays
             * on every other step.
             *
             * ONLY a p-lock that LANDED suppresses the write. A refusal
             * (unknown param, full store, a step the strip cannot place)
             * falls through to the ordinary write, so the knob still does
             * something rather than going dead for a reason nothing states.
             * A no-op for `lanes:*` keys, so the translated plock above
             * cannot re-enter it. */
            if (!shadow_lanes_plock_from_write(slot, key_copy, value_copy)) {
                /* A MODULE LOAD does not run here. dlopen + create_instance +
                 * state restore blocked this callback for up to 432 ms
                 * (measured), silencing the whole device; the slot is parked
                 * and the write handed to the loader thread instead, and the
                 * request is answered when it lands. See slot_load_job.h. */
                if (slot_load_key_is_async(key_copy) &&
                    shadow_slot_load_post(slot, req_id, key_copy, value_copy))
                    return;
                shadow_plugin_v2->set_param(shadow_chain_slots[slot].instance,
                                            key_copy, value_copy);
                /* The OTHER p-lock path -- the host's param-pages io, which
                 * writes `lanes:plock_step` and had it translated above --
                 * needs the same mark, and this is where its write lands.
                 * Keyed off the TRANSLATED key, so a caller writing
                 * `lanes:plock` directly is confirmed too. */
                if (strcmp(key_copy, "lanes:plock") == 0)
                    shadow_lanes_plock_confirm(slot);
                /* A write can START sound -- a radio's Play/Pause -- and the
                 * idle gate would otherwise hold it back until the next probe
                 * frame: up to ~0.5 s, random, which reads as a press that did
                 * not land (and a second press re-pauses). MIDI already wakes
                 * a slot this way. */
                if (host.wake_slot) host.wake_slot(slot);
            }
            shadow_param->error = 0;
            shadow_param->result_len = 0;

            /* Deliberately NOT cleared after the write. The audit runs on the
             * worker at ~1 Hz, so a thread created during this call is seen up
             * to a second later — clearing now would strip the attribution off
             * every finding it is meant to carry. The next module load
             * overwrites it, which is the correct lifetime. */

            shadow_slot_after_forwarded_write(slot, key_copy, value_copy);
        } else {
            shadow_param->error = 3;
            shadow_param->result_len = -1;
        }
    }
    else if (req_type == 2) {  /* GET param */
        /* Host-side key: the translation that refuses lives here, not in the
         * chain plugin, so the plugin cannot answer this one. Served ahead of
         * the forward for that reason. */
        if (strcmp(shadow_param->key, "lanes:step_locks") == 0) {
            int n = shadow_lanes_step_locks(slot, g_step_locks_query[slot],
                                            shadow_param->value,
                                            SHADOW_PARAM_VALUE_LEN);
            shadow_param->result_len = (n > 0) ? n : 0;
            if (n < 0) shadow_param->value[0] = '\0';
            shadow_param->error = 0;
            shadow_param_publish_response(req_id);
            return;
        }
        if (strcmp(shadow_param->key, "lanes:plock_reason") == 0) {
            int rc = (slot < SHADOW_CHAIN_INSTANCES) ? g_plock_last_reason[slot] : 0;
            int n = snprintf(shadow_param->value, SHADOW_PARAM_VALUE_LEN, "%d %s",
                             rc, (rc == -1) ? "bad_request"
                                            : shadow_lanes_plock_reason_name(rc));
            shadow_param->result_len = (n > 0) ? n : 0;
            shadow_param->error = 0;
            shadow_param_publish_response(req_id);
            return;
        }
        /* `<target>:<param>:held` -- WHAT IS LOCKED ON THE STEP UNDER YOUR
         * FINGER, or empty.
         *
         * Also host-side, and for the same reason as plock_reason: the held
         * step and the step->phase arithmetic both live here, and the chain
         * knows only phases. This is the READ half of the p-lock gesture --
         * the write half has worked for a while, which is what made the
         * feature look absent: you could set a value on a step and never see
         * one.
         *
         * Empty is the honest answer to every "no": no step held, two held,
         * a step with no phase, no lane, or a lane with nothing to say there.
         * The UI must not turn any of those into a number, or an unautomated
         * knob would read someone else's value the moment a step went down. */
        {
            const char *h = strstr(shadow_param->key, ":held");
            if (h && h[5] == '\0' && shadow_lanes_held_value(
                        slot, shadow_param->key, (int)(h - shadow_param->key),
                        shadow_param->value, SHADOW_PARAM_VALUE_LEN) >= 0) {
                shadow_param->result_len = (int)strlen(shadow_param->value);
                shadow_param->error = 0;
                shadow_param_publish_response(req_id);
                return;
            }
        }
        if (shadow_plugin_v2->get_param) {
            memset(shadow_param->value, 0, 256);
            int len = shadow_plugin_v2->get_param(shadow_chain_slots[slot].instance,
                                                  shadow_param->key,
                                                  shadow_param->value,
                                                  SHADOW_PARAM_VALUE_LEN);
            if (len >= 0) {
                if (len < SHADOW_PARAM_VALUE_LEN) {
                    shadow_param->value[len] = '\0';
                } else {
                    shadow_param->value[SHADOW_PARAM_VALUE_LEN - 1] = '\0';
                }
                shadow_param->error = 0;
                shadow_param->result_len = len;
            } else {
                shadow_param->error = 4;
                shadow_param->result_len = -1;
            }
        } else {
            shadow_param->error = 5;
            shadow_param->result_len = -1;
        }
    }
    else {
        shadow_param->error = 6;
        shadow_param->result_len = -1;
    }

    shadow_param_publish_response(req_id);
}


/*
 * Keep shadow_chain_slots[].wants_sysex current, one slot per call.
 *
 * Refreshed on a rotation rather than hooked to a load, because a slot's
 * answer changes on every synth load, MIDI FX load, unload, insert, remove and
 * move -- six call sites with nothing else in common, and a seventh added later
 * would silently not update the flag. Asking is cheap and cannot go stale: the
 * chain host is in-process here, so this is a direct call, not the ~2.8 ms
 * shadow_ui IPC round-trip that "get_param" usually implies.
 *
 * One slot per frame answers every slot ~86x/second. The cost of being a frame
 * late is that a component loaded this instant misses SysEx for a few
 * milliseconds; the cost of hooking it wrongly is that it misses SysEx forever,
 * which is the failure this whole change exists to remove.
 */
void shadow_chain_refresh_wants_sysex_tick(void)
{
    static int next = 0;
    int i = next;
    next = (next + 1) % SHADOW_CHAIN_INSTANCES;

    if (!shadow_chain_slots[i].instance || !shadow_plugin_v2 ||
        !shadow_plugin_v2->get_param) {
        shadow_chain_slots[i].wants_sysex = 0;
        return;
    }
    char buf[8];
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[i].instance,
                                          "wants_sysex", buf, sizeof(buf));
    if (len <= 0) { shadow_chain_slots[i].wants_sysex = 0; return; }
    buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
    shadow_chain_slots[i].wants_sysex = (atoi(buf) == 1);
}

void shadow_chain_refresh_touch_observe_tick(void)
{
    static int next = 0;
    int i = next;
    next = (next + 1) % SHADOW_CHAIN_INSTANCES;

    if (!shadow_chain_slots[i].instance || !shadow_plugin_v2 ||
        !shadow_plugin_v2->get_param) {
        shadow_chain_slots[i].touch_observe = 0;
        return;
    }
    char buf[8];
    int len = shadow_plugin_v2->get_param(shadow_chain_slots[i].instance,
                                          "touch_observe", buf, sizeof(buf));
    if (len <= 0) { shadow_chain_slots[i].touch_observe = 0; return; }
    buf[len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1] = '\0';
    shadow_chain_slots[i].touch_observe = (atoi(buf) == 1);
}
