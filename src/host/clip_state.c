/* clip_state.c — see clip_state.h for the three non-obvious rules. */

#include <string.h>
#include "clip_state.h"

int clip_pad_decode(int note, int *out_track, int *out_slot)
{
    if (note < CLIP_PAD_NOTE_MIN || note > CLIP_PAD_NOTE_MAX) return 0;
    /* Rows count DOWN from 92 as the track index goes up (note = 92 - 8t + s),
     * so the track falls out of (99 - note) / 8 -- not (92 - note) / 8, which
     * goes negative for track 1's own upper slots. */
    int t = (CLIP_PAD_NOTE_MAX - note) / 8;
    if (t < 0 || t >= CLIP_TRACKS) return 0;
    int s = note - (92 - 8 * t);
    if (s < 0 || s >= CLIP_SLOTS) return 0;
    if (out_track) *out_track = t;
    if (out_slot)  *out_slot  = s;
    return 1;
}

void clip_state_reset(clip_state_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    for (int t = 0; t < CLIP_TRACKS; t++) {
        st->tracks[t].clip_slot = -1;
        /* -1 is "not known", and 0 is a real row — the same distinction the
         * clip row itself has to keep. */
        st->tracks[t].selected_slot = -1;
        st->queued_slot[t] = -1;
        st->saw_stop[t] = 0;
        st->pending_start[t] = 0;
        st->pending_off_slot[t] = -1;
    }
}

/* Take a deferred ch-9 OFF at face value: the clip really stopped.
 *
 * This is the body of the old OFF branch, unchanged apart from running later.
 * saw_stop is set HERE and only here (plus its sibling in on_led's ON branch,
 * which is the replacement case and does not set it): a committed off is a
 * silence we watched, which is what lets the track's next clip anchor. Losing
 * that is a Project 1 bug -- a track that fell silent and could never anchor
 * again. */
static void clip_commit_pending_off(clip_state_t *st, int track)
{
    int slot = st->pending_off_slot[track];
    st->pending_off_slot[track] = -1;
    if (slot < 0) return;
    clip_track_state_t *tr = &st->tracks[track];
    /* Re-check identity: the deferral window is long enough for something
     * else (a seed, a set change) to have moved the track on, and clearing a
     * clip we are no longer claiming would erase a newer observation. */
    if (tr->identity_valid && tr->clip_slot == slot) {
        tr->clip_slot = -1;
        tr->anchor_valid = 0;
        st->saw_stop[track] = 1;
    }
}

void clip_state_expire_pending_off(clip_state_t *st, uint32_t pulses)
{
    if (!st) return;
    for (int t = 0; t < CLIP_TRACKS; t++) {
        if (st->pending_off_slot[t] < 0) continue;
        /* Still inside the window: the queue may yet arrive. A pulse count
         * that moved backwards is a restart, i.e. a different timeline, and
         * falls through to the commit rather than waiting out a grace it can
         * no longer measure. */
        if (pulses >= st->pending_off_pulse[t] &&
            pulses - st->pending_off_pulse[t] <= CLIP_OFF_GRACE_PULSES)
            continue;
        clip_commit_pending_off(st, t);
    }
}

/* Every playing clip returns to its top in lockstep with the counter
 * (measured 24/24 against the playhead), so anchor = 0 for everything we
 * already know is playing.
 *
 * Tracks whose identity we do NOT have stay unanchored: a clip could equally
 * have been launched after the start, and a refresh arriving later cannot
 * tell the two apart. Guessing 0 there would be confidently wrong. */
void clip_state_on_transport_start(clip_state_t *st)
{
    if (!st) return;
    /* A Start is a hard resync and it clears queued_slot below, so a deferred
     * off cannot survive it -- there is nothing left that could come along and
     * call it a replacement. Commit FIRST, so the loop below sees the track as
     * it really is: without this, a track whose clip had stopped would be
     * anchored at 0 as though it were still playing, and its pending_start --
     * the evidence that rescues a clip returning just after a Start -- would
     * never be set. */
    for (int t = 0; t < CLIP_TRACKS; t++) clip_commit_pending_off(st, t);
    for (int t = 0; t < CLIP_TRACKS; t++) {
        st->queued_slot[t] = -1;
        st->pending_start[t] = 0;
        if (st->tracks[t].identity_valid && st->tracks[t].clip_slot >= 0) {
            st->tracks[t].anchor_valid = 1;
            st->tracks[t].anchor_pulse = 0;
            st->tracks[t].anchor_source = CLIP_ANCHOR_START;
            st->saw_stop[t] = 0;
        } else {
            /* Nothing playing here yet. Anchors from before the reset are in
             * a dead timeline, but whatever comes up next began at THIS
             * start -- so leave saw_stop alone and remember the start.
             * Clearing saw_stop here is what stranded a track that fell
             * silent moments before the Start: the clip returned and had no
             * witnessed transition left to justify an anchor. */
            st->tracks[t].anchor_valid = 0;
            st->pending_start[t] = 1;
        }
    }
}

/* Record one pad's BASE COLOUR and re-decide which clip is selected.
 *
 * THE RULE, and it has to be statable: among the pads whose colour we have
 * seen on this track, the IDLE colour is the one most of them share. A pad
 * that is not idle is a candidate; the PLAYING pad is excluded, because a
 * playing clip is painted differently too and is a different question. If
 * exactly one candidate remains it is the selection. Anything else -- no
 * candidate, or several -- leaves the answer ALONE.
 *
 * Refusing on ambiguity rather than picking is the whole point: this feeds
 * the path that decides which clip a p-lock edits, and being confidently
 * wrong there writes automation onto a clip the user never touched.
 */
static void clip_state_note_base(clip_state_t *st, int track, int slot,
                                 uint8_t val, uint32_t pulses)
{
    if (!st || track < 0 || track >= CLIP_TRACKS) return;
    if (slot < 0 || slot >= CLIP_SLOTS) return;
    clip_track_state_t *tr = &st->tracks[track];
    tr->base_val[slot] = val;
    tr->base_seen |= (uint8_t)(1u << slot);
    tr->base_pulse[slot] = pulses;

    /* DECIDE ON THE CURRENT REPAINT, NOT ON ACCUMULATED HISTORY.
     *
     * Selecting a clip repaints the whole row at once, so the pads painted
     * alongside this one are the picture to read. Colours remembered from
     * minutes ago are a different picture — and mixing them is what made the
     * decode answer with a selection two clips stale, because an old value
     * still counted toward the majority and toward the candidates.
     *
     * A repaint arrives inside a couple of frames; CLIP_SEL_BURST_PULSES is
     * generous against that and still far short of anything a user could do
     * in between. */
    uint8_t fresh = 0;
    for (int i = 0; i < CLIP_SLOTS; i++) {
        if (!(tr->base_seen & (1u << i))) continue;
        const uint32_t d = pulses - tr->base_pulse[i];
        if (d <= CLIP_SEL_BURST_PULSES) fresh |= (uint8_t)(1u << i);
    }

    /* The modal colour is idle. With fewer than three pads painted there is
     * no majority to speak of, so nothing is decided. */
    int best = -1, best_n = 0;
    for (int i = 0; i < CLIP_SLOTS; i++) {
        if (!(fresh & (1u << i))) continue;
        int n = 0;
        for (int j = 0; j < CLIP_SLOTS; j++)
            if ((fresh & (1u << j)) && tr->base_val[j] == tr->base_val[i])
                n++;
        if (n > best_n) { best_n = n; best = i; }
    }
    if (best < 0 || best_n < 2) return;
    const uint8_t idle = tr->base_val[best];

    int cand = -1, ncand = 0;
    for (int i = 0; i < CLIP_SLOTS; i++) {
        if (!(fresh & (1u << i))) continue;
        if (tr->base_val[i] == idle) continue;
        if (tr->identity_valid && tr->clip_slot == i) continue;  /* playing */
        cand = i; ncand++;
    }
    if (ncand == 1) { tr->selected_slot = cand; return; }

    /* NO OCCUPIED PAD IS SELECTED, which is itself an observation: the user is
     * on an EMPTY slot. That is how a new clip is made, and it is the case
     * that matters most here.
     *
     * Measured 2026-09-17: an empty slot keeps its own colour whether or not
     * it is selected, so selecting one produces no "selected" pad anywhere on
     * the row. Reading that as ambiguity left the previous selection standing
     * and every p-lock on the new clip was keyed to the clip selected BEFORE
     * it — silently, on a clip the user was no longer looking at.
     *
     * We cannot say WHICH empty slot, and we do not need to: the honest
     * answer for a clip Move has not written yet is the PENDING placeholder,
     * which is what this feeds. */
    if (ncand == 0) tr->selected_slot = CLIP_SEL_EMPTY;
}

void clip_state_on_led(clip_state_t *st, uint8_t status, uint8_t d1,
                       uint8_t d2, uint32_t pulses, int running, int ui_mode)
{
    if (!st) return;

    st->last_pulse = pulses;
    st->seen_pulse = 1;

    /* Settle any overdue deferred stop BEFORE interpreting this event, so it
     * is read against the truth rather than against a verdict we owe. Cheap
     * and unconditional: four ints, and the loop returns at once when nothing
     * is pending. */
    clip_state_expire_pending_off(st, pulses);

    st->last_ui_mode = ui_mode;

    uint8_t type = status & 0xF0;
    if (type != 0x90 && type != 0x80) return;

    /* Only Session mode paints clips on these notes. See the header. */
    if (ui_mode != CLIP_UI_MODE_SESSION) return;

    int track, slot;
    if (!clip_pad_decode(d1, &track, &slot)) return;
    /* A set with more than 4 tracks scrolls: the row is a track inside the window. */
    track += st->track_window > 0 ? st->track_window : 0;
    if (track >= CLIP_TRACKS) return;

    int ch = status & 0x0F;
    int on = (type == 0x90) && d2 > 0;

    if (ch == CLIP_CH_QUEUED) {
        if (on) {
            st->queued_slot[track] = slot;
            /* A launch is queued here, so the ch-9 OFF that arrived just
             * BEFORE it was Move dropping the outgoing clip's pulsing, not the
             * clip stopping -- it keeps sounding until this launch lands.
             * Discard the deferral entirely rather than extending it: launch
             * quantize can be bars out, and a queue is positive evidence that
             * needs no deadline. Identity and anchor stay where they are until
             * the new clip's own ch-9 ON moves them.
             *
             * Deliberately does NOT set saw_stop -- see pending_off_slot. */
            st->pending_off_slot[track] = -1;
        }
        return;
    }
    /* THE BASE COLOUR CARRIES THE SELECTION, and this used to discard it
     * saying it carried no state. Measured 2026-09-17: selecting a clip
     * repaints its track's whole row, the selected pad taking a value no
     * other pad has. That is the only live statement of which clip is on
     * SCREEN, and without it the write path had to borrow the PLAYING row --
     * which sent p-locks to a clip the user was not editing, silently.
     *
     * Decoded relatively: see clip_track_state_t::selected_slot for why a
     * constant cannot work here. */
    if (ch != CLIP_CH_PLAYING && ch != CLIP_CH_QUEUED) {
        clip_state_note_base(st, track, slot, on ? d2 : 0, pulses);
        return;
    }
    if (ch != CLIP_CH_PLAYING) return;

    clip_track_state_t *tr = &st->tracks[track];

    if (on) {
        /* RULE 2. Only a launch we saw queued may move the anchor. A bare ON
         * is Move re-emitting the grid for a clip that has been playing all
         * along, and taking it as an anchor corrupts a correct phase. */
        int was_queued = (st->queued_slot[track] == slot);
        int slot_changed = (!tr->identity_valid || tr->clip_slot != slot);

        /* A deferred off on this track is resolved by this ON, and WHICH slot
         * it names decides how:
         *
         *   a DIFFERENT slot -- we watched the old clip's pulsing go out and
         *   this one come in, so this clip began just now. Same standing as
         *   saw_stop, and it is what keeps "choose a clip on a stopped track"
         *   anchoring now that the off no longer sets saw_stop itself.
         *
         *   the SAME slot -- the clip never stopped (a repaint, or a queue
         *   that was cancelled). No witness, so the existing anchor stands;
         *   treating it as a launch would re-anchor a correct phase, which is
         *   precisely rule 2. */
        int off_slot = st->pending_off_slot[track];
        int replaced = (off_slot >= 0 && off_slot != slot);
        st->pending_off_slot[track] = -1;

        tr->identity_valid = 1;
        tr->clip_slot = slot;

        /* Anchor only on a transition we WITNESSED: a queued launch, or a
         * clip starting on a track we watched fall silent. Both mean "this
         * began just now", which is what an anchor asserts.
         *
         * A slot that merely DIFFERS from what we remember is not evidence of
         * anything -- we may simply have been blind for a while (the scan is
         * gated during overtake). Anchoring on that would be the same guess
         * the refresh rule exists to refuse. */
        int witnessed = was_queued || st->saw_stop[track] || replaced;

        if (running && st->pending_start[track] && !was_queued &&
            pulses <= CLIP_START_GRACE_PULSES) {
            /* A Start said everything begins together; this track simply had
             * no identity at the time. Anchor at the START, not at the pulse
             * we happened to notice -- the repaint can lag a beat or two, and
             * anchoring where we noticed puts the lane that far out. */
            tr->anchor_valid = 1;
            tr->anchor_pulse = 0;
            tr->anchor_source = CLIP_ANCHOR_START;
        } else if (running && witnessed) {
            /* Snapped back to the boundary the launch was quantised to, rather
             * than anchored where the LED was noticed -- measured ~25 ms late,
             * and late by a growing NUMBER OF PULSES as tempo rises. See
             * CLIP_LAUNCH_SNAP_PULSES for the measurements and for why this is
             * a snap to the BEAT rather than a fixed correction. */
            uint32_t past = pulses % 24u;
            tr->anchor_valid = 1;
            tr->anchor_pulse = (past <= CLIP_LAUNCH_SNAP_PULSES)
                             ? pulses - past : pulses;
            tr->anchor_source = CLIP_ANCHOR_LAUNCH;
        } else if (slot_changed) {
            /* Identity is now right and the phase is not. Say so. */
            tr->anchor_valid = 0;
        }
        st->queued_slot[track] = -1;
        st->saw_stop[track] = 0;
        st->pending_start[track] = 0;
    } else {
        /* The playing clip's PULSING went out -- which is NOT the same as the
         * clip stopping, and the old comment here said it was ("nothing is
         * playing"). Move drops the animation when a replacement is QUEUED,
         * ~3.6 beats before the new clip starts, and the clip keeps sounding
         * for that whole window. Acting now stopped the user's automation
         * mid-bar while they could still hear the clip.
         *
         * So record the off and decide later; clip_commit_pending_off() does
         * what this branch used to do, once nothing has contradicted it. The
         * first off wins: a repeat cannot extend its own grace. */
        if (tr->identity_valid && tr->clip_slot == slot &&
            st->pending_off_slot[track] < 0) {
            st->pending_off_slot[track] = slot;
            st->pending_off_pulse[track] = pulses;
        }
    }
}

void clip_state_anchor_pending(clip_state_t *st, uint32_t pulses, int running)
{
    if (!st || !running) return;
    if (pulses > CLIP_START_GRACE_PULSES) return;
    for (int t = 0; t < CLIP_TRACKS; t++) {
        clip_track_state_t *tr = &st->tracks[t];
        if (!st->pending_start[t]) continue;
        if (!tr->identity_valid || tr->clip_slot < 0) continue;
        if (tr->anchor_valid) { st->pending_start[t] = 0; continue; }
        /* The Start said everything begins together; this track's identity
         * merely arrived afterwards. */
        tr->anchor_valid = 1;
        tr->anchor_pulse = 0;
        tr->anchor_source = CLIP_ANCHOR_START;
        st->pending_start[t] = 0;
    }
}

int clip_state_derive_anchor(clip_track_state_t *tr, uint32_t pulses,
                             int bar, int playhead_idx, double step_beats,
                             double loop_start, double loop_len)
{
    (void)loop_start;
    if (!tr) return 0;
    if (!tr->identity_valid || tr->clip_slot < 0) return 0;
    if (tr->anchor_valid) return 0;          /* never overwrite real evidence */
    if (bar < 1 || playhead_idx < 0 || playhead_idx > 15) return 0;
    if (!(step_beats > 0.0) || !(loop_len > 0.0)) return 0;

    double pos = ((double)(bar - 1) * 16.0 + (double)playhead_idx) * step_beats;
    /* A page past the end of the loop means the bar and the clip disagree --
     * a stale page, or the wrong track. Refuse rather than fold it. */
    if (pos >= loop_len) return 0;

    double back = pos * 24.0;
    if (back > (double)pulses) {
        /* The clip has looped since the transport started. Wind the anchor
         * forward by whole loops rather than producing a negative one. */
        double loop_pulses = loop_len * 24.0;
        if (!(loop_pulses > 0.0)) return 0;
        while (back > (double)pulses) back -= loop_pulses;
        if (back < 0.0) return 0;
    }
    tr->anchor_pulse = (uint32_t)(pulses - (uint32_t)(back + 0.5));
    tr->anchor_valid = 1;
    tr->anchor_source = CLIP_ANCHOR_DERIVED;
    return 1;
}

int clip_state_solve_common_start(uint32_t pulses, double pos_beats,
                                  double loop_len, uint32_t coarse_start,
                                  uint32_t bracket_pulses,
                                  uint32_t *out_start)
{
    if (!out_start) return 0;
    if (!(loop_len > 0.0) || pos_beats < 0.0) return 0;

    long loop_pulses = (long)(loop_len * 24.0 + 0.5);
    if (loop_pulses <= 0) return 0;

    /* Ambiguous if the bracket spans a whole loop or more: two candidates sit
     * inside it and nothing chooses between them. Answering anyway would be a
     * coin flip presented as a measurement. */
    if ((long)(2u * bracket_pulses) >= loop_pulses) return 0;

    long at = (long)pulses - (long)(pos_beats * 24.0 + 0.5);   /* == start mod loop */
    if (at < 0) return 0;

    /* Walk candidates back to the one nearest the coarse estimate. */
    long best = at;
    long bestd = best - (long)coarse_start; if (bestd < 0) bestd = -bestd;
    for (long c = at - loop_pulses; c >= 0; c -= loop_pulses) {
        long dd = c - (long)coarse_start; if (dd < 0) dd = -dd;
        if (dd < bestd) { bestd = dd; best = c; }
        else break;          /* moving away; candidates are monotonic */
    }
    /* The winner must actually lie inside the bracket, or our coarse estimate
     * and the sighting disagree and neither should be trusted. */
    if (bestd > (long)bracket_pulses) return 0;
    *out_start = (uint32_t)best;
    return 1;
}

int clip_state_share_anchor(clip_state_t *st, int src_track,
                            const double *loop_len)
{
    if (!st || !loop_len) return 0;
    if (src_track < 0 || src_track >= CLIP_TRACKS) return 0;
    const clip_track_state_t *src = &st->tracks[src_track];
    if (!src->anchor_valid) return 0;
    double ls = loop_len[src_track];
    if (!(ls > 0.0)) return 0;

    int n = 0;
    for (int t = 0; t < CLIP_TRACKS; t++) {
        if (t == src_track) continue;
        clip_track_state_t *tr = &st->tracks[t];
        if (!tr->identity_valid || tr->clip_slot < 0) continue;
        if (tr->anchor_valid) continue;          /* never overwrite */
        double lt = loop_len[t];
        if (!(lt > 0.0)) continue;

        /* Does this track's loop divide the source's? Compared in
         * SIXTEENTHS as integers: loop lengths are multiples of a step, and
         * fmod on doubles would make 16.0 / 4.0 a question about floating
         * point rather than about music. */
        long a = (long)(ls * 4.0 + 0.5);
        long b = (long)(lt * 4.0 + 0.5);
        if (b <= 0 || (a % b) != 0) continue;    /* unsound: leave unknown */

        tr->anchor_pulse = src->anchor_pulse;
        tr->anchor_valid = 1;
        tr->anchor_source = CLIP_ANCHOR_DERIVED;
        n++;
    }
    return n;
}

/* Apply one known common start to every track that lacks an anchor. No
 * divisibility question arises: this is the real start, not a loop boundary. */
int clip_state_apply_common_start(clip_state_t *st, uint32_t start)
{
    if (!st) return 0;
    int n = 0;
    for (int t = 0; t < CLIP_TRACKS; t++) {
        clip_track_state_t *tr = &st->tracks[t];
        if (!tr->identity_valid || tr->clip_slot < 0) continue;
        if (tr->anchor_valid) continue;       /* never overwrite evidence */
        tr->anchor_pulse = start;
        tr->anchor_valid = 1;
        tr->anchor_source = CLIP_ANCHOR_DERIVED;
        n++;
    }
    return n;
}

int clip_phase_beats(const clip_track_state_t *t, uint32_t pulses,
                     double loop_start, double loop_len, double *out_beats)
{
    if (!t || !out_beats) return 0;
    if (!t->identity_valid || t->clip_slot < 0) return 0;
    if (!t->anchor_valid) return 0;
    if (!(loop_len > 0.0)) return 0;
    if (pulses < t->anchor_pulse) return 0;   /* pre-anchor: not our timeline */

    double elapsed = (double)(pulses - t->anchor_pulse) / 24.0;
    double phase = elapsed - loop_len * (double)(long long)(elapsed / loop_len);
    if (phase < 0.0) phase = 0.0;
    *out_beats = loop_start + phase;
    return 1;
}

/* ---- playhead ring (see clip_state.h) ---------------------------------- */
static clip_playhead_ev_t ph_ring[CLIP_PH_RING];
static volatile unsigned  ph_head;   /* SPI callback */
static unsigned           ph_tail;   /* worker        */

/* The most recent observation, kept beside the ring rather than in it: the
 * ring is drained by the worker and this is read on the callback, so sharing
 * one cursor would make each consumer's read depend on the other's. */
static volatile uint8_t  ph_last_idx;
static volatile uint32_t ph_last_pulses;
static volatile int      ph_last_valid;

int clip_playhead_last(uint8_t *out_idx, uint32_t *out_pulses)
{
    if (!out_idx || !out_pulses) return 0;
    if (!__atomic_load_n(&ph_last_valid, __ATOMIC_ACQUIRE)) return 0;
    *out_idx    = ph_last_idx;
    *out_pulses = ph_last_pulses;
    return 1;
}

void clip_playhead_record(uint8_t idx, uint32_t pulses)
{
    ph_last_idx    = idx;
    ph_last_pulses = pulses;
    __atomic_store_n(&ph_last_valid, 1, __ATOMIC_RELEASE);

    unsigned h = ph_head;
    ph_ring[h % CLIP_PH_RING].idx = idx;
    ph_ring[h % CLIP_PH_RING].pulses = pulses;
    __atomic_store_n(&ph_head, h + 1, __ATOMIC_RELEASE);
}

int clip_playhead_take(clip_playhead_ev_t *out, int max)
{
    unsigned h = __atomic_load_n(&ph_head, __ATOMIC_ACQUIRE);
    int n = 0;
    /* Lapped: drop to the newest window rather than report stale events as
     * if they were current. */
    if (h - ph_tail > CLIP_PH_RING) ph_tail = h - CLIP_PH_RING;
    while (ph_tail != h && n < max) {
        out[n++] = ph_ring[ph_tail % CLIP_PH_RING];
        ph_tail++;
    }
    return n;
}

/* The SELECTED clip on `track`, or -1 when it is not known.
 *
 * Read by the write path (a p-lock edits the clip on SCREEN), never by
 * playback, which wants the clip that is SOUNDING. Keeping the two questions
 * apart is the point of this whole field. */
int clip_state_selected_slot(const clip_state_t *st, int track)
{
    if (!st || track < 0 || track >= CLIP_TRACKS) return -1;
    return st->tracks[track].selected_slot;
}
