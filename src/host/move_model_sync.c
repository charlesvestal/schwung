/* move_model_sync.c -- see move_model_sync.h. */
#define _GNU_SOURCE
#include "move_model_sync.h"
#include "move_info_pub.h"

#include <stdatomic.h>
#include <time.h>

#include "move_model.h"
#include "edit_follow.h"
#include "step_menu_glue.h"
#include "pad_layout_shim.h"
#include "edit_gesture.h"
#include "undo_timeline.h"
#include "lane_edit.h"
#include <stdio.h>
#include <string.h>
#include "shadow_chain_mgmt.h"
#include "shadow_set_pages.h"
#include "shadow_dbus.h"          /* shadow_metronome_on */
#include <math.h>

/* Only Move tracks 0-3 have a Schwung slot. Mixer events and selections on
 * tracks from index 4 up are dropped here, never mapped to a slot. */
#define MMS_SLOT_TRACKS SHADOW_CHAIN_INSTANCES
_Static_assert(MMS_SLOT_TRACKS <= MM_MIN_TRACKS, "every slot has a Move track in any valid set");

/* Move rewrites Settings.json within ~12 ms of the document swap completing
 * (measured 2026-09-28). A dedupe ("same set as before") is only trusted from
 * a read taken this long after the edge; an earlier one may still see the
 * outgoing index. */
#define SETTLE_MS 300

static shadow_control_t **g_ctl;
static atomic_int g_active;
static atomic_uint g_gen;
static atomic_ullong g_edge_ms;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ACTIVE MEANS LIVE, not "worked once". The reader publishes every ~20 ms; a
 * model that has stopped (the Song object lost and not re-found) must hand
 * mute/solo and set detection back to the fallbacks rather than own them
 * while following nothing. */
#define LIVE_MS 2000
int move_model_sync_active(void)
{
    if (!atomic_load(&g_active)) return 0;
    const uint64_t last = move_model_last_publish_ms();
    return last && now_ms() - last < LIVE_MS;
}
uint32_t move_model_sync_gen(void) { return move_model_sync_active() ? atomic_load(&g_gen) : 0; }

int move_model_sync_settled(void)
{
    return move_model_sync_active() && now_ms() - atomic_load(&g_edge_ms) >= SETTLE_MS;
}

int move_model_sync_misaligned(void)
{
    shadow_control_t *ctl = g_ctl ? *g_ctl : NULL;
    return move_model_sync_active() && ctl && ctl->move_doc_gen != ctl->set_doc_gen;
}

/* ---- MIX CHANGES, applied on the SPI thread ------------------------------
 *
 * The same slot mute/solo flags are written by the SPI callback's own param
 * handler (slot:muted, slot:soloed -- E16, CC map, Slot Settings). Applying
 * Move's changes from this reader thread as well raced it: shadow_solo_count
 * could disagree with the flags. So the reader only POSTS; the SPI thread,
 * the one writer, applies (move_model_sync_apply_pending). */
enum { MOP_LEVELS = 1, MOP_MUTE, MOP_SOLO, MOP_VOLUME };
typedef struct { int op, t, v; float f; int mu[MMS_SLOT_TRACKS], so[MMS_SLOT_TRACKS]; } mop_t;
#define MQ_N 16
static mop_t g_mq[MQ_N];
static atomic_uint g_mq_w, g_mq_r;
static void post_mix(const mop_t *m)                    /* reader thread */
{
    unsigned w = atomic_load_explicit(&g_mq_w, memory_order_relaxed);
    if (w - atomic_load_explicit(&g_mq_r, memory_order_acquire) >= MQ_N) return;
    g_mq[w % MQ_N] = *m;
    atomic_store_explicit(&g_mq_w, w + 1, memory_order_release);
}
/* ---- WHILE MISALIGNED, MOVE'S MIXER IS NOT YET OURS TO FOLLOW ------------
 *
 * Between Move loading a set and the UI switching its per-set state
 * (move_doc_gen != set_doc_gen), the slots still belong to the OUTGOING set:
 * the UI's SET_CHANGED handler saves them into the outgoing set's
 * shadow_chain_config.json before it switches. Applying the incoming set's
 * mute/solo in that window meant that save captured them -- every slot of the
 * set just left saved with the mutes of the set just entered (measured
 * 2026-11-03: BNYX Demo 1 -> Pitch Map, all four of BNYX's slots saved muted).
 *
 * So mute/solo are not posted while misaligned; a RESYNC is owed instead, and
 * paid from Move's latest mixer once the generations agree -- after the UI
 * has saved the outgoing set and loaded the incoming one, which is when the
 * edge's MOP_LEVELS would have been right to land. Volume is simply dropped:
 * it follows Move's same-document gestures only, and a set's saved slot
 * levels are restored by the UI, not taken from Move's tracks. */
/* Some track past the slot tracks is soloed: Move silences every track that
 * is not soloed, slot tracks included (shadow_apply_outside_solo). */
static atomic_int  g_outside_solo;
static atomic_int g_mx_mu[MMS_SLOT_TRACKS], g_mx_so[MMS_SLOT_TRACKS];
static atomic_uint g_mx_seq;          /* seqlock: odd while the reader writes */
static atomic_int g_resync_owed;
static atomic_int g_mx_valid;         /* 0 after a load whose mixer is not yet read */
static void publish_mixer(const move_model_t *m)       /* reader thread */
{
    atomic_store_explicit(&g_mx_valid, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_mx_seq, 1, memory_order_acq_rel);
    for (int t = 0; t < MMS_SLOT_TRACKS; t++) {
        atomic_store_explicit(&g_mx_mu[t], m->track[t].muted, memory_order_relaxed);
        atomic_store_explicit(&g_mx_so[t], m->track[t].soloed, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&g_mx_seq, 1, memory_order_acq_rel);
}
static void pay_resync(void)                           /* SPI thread */
{
    if (!atomic_load_explicit(&g_resync_owed, memory_order_acquire)) return;
    if (move_model_sync_misaligned()) return;
    if (!atomic_load_explicit(&g_mx_valid, memory_order_acquire)) return;
    const unsigned s0 = atomic_load_explicit(&g_mx_seq, memory_order_acquire);
    if (s0 == 0 || (s0 & 1u)) return;                 /* none yet, or mid-write: next frame */
    int mu[MMS_SLOT_TRACKS], so[MMS_SLOT_TRACKS];
    for (int t = 0; t < MMS_SLOT_TRACKS; t++) {
        mu[t] = atomic_load_explicit(&g_mx_mu[t], memory_order_relaxed);
        so[t] = atomic_load_explicit(&g_mx_so[t], memory_order_relaxed);
    }
    if (atomic_load_explicit(&g_mx_seq, memory_order_acquire) != s0) return;
    atomic_store_explicit(&g_resync_owed, 0, memory_order_release);
    shadow_apply_mix_state(mu, so);
}

void move_model_sync_apply_pending(void)                /* SPI thread */
{
    /* Not persisted. While the model is live it decides. Otherwise Song.abl
     * does (shadow_song_outside_solo, read at boot and on a set change), but
     * only until the model first runs: the file is the set as Move loaded
     * it, so a model that later stops drops the flag rather than bringing
     * back a stale one. */
    if (move_model_sync_active()) {
        shadow_song_outside_solo = 0;
        shadow_apply_outside_solo(atomic_load(&g_outside_solo));
    } else {
        shadow_apply_outside_solo(shadow_song_outside_solo);
    }
    pay_resync();
    unsigned r = atomic_load_explicit(&g_mq_r, memory_order_relaxed);
    while (r != atomic_load_explicit(&g_mq_w, memory_order_acquire)) {
        const mop_t *m = &g_mq[r % MQ_N];
        if (m->op == MOP_LEVELS) shadow_apply_mix_state(m->mu, m->so);
        else if (m->op == MOP_SOLO) shadow_apply_solo(m->t, m->v);
        else if (m->op == MOP_MUTE) shadow_apply_mute(m->t, m->v);
        else if (m->op == MOP_VOLUME) shadow_apply_volume(m->t, m->f);
        atomic_store_explicit(&g_mq_r, ++r, memory_order_release);
    }
}

/* ---- HOUSEKEEPING, from the shim worker every tick ----------------------- */
#define MISALIGN_GIVEUP_MS 15000
void move_model_sync_housekeep(void) { move_model_sync_housekeep_at(now_ms()); }
void move_model_sync_housekeep_at(uint64_t now)
{
    shadow_control_t *ctl = g_ctl ? *g_ctl : NULL;
    if (!ctl) return;
    const int live = move_model_sync_active();
    move_info_set_live(live);
    /* The UI reads readiness from here: a stalled model stops owning the mix
     * and stops gating autosave there too. */
    if (ctl->move_model_ready != (uint8_t)live) ctl->move_model_ready = (uint8_t)live;
    /* A MISALIGNMENT THAT CAN NEVER RESOLVE MUST NOT GATE AUTOSAVE FOREVER.
     * The only ways out are a consumed set read or the UI's ack, and the
     * worker's poll publishes nothing if Settings.json is unreadable or names
     * no set dir -- then every edit of the session would be lost on reboot.
     * After 15 s with no set change pending, align to what Move has and say
     * so; that is where the pre-model behaviour would have saved anyway. */
    /* ...and only 15 s after the LATER of the load and the last NEW read: a
     * read that just changed may still be pending (the consume waits for it
     * to settle), and forcing alignment over it would let autosave run before
     * the UI has switched sets. A read unchanged for 15 s has been consumed;
     * with SET_CHANGED clear the UI has handled it, and only its ack is
     * missing -- one lost `set_aligned` write used to gate autosave for the
     * whole session.
     *
     * NEVER key this on "last PUBLISH": the worker republishes the same read
     * every tick while misaligned, so that clock is always "just now" and the
     * give-up could never fire in exactly the state it exists for. */
    const uint64_t edge = atomic_load(&g_edge_ms);
    const uint64_t read = shadow_set_pages_last_read_ms();
    const uint64_t since = read > edge ? read : edge;
    if (live && ctl->move_doc_gen != ctl->set_doc_gen &&
        !(ctl->ui_flags & SHADOW_UI_FLAG_SET_CHANGED) &&
        now > since && now - since > MISALIGN_GIVEUP_MS) {
        ctl->set_doc_gen = ctl->move_doc_gen;
        shadow_log(read > edge
            ? "move_model: set alignment gave up after 15 s (set read, no ack); autosave resumes"
            : "move_model: set alignment gave up after 15 s (no set read); autosave resumes");
    }
}

/* ---- AUTOMATION FOLLOWS MOVE'S EDITS ------------------------------------
 *
 * Two lock-free single-producer rings:
 *   intents  SPI callback -> this thread (what the user asked Move to do);
 *   commands this thread -> SPI callback (lane verbs for the chain, which only
 *            the callback may touch).
 * edit_follow.c decides; see edit_follow.h for the rules. */
#define IQ_N 32
#define CQ_N 64
typedef struct { int slot; char key[24]; char val[MMS_CMD_VAL]; } cmd_t;
static ef_intent_t g_iq[IQ_N];
static atomic_uint g_iq_w, g_iq_r;
static cmd_t g_cq[CQ_N];
static atomic_uint g_cq_w, g_cq_r;

static void push_intent(const ef_intent_t *in)          /* SPI thread */
{
    unsigned w = atomic_load_explicit(&g_iq_w, memory_order_relaxed);
    if (w - atomic_load_explicit(&g_iq_r, memory_order_acquire) >= IQ_N) return;
    g_iq[w % IQ_N] = *in;
    atomic_store_explicit(&g_iq_w, w + 1, memory_order_release);
}
static void drain_intents(void)                         /* model thread */
{
    unsigned r = atomic_load_explicit(&g_iq_r, memory_order_relaxed);
    while (r != atomic_load_explicit(&g_iq_w, memory_order_acquire)) {
        edit_follow_intent(&g_iq[r % IQ_N]);
        atomic_store_explicit(&g_iq_r, ++r, memory_order_release);
    }
}
static void enqueue_cmd(void *ctx, int slot, const char *key, const char *val)   /* model thread */
{
    (void)ctx;
    unsigned w = atomic_load_explicit(&g_cq_w, memory_order_relaxed);
    if (w - atomic_load_explicit(&g_cq_r, memory_order_acquire) >= CQ_N) return;
    cmd_t *c = &g_cq[w % CQ_N];
    c->slot = slot;
    snprintf(c->key, sizeof c->key, "%s", key);
    snprintf(c->val, sizeof c->val, "%s", val);
    atomic_store_explicit(&g_cq_w, w + 1, memory_order_release);
}
int move_model_sync_pop_cmd(int *slot, char *key, int klen, char *val, int vlen)   /* SPI thread */
{
    unsigned r = atomic_load_explicit(&g_cq_r, memory_order_relaxed);
    if (r == atomic_load_explicit(&g_cq_w, memory_order_acquire)) return 0;
    const cmd_t *c = &g_cq[r % CQ_N];
    *slot = c->slot;
    snprintf(key, (size_t)klen, "%s", c->key);
    snprintf(val, (size_t)vlen, "%s", c->val);
    atomic_store_explicit(&g_cq_r, r + 1, memory_order_release);
    return 1;
}

static edit_gesture_t g_gest = { 0, 0, 0, -1, 0 };      /* SPI thread only */

/* ---- ONE UNDO (undo_timeline.h) ---------------------------------------
 *
 * The timeline lives on this thread. The SPI callback only reads the answer
 * it published -- "Undo now would take (slot, jid)", or 0 for Move's -- and,
 * if it takes a press, posts which one back. A third ring carries that, the
 * chain's own-edit announcements and Record's arm edges. */
_Static_assert(LANE_EDIT_PLOCK == UT_PLOCK && LANE_EDIT_TAKE == UT_TAKE &&
               LANE_EDIT_CLEAR == UT_CLEAR && LANE_EDIT_OTHER == UT_EDIT &&
               LANE_EDIT_RESET == UT_RESET,
               "the chain's edit kinds are the timeline's");
enum { UE_EDIT = 1, UE_ARM, UE_UNDO, UE_REDO };
typedef struct { int type, slot, kind; uint32_t jid; uint64_t t_ms; } uev_t;
#define UQ_N 32
static uev_t g_uq[UQ_N];
static atomic_uint g_uq_w, g_uq_r;
static ut_t g_ut;
static atomic_ullong g_claim_undo, g_claim_redo;   /* (slot + 1) << 32 | jid, 0 = Move's */
static int g_undo_latch;                            /* SPI thread only */
static atomic_uint g_undo_refused;
unsigned move_model_sync_undo_refused(void) { return atomic_load(&g_undo_refused); }

static void push_uev(int type, int slot, uint32_t jid, int kind)   /* SPI thread */
{
    unsigned w = atomic_load_explicit(&g_uq_w, memory_order_relaxed);
    if (w - atomic_load_explicit(&g_uq_r, memory_order_acquire) >= UQ_N) return;
    uev_t *e = &g_uq[w % UQ_N];
    e->type = type; e->slot = slot; e->jid = jid; e->kind = kind; e->t_ms = now_ms();
    atomic_store_explicit(&g_uq_w, w + 1, memory_order_release);
}

void move_model_sync_on_lane_edit(int slot, uint32_t jid, int kind)
{
    if (atomic_load_explicit(&g_active, memory_order_relaxed)) push_uev(UE_EDIT, slot, jid, kind);
}

void move_model_sync_on_arm(int armed)
{
    if (atomic_load_explicit(&g_active, memory_order_relaxed)) push_uev(UE_ARM, -1, 0, armed);
}

static uint64_t pack_claim(int ok, int slot, uint32_t jid)
{
    return ok ? ((uint64_t)(slot + 1) << 32) | jid : 0;
}

static void undo_tick(const move_model_t *now)                     /* model thread */
{
    ut_hist_t h = { now->hist_valid,
                    { now->hist_undo_node, now->hist_undo_nbr },
                    { now->hist_redo_node, now->hist_redo_nbr } };
    ut_on_history(&g_ut, &h, now_ms(), enqueue_cmd, NULL);
    unsigned r = atomic_load_explicit(&g_uq_r, memory_order_relaxed);
    while (r != atomic_load_explicit(&g_uq_w, memory_order_acquire)) {
        const uev_t *e = &g_uq[r % UQ_N];
        switch (e->type) {
        case UE_EDIT: ut_on_schwung_edit(&g_ut, e->slot, e->jid, e->kind, e->t_ms); break;
        case UE_ARM:  ut_on_arm(&g_ut, e->kind, e->t_ms); break;
        /* A REFUSED TAKE: the press was already swallowed from Move (both
         * edges, on the SPI thread) against a claim Move has since outrun --
         * it pushed a history step between the claim's publish and this take.
         * Neither history moves. Replaying the press to Move is not done: it
         * would be a new producer on Move's MIDI_IN, and the injected Undo
         * would re-enter this claim path. Counted and logged (this thread is
         * SCHED_OTHER) so the silence has a name. */
        case UE_UNDO:
        case UE_REDO: {
            const int ok = (e->type == UE_UNDO)
                ? ut_take_undo(&g_ut, e->slot, e->jid, enqueue_cmd, NULL)
                : ut_take_redo(&g_ut, e->slot, e->jid, enqueue_cmd, NULL);
            if (!ok) {
                atomic_fetch_add(&g_undo_refused, 1);
                shadow_log(e->type == UE_UNDO
                    ? "move_model: Undo swallowed for Schwung but its claim was stale; nothing undone"
                    : "move_model: Redo swallowed for Schwung but its claim was stale; nothing redone");
            }
            break;
        }
        }
        atomic_store_explicit(&g_uq_r, ++r, memory_order_release);
    }
    int s = -1; uint32_t j = 0;
    const int u = now->hist_valid && ut_undo_target(&g_ut, &s, &j);
    atomic_store(&g_claim_undo, pack_claim(u, s, j));
    const int d = now->hist_valid && ut_redo_target(&g_ut, &s, &j);
    atomic_store(&g_claim_redo, pack_claim(d, s, j));
}

/* RT: an Undo press (Redo with Shift) that the timeline says is Schwung's.
 * Both edges are swallowed, latched on the press: Move must not see a lone
 * release for a press it never got. */
static int undo_claim(uint8_t d2)
{
    if (d2 > 0) {
        /* Every press decides afresh: a latch left by a release that never
         * came here (overtake began mid-press) must not swallow this one's. */
        g_undo_latch = 0;
        /* LIVE, not "worked once" (g_active is never cleared). A stalled
         * reader's last claim describes a Move history it has stopped
         * reading; the press is Move's. */
        if (!move_model_sync_active()) return 0;
        const int redo = g_gest.shift_held;
        uint64_t c = atomic_exchange(redo ? &g_claim_redo : &g_claim_undo, 0);
        if (!c) return 0;
        push_uev(redo ? UE_REDO : UE_UNDO, (int)(c >> 32) - 1, (uint32_t)c, 0);
        g_undo_latch = 1;
        return 1;
    }
    if (g_undo_latch) { g_undo_latch = 0; return 1; }
    return 0;
}

static void edited_notes(ef_notes_t *nn, ef_notes_t *pn)
{
    nn->n = move_model_edited_notes(0, &nn->notes, &nn->ref);
    pn->n = move_model_edited_notes(1, &pn->notes, &pn->ref);
}

/* RT: one cable-0 MIDI_IN event Move is being given. The positions are taken
 * NOW, from the model's last snapshot: the source's page may be scrolled away
 * before the destination is pressed, and a paste of a clip's step from page 1
 * to page 3 is the ordinary case, not an edge. */
static struct { int valid, track, slot; uint64_t clip_id; double phase, len; } g_src;

static int button_phase(const move_model_t *m, int button, int page, int *track, int *slot,
                        uint64_t *clip_id, uint32_t *content, double *phase, double *len)
{
    if (!m->valid || m->selected_track < 0 || !(m->step_beats > 0.0)) return 0;
    const mm_track_t *T = &m->track[m->selected_track];
    const int cs = (T->mode == 1) ? T->playing_slot : -1;
    if (cs < 0 || cs >= MM_SLOTS || !T->slot[cs].exists) return 0;
    const mm_clip_t *c = &T->slot[cs];
    *track = m->selected_track;
    *slot = cs;
    *clip_id = c->clip_id;
    *content = mm_clip_state_hash(c);
    if (page) {
        *len = (m->step_triplet ? 12 : 16) * m->step_beats;
        *phase = button * *len;
    } else {
        if (c->scroll < 0.0) return 0;
        int step = button;
        if (m->step_triplet) {
            if (button % 4 == 3) return 0;            /* Move's dead triplet button */
            step = button - button / 4;
        }
        *len = m->step_beats;
        *phase = c->scroll + step * m->step_beats;
    }
    return 1;
}

int move_model_sync_on_midi(uint8_t status, uint8_t d1, uint8_t d2)
{
    if (!atomic_load_explicit(&g_active, memory_order_relaxed)) return 0;
    if ((status & 0xF0) == 0xB0 && d1 == EG_CC_UNDO && undo_claim(d2)) return 1;
    eg_intent_t e;
    if (!edit_gesture_on_event(&g_gest, status, d1, d2, &e)) return 0;
    static move_model_t m;                               /* SPI thread only */
    move_model_get(&m);                                  /* torn: the last good snapshot */
    if (!m.valid) return 0;
    int t, s;
    uint64_t id;
    uint32_t content;
    double ph, len;
    ef_intent_t in;
    memset(&in, 0, sizeof in);
    in.t_ms = now_ms();
    if (e.kind == EG_SOURCE) {
        g_src.valid = button_phase(&m, e.src, e.page, &g_src.track, &g_src.slot, &g_src.clip_id,
                                   &content, &g_src.phase, &g_src.len);
        return 0;
    }
    if (e.kind == EG_PASTE) {
        const int ok = g_src.valid && button_phase(&m, e.dst, e.page, &t, &s, &id, &content, &ph, &len);
        g_src.valid = 0;
        /* One clip: a paste across clips or tracks is not one this mirrors. */
        if (!ok || t != g_src.track || s != g_src.slot || id != g_src.clip_id) return 0;
        in.kind = EF_PASTE;
        in.src = g_src.phase;
        in.dst = ph;
        in.len = len;
    } else if (e.kind == EG_DOUBLE) {
        /* Move's Double Loop is a paste of the loop onto the new half. */
        if (!button_phase(&m, 0, 1, &t, &s, &id, &content, &ph, &len)) return 0;
        const mm_clip_t *c = &m.track[t].slot[s];
        const double ls = c->loop_on ? c->loop_start : c->region_start;
        const double le = c->loop_on ? c->loop_end : c->region_end;
        if (!(le - ls > 0.0)) return 0;
        in.kind = EF_DOUBLE;
        in.src = ls;
        in.dst = le;
        in.len = le - ls;
    } else {
        /* Undo/Redo name no clip: Move's history is the whole document's,
         * and edit_follow matches the press against every journaled paste.
         * So it is posted even with nothing on screen (Session view). */
        in.kind = (e.kind == EG_REDO) ? EF_REDO : EF_UNDO;
        push_intent(&in);
        return 0;
    }
    in.track = t;
    in.slot = s;
    in.clip_id = id;
    in.pre_hash = content;
    push_intent(&in);
    return 0;
}

/* The SLOT tracks' mixers: tracks 4-7 feed no slot. */
static int mixer_complete(const move_model_t *m)
{
    for (int t = 0; t < MMS_SLOT_TRACKS; t++)
        if (!m->track[t].mixer_valid) return 0;
    return 1;
}

/* ---- MIXER AND TRANSPORT FACTS the model now answers ----------------------
 *
 * Each of these used to be INFERRED: master volume from Move's on-screen
 * volume bar (coarse, only while the overlay shows, and a misattributed frame
 * was an audible jump), track volume from the spoken "Track Volume X dB"
 * while a Track button was held, the metronome from "Metronome On/Off", the
 * selected track from Track presses Schwung happened to see. The document
 * holds each exactly. The old paths stay as the fallback on a firmware the
 * model cannot resolve, and stand down while it is live. */

/* dB as Move stores it -> the linear gain Schwung mixes with. Move's knob
 * bottoms out at -70 dB, which is silence, not -70 dB of signal. */
static float db_to_lin(double db)
{
    if (!(db > -69.9)) return 0.0f;
    float v = powf(10.0f, (float)db / 20.0f);
    return v > 4.0f ? 4.0f : v;
}

static atomic_uint g_master_bits;       /* the float, as bits; valid only with g_master_ok */
static atomic_int  g_master_ok;
static atomic_uint g_tempo_bits;        /* the float, as bits; valid only with g_tempo_ok */
static atomic_int  g_tempo_ok;
static atomic_int  g_selected_pending = -1;
static atomic_int  g_n_tracks, g_sel_track = -1;
static atomic_uint g_sel_seq;

int move_model_sync_master_volume(float *lin)
{
    if (!lin || !atomic_load(&g_master_ok) || !move_model_sync_active()) return 0;
    const unsigned b = atomic_load(&g_master_bits);
    memcpy(lin, &b, sizeof *lin);
    return 1;
}

int move_model_sync_tempo(float *bpm)
{
    if (!bpm || !atomic_load(&g_tempo_ok) || !move_model_sync_active()) return 0;
    const unsigned b = atomic_load(&g_tempo_bits);
    memcpy(bpm, &b, sizeof *bpm);
    return 1;
}

int move_model_sync_take_selected(void)
{
    return atomic_exchange(&g_selected_pending, -1);
}

int move_model_sync_tracks(int *n_tracks, int *selected, uint32_t *sel_seq)
{
    const int live = move_model_sync_active();
    if (n_tracks) *n_tracks = live ? atomic_load(&g_n_tracks) : 0;
    if (selected) *selected = live ? atomic_load(&g_sel_track) : -1;
    if (sel_seq) *sel_seq = atomic_load(&g_sel_seq);
    return live;
}

/* Solo on a track with no slot. Tracks 0..MMS_SLOT_TRACKS-1 follow through
 * the slots' own solo flags. */
static int outside_solo(const move_model_t *m)
{
    for (int t = MMS_SLOT_TRACKS; t < m->n_tracks && t < MM_MAX_TRACKS; t++)
        if (m->track[t].mixer_valid && m->track[t].soloed) return 1;
    return 0;
}

static void levels_from_model(const move_model_t *now, const move_model_t *prev, int edge)
{
    if (now->master_valid) {
        const float v = db_to_lin(now->master_db);
        unsigned b; memcpy(&b, &v, sizeof b);
        atomic_store(&g_master_bits, b);
        atomic_store(&g_master_ok, 1);
    } else {
        atomic_store(&g_master_ok, 0);
    }
    /* TEMPO, Move's own number -- exact, where the MIDI clock Move emits can
     * only be measured to the block it lands in (shadow_transport.c). Not
     * while Move follows an external MIDI clock, or cannot say whether it
     * does: then the tempo playing is the incoming clock's, which this
     * parameter is not known to track, and the measured clock answers. */
    if (now->clock_sync == 0 && isfinite(now->tempo) && now->tempo >= 20.0 && now->tempo <= 999.0) {
        const float v = (float)now->tempo;
        unsigned b; memcpy(&b, &v, sizeof b);
        atomic_store(&g_tempo_bits, b);
        atomic_store(&g_tempo_ok, 1);
    } else {
        atomic_store(&g_tempo_ok, 0);
    }
    if (edge || now->metronome_on != prev->metronome_on)
        shadow_metronome_on = now->metronome_on ? 1 : 0;
    atomic_store(&g_n_tracks, now->n_tracks);
    if (edge || now->selected_track != prev->selected_track) {
        atomic_store(&g_sel_track, now->selected_track);
        atomic_fetch_add(&g_sel_seq, 1);
    }
    atomic_store(&g_outside_solo, outside_solo(now));
    /* A selection on track 4-7 has no slot: Schwung's selected slot stays. */
    if (now->selected_track >= 0 && now->selected_track < MMS_SLOT_TRACKS &&
        (edge || now->selected_track != prev->selected_track))
        atomic_store(&g_selected_pending, now->selected_track);
}

static void on_change(const move_model_t *now, const move_model_t *prev)
{
    if (!now->valid) return;
    shadow_control_t *ctl = g_ctl ? *g_ctl : NULL;
    int edge = !prev->valid || now->doc_gen != prev->doc_gen;
    levels_from_model(now, prev, edge);

    if (edge) {
        atomic_store(&g_edge_ms, now_ms());
        atomic_store(&g_gen, now->doc_gen);
        atomic_store(&g_active, 1);
        if (ctl) {
            ctl->move_doc_gen = now->doc_gen;
            ctl->move_model_ready = 1;
        }
        /* A new document: take the four slot tracks as levels -- once the UI has
         * switched to it (see "WHILE MISALIGNED" above). */
        /* A load whose mixer is not read yet must not be resynced from the
         * PREVIOUS document's: the owed resync waits for a complete one. */
        if (!mixer_complete(now)) atomic_store_explicit(&g_mx_valid, 0, memory_order_release);
        if (mixer_complete(now)) {
            publish_mixer(now);
            if (move_model_sync_misaligned()) {
                atomic_store_explicit(&g_resync_owed, 1, memory_order_release);
            } else {
                mop_t m = { .op = MOP_LEVELS };
                for (int t = 0; t < MMS_SLOT_TRACKS; t++) { m.mu[t] = now->track[t].muted; m.so[t] = now->track[t].soloed; }
                post_mix(&m);
            }
        }
        /* Name it now rather than at the next 1.4 s scan. The worker keeps
         * polling every tick until the generations agree, which covers a read
         * that races Move's Settings.json rewrite. */
        shadow_poll_current_set();
        edit_follow_on_change(now, prev, NULL, NULL, now_ms(), enqueue_cmd, NULL);   /* resets */
        ut_reset(&g_ut);              /* Move's history is the new document's */
        atomic_store(&g_claim_undo, 0);
        atomic_store(&g_claim_redo, 0);
        return;
    }

    {   /* clips deleted, restored by Undo, copied; pastes and their undo */
        ef_notes_t nn, pn;
        drain_intents();
        edited_notes(&nn, &pn);
        edit_follow_on_change(now, prev, &nn, &pn, now_ms(), enqueue_cmd, NULL);
    }

    /* Same document: edges only, so Schwung's own slot-mute controls hold
     * between Move gestures. Solo before mute is irrelevant -- Move's solo is
     * exclusive and shadow_apply_solo mirrors that. */
    if (mixer_complete(now)) publish_mixer(now);
    if (move_model_sync_misaligned()) {
        /* Still the outgoing set's slots: owe a resync, post nothing. */
        for (int t = 0; t < MMS_SLOT_TRACKS; t++) {
            const mm_track_t *a = &prev->track[t], *b = &now->track[t];
            if (a->mixer_valid && b->mixer_valid &&
                (a->soloed != b->soloed || a->muted != b->muted))
                atomic_store_explicit(&g_resync_owed, 1, memory_order_release);
        }
        return;
    }
    for (int t = 0; t < MMS_SLOT_TRACKS; t++) {        /* t is the slot */
        const mm_track_t *a = &prev->track[t], *b = &now->track[t];
        if (!a->mixer_valid || !b->mixer_valid) continue;
        if (a->soloed != b->soloed) { mop_t m = { .op = MOP_SOLO, .t = t, .v = b->soloed }; post_mix(&m); }
        if (a->muted != b->muted) { mop_t m = { .op = MOP_MUTE, .t = t, .v = b->muted }; post_mix(&m); }
        /* Track volume follows Move's EDGES, as mute does, so Schwung's own
         * slot volume holds between Move gestures (and a set's saved slot
         * levels are not overwritten on load). */
        if (a->volume != b->volume) {
            mop_t m = { .op = MOP_VOLUME, .t = t, .f = db_to_lin(b->volume) };
            post_mix(&m);
        }
    }
}

static void on_tick(const move_model_t *now)
{
    /* Modules' view of the set (move_info.h), from every published walk --
     * ahead of the active gate, which is about Schwung's own following. */
    move_info_publish(now, 1);
    pad_layout_set_drum_track(now && now->valid && now->selected_track >= 0 &&
                              now->selected_track < MM_MAX_TRACKS
                              ? now->track[now->selected_track].drum_rack : -1);
    if (!atomic_load_explicit(&g_active, memory_order_relaxed)) return;
    ef_notes_t nn, pn;
    drain_intents();
    edited_notes(&nn, &pn);
    /* The step menu's page: the same decoded notes, published for the SPI
     * callback (step_menu.c). */
    step_menu_publish_page(now, nn.notes, nn.n, &nn.ref);
    edit_follow_tick(now, &nn, &pn, now_ms(), enqueue_cmd, NULL);
    undo_tick(now);
}

void move_model_sync_init(shadow_control_t **control)
{
    g_ctl = control;
    move_model_set_tick_hook(on_tick);
    move_model_set_listener(on_change);
}
