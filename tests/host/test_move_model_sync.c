/* move_model_sync.c driven by synthetic model snapshots: LEVELS on a new
 * document, EDGES within one, the set poll on the edge, and the generation
 * handshake that gates autosave. The mutators are recording stubs. */
#define _GNU_SOURCE   /* CLOCK_MONOTONIC under -std=c11 on Linux */
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "move_model.h"
#include "move_model_sync.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- stubs for what move_model_sync.c calls ---------------------------- */
/* The step menu's page publisher (step_menu.c pulls in the chain slots and
 * the LED cache); its own logic is tests/host/test_step_menu.c. */
void step_menu_publish_page(const move_model_t *m, const mm_note_t *notes, int n,
                            const mm_clip_ref_t *ref) { (void)m; (void)notes; (void)n; (void)ref; }
static move_model_listener_fn g_fn;
void move_model_set_listener(move_model_listener_fn fn) { g_fn = fn; }
static int n_mix, mix_mu[4], mix_so[4], n_mute, n_solo, n_poll, last_slot, last_val;
void shadow_apply_mix_state(const int muted[4], const int soloed[4])
{
    n_mix++;
    memcpy(mix_mu, muted, sizeof mix_mu);
    memcpy(mix_so, soloed, sizeof mix_so);
}
void shadow_apply_mute(int slot, int v) { n_mute++; last_slot = slot; last_val = v; }
void shadow_apply_solo(int slot, int v) { n_solo++; last_slot = slot; last_val = v; }
/* A solo on track 5-8: the mix flag, never a slot's own solo. */
static int outside_solo = -1;
void shadow_apply_outside_solo(int on) { outside_solo = on; }
volatile int shadow_song_outside_solo = 0;   /* Song.abl's answer (shadow_chain_mgmt.c) */
static int n_vol, vol_slot; static float vol_val;
void shadow_apply_volume(int slot, float v) { n_vol++; vol_slot = slot; vol_val = v; }
volatile int shadow_metronome_on = 0;
void shadow_poll_current_set(void) { n_poll++; }
static move_model_tick_fn g_tick;
void move_model_set_tick_hook(move_model_tick_fn fn) { g_tick = fn; }
int move_model_get(move_model_t *out) { memset(out, 0, sizeof *out); return 0; }
const char *move_model_quant_name(int v) { (void)v; return NULL; }
int move_model_edited_notes(int previous, const mm_note_t **notes, mm_clip_ref_t *ref)
{ (void)previous; if (notes) *notes = NULL; if (ref) memset(ref, 0, sizeof *ref); return -1; }
void shadow_log(const char *m) { (void)m; }
/* When the published set read last CHANGED (0 = never read). */
static uint64_t fake_read_ms = 0;
uint64_t shadow_set_pages_last_read_ms(void) { return fake_read_ms; }
/* The reader's liveness: "just published" unless a test says otherwise. */
#include <time.h>
static long long fake_pub_age_ms = 0;   /* -1: never published */
uint64_t move_model_last_publish_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    return fake_pub_age_ms < 0 ? 0 : now - (uint64_t)fake_pub_age_ms;
}
/* Mix changes are POSTED by the reader and applied on the SPI thread: a
 * listener call is followed by the drain, as the shim's frame would. */
#define FIRE(a, b) do { g_fn((a), (b)); move_model_sync_apply_pending(); } while (0)

/* Clip events now travel as lane COMMANDS through the ring the SPI callback
 * drains: count what comes out. */
static uint32_t del_mask; static int n_del, n_copy, cp_t, cp_src, cp_dst;
static int n_jrn, jrn_slot; static char jrn_val[64];
static void drain_cmds(void)
{
    int slot; char k[24], v[MMS_CMD_VAL];
    while (move_model_sync_pop_cmd(&slot, k, sizeof k, v, sizeof v)) {
        if (!strcmp(k, "lanes:journal")) { n_jrn++; jrn_slot = slot; snprintf(jrn_val, sizeof jrn_val, "%s", v); }
        int t, s, a, b;
        if (!strcmp(k, "lanes:stash") && sscanf(v, "%d %d", &t, &s) == 2) { n_del++; del_mask |= 1u << (t * 8 + s); }
        if (!strcmp(k, "lanes:copy_clip") && sscanf(v, "%d %d", &a, &b) == 2) { n_copy++; cp_t = slot; cp_src = a; cp_dst = b; }
    }
}

static void drain_cmds(void);
static void reset(void)
{
    drain_cmds();
    n_mix = n_mute = n_solo = n_poll = n_del = n_copy = 0;
    last_slot = last_val = -1;
    del_mask = 0;
}
static mm_clip_t clip(uint64_t id, uint32_t hash)
{
    mm_clip_t c;
    memset(&c, 0, sizeof c);
    c.exists = 1; c.clip_id = id; c.notes_len = hash ? 40 : 0; c.notes_hash = hash;
    c.region_end = 4; c.loop_end = 4; c.loop_on = 1;
    return c;
}

static move_model_t doc(uint32_t gen)
{
    move_model_t m;
    memset(&m, 0, sizeof m);
    m.valid = 1;
    m.doc_gen = gen;
    m.n_tracks = 4;
    for (int t = 0; t < 4; t++) m.track[t].mixer_valid = 1;
    return m;
}

int main(void)
{
    static shadow_control_t ctl;
    shadow_control_t *ctlp = &ctl;
    move_model_sync_init(&ctlp);
    CHECK(g_fn != NULL);
    CHECK(!move_model_sync_active());
    CHECK(move_model_sync_gen() == 0);      /* not active: reads as aligned (0 == 0) */
    CHECK(!move_model_sync_misaligned());

    /* First valid snapshot after boot: a new document -> all four as LEVELS,
     * an immediate set poll, and the generation published. */
    move_model_t none;
    memset(&none, 0, sizeof none);
    move_model_t a = doc(1);
    a.track[1].muted = 1;
    a.track[2].soloed = 1;
    reset();
    FIRE(&a, &none);
    /* ...but NOT applied while misaligned: the slots still belong to the set
     * the UI has not switched away from yet. */
    CHECK(n_mix == 0);
    CHECK(n_poll == 1);
    CHECK(n_mute == 0 && n_solo == 0);
    CHECK(move_model_sync_active());
    CHECK(ctl.move_model_ready == 1 && ctl.move_doc_gen == 1);
    CHECK(move_model_sync_misaligned());    /* set_doc_gen still 0 */
    CHECK(!move_model_sync_settled());       /* the edge was just now */
    /* The UI acks: the owed levels land on the next frame, once. */
    ctl.set_doc_gen = 1;
    move_model_sync_apply_pending();
    CHECK(n_mix == 1 && mix_mu[1] == 1 && mix_mu[0] == 0 && mix_so[2] == 1);
    move_model_sync_apply_pending();
    CHECK(n_mix == 1);

    /* Within the same document: EDGES only. Muting track 4 applies exactly
     * that, and does not re-level the rest (Schwung's own slot mute holds). */
    move_model_t b = a;
    b.track[3].muted = 1;
    reset();
    FIRE(&b, &a);
    CHECK(n_mix == 0 && n_poll == 0);
    CHECK(n_mute == 1 && last_slot == 3 && last_val == 1);

    /* An unrelated change (a clip, say) moves no mixer state at all. */
    move_model_t c = b;
    c.track[0].slot[0].exists = 1;
    reset();
    FIRE(&c, &b);
    CHECK(n_mix == 0 && n_mute == 0 && n_solo == 0 && n_poll == 0);

    /* Exclusive solo moving from track 3 to track 1: two edges. */
    move_model_t d = c;
    d.track[2].soloed = 0;
    d.track[0].soloed = 1;
    reset();
    FIRE(&d, &c);
    CHECK(n_solo == 2);

    /* A track whose mixer was not read contributes no edge. */
    move_model_t e = d, f = d;
    e.track[1].mixer_valid = 0;
    f.track[1].mixer_valid = 0;
    f.track[1].muted = 0;
    reset();
    FIRE(&f, &e);
    CHECK(n_mute == 0);

    /* A set load: new generation -> another poll, and levels OWED. */
    move_model_t g = doc(2);
    g.track[0].muted = 1;
    reset();
    FIRE(&g, &d);
    CHECK(n_mix == 0 && n_poll == 1 && ctl.move_doc_gen == 2);

    /* THE LEAK (2026-11-03): between Move's load and the UI's switch, the UI
     * saves the OUTGOING set from the live slots. Nothing of the incoming
     * set's mixer may reach them first -- neither the load's levels nor a
     * gesture inside the window. */
    move_model_t g2 = g;
    g2.track[2].muted = 1;
    g2.track[1].volume = -12.0;
    reset(); n_vol = 0;
    FIRE(&g2, &g);
    CHECK(n_mix == 0 && n_mute == 0 && n_solo == 0 && n_vol == 0);
    /* Aligned: ONE resync from Move's LATEST mixer, gesture included; the
     * volume is not replayed (the UI restores the set's own slot levels). */
    ctl.set_doc_gen = 2;
    move_model_sync_apply_pending();
    CHECK(n_mix == 1 && mix_mu[0] == 1 && mix_mu[2] == 1 && mix_mu[1] == 0 && n_vol == 0);
    reset();

    /* ...but an incomplete mixer is never taken as a level. */
    move_model_t h = doc(3);
    h.track[0].mixer_valid = 0;
    reset();
    FIRE(&h, &g);
    CHECK(n_mix == 0 && n_poll == 1);

    /* Alignment is the two generations agreeing. */
    ctl.set_doc_gen = 3;
    CHECK(!move_model_sync_misaligned());

    /* An invalid snapshot changes nothing. */
    move_model_t bad = doc(9);
    bad.valid = 0;
    reset();
    FIRE(&bad, &h);
    CHECK(n_mix == 0 && n_poll == 0 && ctl.move_doc_gen == 3);

    /* ---- clip events, within one document -------------------------------- */
    move_model_t p = doc(3), q;
    p.track[1].slot[0] = clip(100, 0xabc);
    p.track[1].slot[2] = clip(101, 0x777);
    /* delete track 2 slot 3 -> bit 1*8+2 */
    q = p; memset(&q.track[1].slot[2], 0, sizeof(mm_clip_t));
    reset(); FIRE(&q, &p); drain_cmds();
    CHECK(n_del == 1 && del_mask == (1u << 10) && n_copy == 0);
    /* deleted and REMADE in the same slot within one tick: still a deletion */
    q = p; q.track[1].slot[2] = clip(202, 0x777);
    reset(); FIRE(&q, &p); drain_cmds();
    CHECK(n_del == 1 && del_mask == (1u << 10));
    /* Move's Copy: slot 0 duplicated into slot 5 */
    q = p; q.track[1].slot[5] = clip(300, 0xabc);
    reset(); FIRE(&q, &p); drain_cmds();
    CHECK(n_copy == 1 && cp_t == 1 && cp_src == 0 && cp_dst == 5 && n_del == 0);
    /* a new clip with different notes is not a copy */
    q = p; q.track[1].slot[5] = clip(301, 0x999);
    reset(); FIRE(&q, &p); drain_cmds();
    CHECK(n_copy == 0);
    /* two EMPTY clips are not a copy either */
    move_model_t r = p; r.track[2].slot[0] = clip(400, 0);
    q = r; q.track[2].slot[1] = clip(401, 0);
    reset(); FIRE(&q, &r); drain_cmds();
    CHECK(n_copy == 0);
    /* an edit in place (same id, new notes) is neither */
    q = p; q.track[1].slot[0].notes_hash = 0xdef;
    reset(); FIRE(&q, &p); drain_cmds();
    CHECK(n_copy == 0 && n_del == 0);
    /* a SET LOAD replaces every id: never read as deletions */
    move_model_t z = doc(4);
    z.track[1].slot[0] = clip(900, 0xabc);
    reset(); FIRE(&z, &p); drain_cmds();
    CHECK(n_del == 0 && n_copy == 0 && n_mix == 0);   /* levels owed until aligned */

    /* ---- ONE UNDO: the press path, end to end ---------------------------
     * Move's stack top is (0x10, 1); Schwung p-locks on slot 2; Undo is
     * swallowed (both edges) and becomes that slot's journal undo. */
    {
        move_model_t u = z;
        u.hist_valid = 1; u.hist_undo_node = 0x10; u.hist_undo_nbr = 1;
        CHECK(g_tick != NULL);
        reset(); n_jrn = 0;
        g_tick(&u);
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 0);          /* nothing of ours yet */
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 0);
        move_model_sync_on_lane_edit(2, 0x80000001u, 1);
        g_tick(&u);
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 1);          /* ours: swallowed */
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 1);            /* and its release */
        g_tick(&u); drain_cmds();
        CHECK(n_jrn == 1 && jrn_slot == 2 && strcmp(jrn_val, "undo 2147483649") == 0);
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 0);          /* next Undo is Move's */
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 0);

        /* Shift+Undo is Redo, and ours comes back first. */
        CHECK(move_model_sync_on_midi(0xB0, 49, 127) == 0);          /* Shift reaches Move */
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 1);
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 1);
        CHECK(move_model_sync_on_midi(0xB0, 49, 0) == 0);
        g_tick(&u); drain_cmds();
        CHECK(n_jrn == 2 && strcmp(jrn_val, "redo 2147483649") == 0);

        /* Move makes an edit: Undo is Move's again. */
        move_model_t v2 = u; v2.hist_undo_node = 0x20; v2.hist_undo_nbr = 2;
        g_tick(&v2);
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 0);
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 0);

        /* An unreadable stack claims nothing, whatever the timeline holds. */
        move_model_sync_on_lane_edit(1, 0x80000001u, 1);
        move_model_t blind = v2; blind.hist_valid = 0;
        g_tick(&blind);
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 0);
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 0);

        /* A STALLED READER CLAIMS NOTHING. The claim it last published is
         * about a Move history it has stopped reading: Move edits made
         * meanwhile are invisible to it, so swallowing Undo would undo the
         * wrong thing and leave Move's own Undo undone. */
        g_tick(&v2);
        move_model_sync_on_lane_edit(3, 0x80000002u, 1);
        g_tick(&v2);
        fake_pub_age_ms = 5000;                                      /* reader stopped */
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 0);          /* Move gets it */
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 0);            /* and its release */
        fake_pub_age_ms = 0;

        /* A CLAIM MOVE OUTRAN: swallowed, then refused by the timeline
         * because Move pushed an edit between the claim and the take. It is
         * counted (and logged) rather than vanishing. */
        const unsigned refused0 = move_model_sync_undo_refused();
        const int jrn0 = n_jrn;
        CHECK(move_model_sync_on_midi(0xB0, 56, 127) == 1);          /* live again: ours */
        CHECK(move_model_sync_on_midi(0xB0, 56, 0) == 1);
        move_model_t v3 = v2; v3.hist_undo_node = 0x30; v3.hist_undo_nbr = 3;
        g_tick(&v3); drain_cmds();
        CHECK(n_jrn == jrn0);
        CHECK(move_model_sync_undo_refused() == refused0 + 1);
    }

    /* ---- the reader posts, the SPI thread applies ----------------------- */
    {
        move_model_t p1 = doc(7), p2;
        FIRE(&p1, &h);
        ctl.set_doc_gen = 7; move_model_sync_apply_pending();   /* aligned */
        reset();
        p2 = p1; p2.track[2].muted = 1;
        g_fn(&p2, &p1);                                   /* posted only */
        CHECK(n_mute == 0);
        move_model_sync_apply_pending();                  /* ...applied here */
        CHECK(n_mute == 1 && last_slot == 2 && last_val == 1);
    }

    /* ---- ACTIVE MEANS LIVE ---------------------------------------------- */
    CHECK(move_model_sync_active());
    fake_pub_age_ms = 5000;                               /* reader stopped 5 s ago */
    CHECK(!move_model_sync_active());
    CHECK(move_model_sync_gen() == 0);
    CHECK(!move_model_sync_misaligned());                 /* a dead model gates nothing */
    move_model_sync_housekeep();
    CHECK(ctl.move_model_ready == 0);                     /* ...and the UI is told */
    fake_pub_age_ms = 0;
    move_model_sync_housekeep();
    CHECK(ctl.move_model_ready == 1);
    fake_pub_age_ms = -1;
    CHECK(!move_model_sync_active());                     /* never published */
    fake_pub_age_ms = 0;

    /* ---- THE MISALIGNMENT GIVE-UP CANNOT BE STARVED ----------------------
     * The give-up keys on "no NEW read since the load", never on "nothing
     * published": the worker republishes the same read every tick while
     * misaligned, so a publish clock never goes quiet. The case that needs
     * it: the UI's one `set_aligned` ack was lost. Every consume re-reads the
     * set it already switched to, the same-set path refuses (no ack), the
     * flag is clear -- and before this, autosave stayed off for the session. */
    {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t e0 = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
        move_model_t la = doc(50);
        FIRE(&la, &h);                                     /* the load edge, at ~e0 */
        ctl.set_doc_gen = 49;                              /* the ack never landed */
        ctl.ui_flags = 0;                                  /* the UI cleared the flag */

        /* No read at all: the original give-up, 15 s after the edge. */
        fake_read_ms = 0;
        move_model_sync_housekeep_at(e0 + 14000);
        CHECK(ctl.set_doc_gen == 49);
        move_model_sync_housekeep_at(e0 + 15500);
        CHECK(ctl.set_doc_gen == 50);

        /* The lost ack: the new set's read landed 300 ms after the edge and
         * has been republished unchanged ever since. */
        ctl.set_doc_gen = 49;
        fake_read_ms = e0 + 300;
        move_model_sync_housekeep_at(e0 + 10000);
        CHECK(ctl.set_doc_gen == 49);                      /* still inside the window */
        move_model_sync_housekeep_at(e0 + 16000);
        CHECK(ctl.set_doc_gen == 50);                      /* it gives up */

        /* A read that CHANGED recently is pending, and is never forced over. */
        ctl.set_doc_gen = 49;
        fake_read_ms = e0 + 15500;
        move_model_sync_housekeep_at(e0 + 16000);
        CHECK(ctl.set_doc_gen == 49);
        move_model_sync_housekeep_at(e0 + 15500 + 15001);
        CHECK(ctl.set_doc_gen == 50);

        /* SET_CHANGED up means the UI has work to do: never. */
        ctl.set_doc_gen = 49;
        ctl.ui_flags = SHADOW_UI_FLAG_SET_CHANGED;
        move_model_sync_housekeep_at(e0 + 60000);
        CHECK(ctl.set_doc_gen == 49);
        ctl.ui_flags = 0;
        fake_read_ms = 0;
    }

    /* ---- MIXER AND TRANSPORT FACTS from the model ------------------------ */
    {
        move_model_t a2 = doc(40), b2;
        a2.master_valid = 1; a2.master_db = -70.0; a2.metronome_on = 1; a2.selected_track = 2;
        FIRE(&a2, &h);                                     /* a new document: levels */
        ctl.set_doc_gen = 40; move_model_sync_apply_pending();      /* aligned */
        float mvl = -1;
        CHECK(move_model_sync_master_volume(&mvl) && mvl == 0.0f);          /* the knob's bottom is SILENCE */
        CHECK(shadow_metronome_on == 1);
        CHECK(move_model_sync_take_selected() == 2);
        CHECK(move_model_sync_take_selected() == -1);                     /* once */

        b2 = a2; b2.master_db = -6.0;
        FIRE(&b2, &a2);
        CHECK(move_model_sync_master_volume(&mvl) && fabsf(mvl - 0.501187f) < 1e-4f);
        b2.master_db = 0.0; a2 = b2; FIRE(&b2, &a2);
        CHECK(move_model_sync_master_volume(&mvl) && fabsf(mvl - 1.0f) < 1e-6f);

        /* Track volume follows EDGES (Schwung's own slot level holds between). */
        a2 = b2; n_vol = 0;
        b2.track[1].volume = -12.0;
        FIRE(&b2, &a2);
        CHECK(n_vol == 1 && vol_slot == 1 && fabsf(vol_val - 0.251189f) < 1e-4f);
        a2 = b2; n_vol = 0;
        FIRE(&b2, &a2);                                     /* nothing moved */
        CHECK(n_vol == 0);
        /* ...and a set load does not overwrite the set's saved slot levels. */
        move_model_t c2 = doc(41); c2.track[1].volume = -30.0; n_vol = 0;
        FIRE(&c2, &b2);
        CHECK(n_vol == 0);

        /* Metronome off, selection moved. */
        move_model_t d2 = c2; d2.metronome_on = 0; d2.selected_track = 3;
        FIRE(&d2, &c2);
        CHECK(shadow_metronome_on == 0 && move_model_sync_take_selected() == 3);

        /* TRACKS PAST 4: track 5-8 has no slot. Selecting it posts nothing
         * (the selected slot stays), and its mixer edges post no slot op. */
        {
            ctl.set_doc_gen = d2.doc_gen;                    /* aligned, or nothing posts at all */
            move_model_sync_apply_pending();
            move_model_t a8 = d2, b8;
            a8.n_tracks = 8;
            for (int t = 4; t < 8; t++) a8.track[t].mixer_valid = 1;
            b8 = a8; b8.selected_track = 4;
            uint32_t seq0 = 0, seq1 = 0;
            int nt = 0, st = -9;
            move_model_sync_tracks(NULL, NULL, &seq0);
            FIRE(&b8, &a8);
            CHECK(move_model_sync_take_selected() == -1);
            /* ...but the track window still hears it: count, selection, counter. */
            CHECK(move_model_sync_tracks(&nt, &st, &seq1) && nt == 8 && st == 4 && seq1 != seq0);
            seq0 = seq1;
            FIRE(&b8, &b8);                                   /* nothing moved: counter holds */
            move_model_sync_tracks(NULL, NULL, &seq1);
            CHECK(seq1 == seq0);
            a8 = b8; b8.selected_track = 7;
            FIRE(&b8, &a8);
            CHECK(move_model_sync_take_selected() == -1);
            a8 = b8; b8.selected_track = 1;                  /* back to a slot track */
            FIRE(&b8, &a8);
            CHECK(move_model_sync_take_selected() == 1);
            reset(); n_vol = 0;
            a8 = b8; b8.track[4].muted = 1; b8.track[5].soloed = 1; b8.track[7].volume = -20.0;
            FIRE(&b8, &a8);
            CHECK(n_mute == 0 && n_solo == 0 && n_vol == 0 && n_mix == 0);
            /* ...but Move's solo is global: track 6 soloed silences the slots,
             * through the mix flag only. */
            CHECK(outside_solo == 1);
            {
                move_model_t u = b8; u.track[5].soloed = 0;
                FIRE(&u, &b8);
                CHECK(outside_solo == 0);
                /* A slot track's solo goes through the slot, not this flag. */
                move_model_t w2 = u; w2.track[2].soloed = 1;
                FIRE(&w2, &u);
                CHECK(outside_solo == 0);
                FIRE(&u, &w2);
                FIRE(&b8, &u);
                CHECK(outside_solo == 1);
                /* A solo on a track past n_tracks is not read. */
                move_model_t v = u; v.n_tracks = 4; v.track[5].soloed = 1;
                FIRE(&v, &u);
                CHECK(outside_solo == 0);
                /* A dead model drops it: nothing else would ever clear it. */
                FIRE(&b8, &v);
                CHECK(outside_solo == 1);
                fake_pub_age_ms = 5000;
                move_model_sync_apply_pending();
                CHECK(outside_solo == 0);
                CHECK(!move_model_sync_tracks(&nt, &st, NULL) && nt == 0 && st == -1);
                /* No model: Song.abl's answer (boot, set change) applies... */
                shadow_song_outside_solo = 1;
                move_model_sync_apply_pending();
                CHECK(outside_solo == 1);
                shadow_song_outside_solo = 0;
                move_model_sync_apply_pending();
                CHECK(outside_solo == 0);
                /* ...until the model runs: then the model decides, and the
                 * file's answer is spent, so a later dropout cannot revive it. */
                shadow_song_outside_solo = 1;
                fake_pub_age_ms = 0;
                move_model_sync_apply_pending();
                CHECK(outside_solo == 1);
                CHECK(shadow_song_outside_solo == 0);
                {
                    move_model_t q = b8; q.track[5].soloed = 0;
                    FIRE(&q, &b8);
                    CHECK(outside_solo == 0);          /* the model says no solo */
                    FIRE(&b8, &q);
                }
                fake_pub_age_ms = 5000;
                move_model_sync_apply_pending();
                CHECK(outside_solo == 0);
                fake_pub_age_ms = 0;
                move_model_sync_apply_pending();
                CHECK(outside_solo == 1);
            }
            /* ...while track 4's own mute still reaches slot 3. */
            a8 = b8; b8.track[3].muted = !a8.track[3].muted;
            FIRE(&b8, &a8);
            CHECK(n_mute == 1 && last_slot == 3);
            /* A track 5-8 clip deleted: no lane command for any slot. */
            a8 = b8; a8.track[4].slot[0] = clip(700, 0xabc); a8.track[6].slot[1] = clip(701, 0xabc);
            b8 = a8; memset(&b8.track[4].slot[0], 0, sizeof(mm_clip_t));
            b8.track[6].slot[2] = clip(702, 0xabc);           /* and a "copy" on track 7 */
            reset(); FIRE(&b8, &a8); drain_cmds();
            CHECK(n_del == 0 && n_copy == 0);
        }

        /* No output mixer read: no claim, the fallback keeps it. */
        move_model_t e2 = d2; e2.master_valid = 0;
        FIRE(&e2, &d2);
        CHECK(!move_model_sync_master_volume(&mvl));
        /* A dead model claims nothing either. */
        move_model_t f2 = d2; FIRE(&f2, &e2);
        fake_pub_age_ms = 5000;
        CHECK(!move_model_sync_master_volume(&mvl));
        fake_pub_age_ms = 0;
    }

    /* ---- TEMPO: Move's own number, for get_bpm() -------------------------
     * Exact where the measured clock can only be as good as the block a tick
     * lands in. Withheld while Move follows an external MIDI clock, or cannot
     * say whether it does: the playing tempo is then the incoming clock's. */
    {
        float bpm = -1;
        move_model_t a3 = doc(60), b3;
        a3.tempo = 121.5; a3.clock_sync = 0;
        FIRE(&a3, &h);
        CHECK(move_model_sync_tempo(&bpm) && bpm == 121.5f);
        b3 = a3; b3.tempo = 87.25;                          /* followed on a change */
        FIRE(&b3, &a3);
        CHECK(move_model_sync_tempo(&bpm) && bpm == 87.25f);
        a3 = b3; b3.clock_sync = 1;                         /* synced to external clock */
        FIRE(&b3, &a3);
        CHECK(!move_model_sync_tempo(&bpm));
        a3 = b3; b3.clock_sync = 255;                       /* this firmware cannot say */
        FIRE(&b3, &a3);
        CHECK(!move_model_sync_tempo(&bpm));
        a3 = b3; b3.clock_sync = 0; b3.tempo = 0.0;         /* no sane tempo read */
        FIRE(&b3, &a3);
        CHECK(!move_model_sync_tempo(&bpm));
        a3 = b3; b3.tempo = 140.0;
        FIRE(&b3, &a3);
        CHECK(move_model_sync_tempo(&bpm) && bpm == 140.0f);
        fake_pub_age_ms = 5000;                             /* a dead model claims nothing */
        CHECK(!move_model_sync_tempo(&bpm));
        fake_pub_age_ms = 0;
    }

    if (fails) { printf("test_move_model_sync: %d FAILED\n", fails); return 1; }
    printf("test_move_model_sync: PASS\n");
    return 0;
}
