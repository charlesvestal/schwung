/* move_model.h -- read Move's LIVE song model out of its own memory.
 *
 * Move's set is a flip document (Ableton/Ohm Force's open-source data-model
 * framework, github.com/ohmtech/flip-public; the classes are `live.Song`,
 * `live.Track`, `live.ClipSlot`, `live.Clip`, `live.ClipRegion`, ...).
 * The shim is LD_PRELOADed into MoveOriginal, so the document is in OUR
 * address space. Everything the automation lanes spent 365 lines inferring
 * from LEDs, step-strip pixels and a Song.abl that is ~10 s stale is simply
 * there, current to the frame:
 *
 *   - which clip slots hold a clip, each clip's region and loop, in beats
 *   - which slot each track is PLAYING (or, stopped, has selected), and the
 *     transport beat it started on -- the quantised launch boundary, exact
 *   - the selected track, each clip's step-editor scroll position
 *   - tempo, time signature, and (firmware-pinned) run state + beat clock
 *
 * THREE RULES THAT ARE NOT OBVIOUS
 *
 * Offsets are resolved BY NAME, at runtime. flip keeps a registry of every
 * model class (`flip::ClassBase`) with its members' names and a tiny accessor
 * stub per member (`add x0, x0, #off; ret`). We find the registry by the class
 * NAME strings and decode the stubs, so a firmware that reorders fields still
 * resolves. Only two facts are pinned to a build: the offsets of the run flag
 * and the beat clock inside the transport's control-message slot, which is a
 * Move template, not a flip member. They are gated on MoveOriginal's GNU
 * build-id and report "unknown" on any other build.
 *
 * Every pointer hop is FAULT-SAFE. Move mutates the document on its own main
 * thread while we read it from ours. All reads go through process_vm_readv()
 * on our own pid, which returns EFAULT for an unmapped address instead of
 * raising SIGSEGV inside MoveOriginal. A walk that races an edit can therefore
 * read garbage but cannot crash; a snapshot is taken twice and published only
 * when both agree.
 *
 * The FSong object SURVIVES set loads (measured: same address, contents
 * replaced in place), so the expensive part -- a heap scan for it -- runs once
 * per process. It is re-validated every tick and re-found if it ever fails.
 *
 * Not RT: the reader is its own SCHED_OTHER thread on cores 0-2. The SPI
 * callback may call move_model_get(), which is a seqlock copy -- no locks, no
 * syscalls. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Move sets have at least 4 tracks; up to MM_MAX_TRACKS are read.
 * Only tracks 0-3 map to Schwung slots: a consumer that turns a track index
 * into a slot index must bound it by SHADOW_CHAIN_INSTANCES, not by this. */
#define MM_MIN_TRACKS 4
#define MM_MAX_TRACKS 8
#define MM_SLOTS  8

typedef struct {
    uint8_t  exists;
    uint64_t clip_id;        /* flip object id of the SessionClip: unique per clip
                              * for the life of the loaded set (a copy is a new id) */
    double   region_start, region_end;   /* beats, clip time */
    double   loop_start, loop_end;
    uint8_t  loop_on;
    double   scroll;         /* step editor scroll position (beats); -1 = n/a */
    uint32_t notes_len;      /* bytes of Move's notes blob (0 = no notes / not MIDI) */
    uint32_t notes_hash;     /* FNV-1a of those bytes: a CONTENT fingerprint */
    uint32_t content_hash;   /* notes AND Move's own automation envelopes: changes on
                              * any edit Move makes to the clip, and returns to an
                              * earlier value exactly when Move's Undo restores one */
    int      n_envelopes;    /* Move's own automation lanes on this clip */
    int      ts_upper, ts_lower;
} mm_clip_t;

/* live.PlayingState.Mode, as measured: 0 = never played, 1 = a clip slot is
 * current (playing when the transport runs; SELECTED when it is stopped),
 * 2 = the track was stopped (an empty slot was launched/selected). */
typedef struct {
    uint8_t   selected;
    uint8_t   mixer_valid;
    uint8_t   muted, soloed;  /* derived: speakerOn off / solo-cue on */
    double    volume, pan;    /* the mixer Parameters' manual values, as stored (volume in dB, 0 = unity) */
    double    speaker_value, solo_value;
    int       mode;
    int       playing_slot;  /* 0..7, or -1 */
    double    start_beats;   /* transport beat the current clip started on */
    mm_clip_t slot[MM_SLOTS];
    /* Track.mLabel and mTrackType. OPTIONAL members: a firmware without them
     * leaves these at their unknown values (color_id/type -1, name ""). */
    int       color_id;      /* Label.mColorId: Move's palette index for the track */
    int       type;          /* TrackType: 0 master, 1 player, 2 return */
    char      name[32];      /* Label.mName; "" when the user never named it */
    /* Does the track's instrument contain a Drum Rack (a device whose
     * mClassId is "drumRack", anywhere in its rack chains)? 1 yes, 0 no,
     * -1 unknown (an optional class or member did not resolve). Move keeps
     * WHICH pad is selected out of the document; this only says the track
     * has pads at all -- what the step menu needs to trust the pad LED. */
    int       drum_rack;
    uint64_t  obj_id;        /* flip object id of the Track: the doc gate's input */
} mm_track_t;

typedef struct {
    int      valid;          /* the document was resolved and read */
    uint64_t doc_id;         /* hash of every track's object id: new on every set load */
    int      n_tracks;       /* MM_MIN_TRACKS..MM_MAX_TRACKS; 0 when not valid */
    uint32_t doc_gen;        /* bumps when doc_id changes -- the set-load edge */
    int      clock_valid;    /* playing/song_beats are known (build-pinned) */
    int      playing;
    double   song_beats;     /* transport clock: beats since Play, 0 on every Play */
    double   tempo;
    int      ts_upper, ts_lower;
    int      step_resolution; /* live.Song.mStepEditorResolution, raw enum */
    double   step_beats;      /* one step button, in beats (1/16 = 0.25); 0 = unknown */
    uint8_t  step_triplet;    /* triplet grid: 12 steps per page, every 4th button dead */
    /* MOVE EDITS NOTE PROBABILITY ITSELF (hold a step, click the wheel,
     * Chance): 2.2+, or 2.1.5-2.1.10b1 with its hidden flag turned on.
     * Decided once per boot from the firmware image -- native_chance.h. */
    uint8_t  native_chance;
    int      selected_track; /* 0..n_tracks-1, or -1 */
    /* MASTER VOLUME -- the volume knob: Song.mOutputMixerDevice's
     * OutputMixerParameters.mVolume, in dB, -70 (the knob's bottom) .. 0.
     * Measured 2026-09-29 by sampling while the knob was swept. Replaces
     * reading Move's on-screen volume bar. */
    int      master_valid;
    double   master_db;
    uint8_t  metronome_on;   /* Transport.mIsMetronomeOn */
    /* SET-WIDE SETTINGS, for modules (move_info.h). All OPTIONAL: a member
     * this firmware lacks leaves its unknown value, never fails the walk. */
    double   groove;         /* Transport.mGrooveAmount manual value; -1 unknown */
    uint8_t  clock_sync;     /* Transport.mIsMidiClockSyncEnabled; 255 unknown */
    uint8_t  input_monitor;  /* Song.mIsAudioInputMonitoringEnabled; 255 unknown */
    int      root_note;      /* Song.mRootNote, 0 = C .. 11; -1 unknown */
    char     scale[24];      /* Song.mScale, Move's own name ("Major"); "" unknown */
    int      global_quant;   /* Song.mGlobalQuantization, LaunchQuantization raw; -1 unknown */
    mm_track_t track[MM_MAX_TRACKS];   /* [n_tracks..] are zero */
    /* MOVE'S UNDO STACK -- flip's History<HistoryStoreMemory>, read in place.
     * A step is its list node (nodes never move) plus its transaction number
     * (a squash that rewrote the top in place still changes it). 0 = none.
     * hist_valid 0 means the stack could not be read: nothing may assume
     * anything about Move's undo then (undo_timeline.h claims no press). */
    int      hist_valid;
    uint64_t hist_undo_node, hist_undo_nbr;    /* last-undo step */
    uint64_t hist_redo_node, hist_redo_nbr;    /* first-redo step */
    uint32_t hist_size;
} move_model_t;

/* ---- runtime ---------------------------------------------------------- */

void move_model_start(void);              /* spawns the reader thread, once */
int  move_model_get(move_model_t *out);   /* seqlock copy; returns out->valid */
uint32_t move_model_seq(void);            /* bumps on every published change */
/* CLOCK_MONOTONIC ms of the last VALID publish (0 = never): how a consumer
 * tells a live model from one that stopped reading. */
uint64_t move_model_last_publish_ms(void);

/* Called on the READER thread (SCHED_OTHER, may do file I/O, must not block
 * for long) after every published change, with the new and previous snapshot.
 * One listener; set it before or after start. */
typedef void (*move_model_listener_fn)(const move_model_t *now, const move_model_t *prev);
void move_model_set_listener(move_model_listener_fn fn);
/* Also on the reader thread, after EVERY tick (changed or not). */
typedef void (*move_model_tick_fn)(const move_model_t *now);
void move_model_set_tick_hook(move_model_tick_fn fn);

/* Where the current clip of a track is, in CLIP time (beats), given the
 * transport clock. Plays region_start..loop_end once, then wraps inside the
 * loop. Returns -1 when it cannot say (no clip, degenerate loop). */
double mm_clip_position(const mm_clip_t *c, double start_beats, double song_beats);

/* A clip's whole editable STATE: its content (notes + Move's envelopes) and
 * its loop geometry. Move's Undo returns a clip to an earlier state exactly,
 * and a Double Loop on an empty clip changes only the geometry -- so this,
 * not content_hash alone, is what undo/redo are matched on. */
static inline uint32_t mm_clip_state_hash(const mm_clip_t *c)
{
    uint32_t h = c->content_hash ^ 0x9e3779b9u;
    const double g[5] = { c->region_start, c->region_end, c->loop_start, c->loop_end, (double)c->loop_on };
    const unsigned char *b = (const unsigned char *)g;
    for (unsigned i = 0; i < sizeof g; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

/* ---- the clip being edited (model thread only: call from the listener) --- */

/* A note as Move stores it. `pitch` is the note it sounds on (on a drum track,
 * the pad's own note); `pitch_offset` is its per-note PITCH lane at time 0, in
 * semitones -- Move's 16 Pitches mode keeps the pitch there and nowhere else.
 * `pressure_*` locate its PRESSURE lane (aftertouch, 0..127, stored as step
 * pairs) in the point pool the decoder was given; count 0 = none.
 * `off_velocity` and `enabled` are in every record; `probability` only from
 * Move 2.1.1 on (1.0 before it, which is what 2.1.1 stores for a plain note). */
typedef struct {
    int pitch; double start, dur; float vel; int64_t id;
    double pitch_offset;
    int pressure_first, pressure_count;
    float off_velocity, probability;
    int enabled;
} mm_note_t;
typedef struct { double time, value; } mm_expr_point_t;   /* time: beats from the note's start */
/* `unreadable`: the clip's notes were read and decode in NO known layout --
 * as opposed to `valid` 0 for never looked at. */
typedef struct { int valid, track, slot; uint64_t clip_id; uint32_t content_hash; int unreadable; } mm_clip_ref_t;

/* The selected track's current clip, decoded from Move's notes blob: its
 * notes NOW (previous = 0) or in its previous content state (1). Returns the
 * count, or -1 when unknown. The pointer stays valid until the next change. */
int move_model_edited_notes(int previous, const mm_note_t **notes, mm_clip_ref_t *ref);

/* ---- pure pieces, exported for tests/host ---------------------------- */

/* Did two reads (consecutive ticks) see the same document SHAPE? The reader's tear
 * check. Ignores the transport clock and continuously-valued scalars (tempo,
 * master level, track volume/pan values), which cannot tear and may never
 * hold still -- a tempo moving under Link made every pair disagree and the
 * model never published again. 1 = consistent. */
int mm_pair_consistent(const move_model_t *a, const move_model_t *b);

/* THE NEW-DOCUMENT GATE. A set load swaps Move's track list over ~180 ms by
 * inserting the new tracks before removing the old: a 4-track set was seen
 * as 8 and then 12 entries mid-swap. With 4..8 tracks legal, an 8-entry
 * hybrid of two 4-track sets has a legal count, so the count alone cannot
 * reject it. A NEW document (doc_id differs from the published one) is
 * published only after the same ordered track-id list was read on
 * consecutive walks spanning at least MM_DOC_SETTLE_MS. The published
 * document publishes at once, as before. Pure: tests/host drives it. */
#define MM_DOC_SETTLE_MS 250
typedef struct {
    int      n;                       /* candidate list length; 0 = none */
    uint64_t ids[MM_MAX_TRACKS];
    uint64_t first_ms;                /* when the candidate was first read */
} mm_doc_gate_t;

static inline int mm_track_count_ok(int n) { return n >= MM_MIN_TRACKS && n <= MM_MAX_TRACKS; }

static inline void mm_doc_gate_reset(mm_doc_gate_t *g) { g->n = 0; }

/* One successful walk. `pub_doc_id` is the published document's (0 = none
 * yet). Returns 1 when the walk may publish. */
static inline int mm_doc_gate(mm_doc_gate_t *g, uint64_t pub_doc_id, uint64_t doc_id,
                              const uint64_t *ids, int n, uint64_t now_ms)
{
    if (!mm_track_count_ok(n)) { g->n = 0; return 0; }
    if (pub_doc_id && doc_id == pub_doc_id) { g->n = 0; return 1; }
    int same = g->n == n;
    for (int t = 0; same && t < n; t++) same = g->ids[t] == ids[t];
    if (!same) {
        g->n = n;
        for (int t = 0; t < n; t++) g->ids[t] = ids[t];
        g->first_ms = now_ms;
        return 0;
    }
    return now_ms - g->first_ms >= MM_DOC_SETTLE_MS;
}

/* ONE READ PER TICK. The tear check needs two reads of the document, and
 * reading it twice per tick was ~40% of the reader's cost. Each tick reads
 * once and pairs the read with the previous tick's. A tear is rejected as
 * before; a real change of shape fails one pair and publishes a tick (20 ms)
 * later. The first read after a walk or a failed read has nothing to pair
 * with and waits a tick. Pure: tests/host drives it.
 *   read_rc     plan_replay()'s result for this tick (0 = read)
 *   consistent  mm_pair_consistent(previous read, this read); ignored when
 *               there is no previous read */
enum { MM_TP_PUBLISH, MM_TP_WAIT, MM_TP_TORN, MM_TP_REWALK };
typedef struct { int have_prev; } mm_tick_pair_t;

static inline int mm_tick_pair(mm_tick_pair_t *p, int read_rc, int consistent)
{
    if (read_rc != 0) { p->have_prev = 0; return MM_TP_REWALK; }
    int had = p->have_prev;
    p->have_prev = 1;                 /* even a torn read is the next pair's first half */
    if (!had) return MM_TP_WAIT;
    return consistent ? MM_TP_PUBLISH : MM_TP_TORN;
}

/* THE READER'S PACE: ms to sleep before the next tick, given how many walks
 * in a row have failed. 20 ms normally and through a short run of failures
 * (a set load fails for ~180 ms), then doubling to 1 s, so a set the reader
 * cannot read does not cost a core's percent forever. */
static inline unsigned mm_reader_delay_ms(unsigned fail_streak)
{
    if (fail_streak < 10) return 20;
    unsigned d = 20;
    for (unsigned k = 10; k <= fail_streak && d < 1000; k++) d *= 2;
    return d > 1000 ? 1000 : d;
}

/* LaunchQuantization's name for a raw value, from the firmware's own enum
 * table ("bar", "sixteenth", ...); NULL when unknown. Runtime half only. */
const char *move_model_quant_name(int v);

/* The two note-record layouts. Move 2.1.1 inserted ONE field, an f32
 * probability, after the head; nothing else moved. There is no version in the
 * buffer or the flip schema (no class or member changed), so the layout is
 * chosen per FIRMWARE: the reader looks for 2.1.1's own `hasProbability()`
 * assertion in MoveOriginal at resolve time. Decoding with the wrong layout
 * fails (-1), never yields notes -- a 2.1.1 clip read as 2.1.0 took the
 * probability's 0x3f800000 for a lane count, which is why every step of the
 * step menu read "no note" on 2.1.1. */
#define MM_NOTES_FMT_210  0   /* Move <= 2.1.0 */
#define MM_NOTES_FMT_PROB 1   /* Move 2.1.1+: f32 probability after the head */
/* A layout LEARNED from the data (mm_detect_note_layout): `pre` unknown u32
 * words after the head -- where 2.1.1 put probability -- and `post` after the
 * id. Their meaning is unknown, so probability reads 1.0. */
#define MM_NOTES_FMT_UNKNOWN(pre, post) (0x100 | ((pre) & 0xF) | (((post) & 0xF) << 4))

/* Find the one layout in which `raw` decodes, exactly and plausibly, with
 * pre 0..4 and post 0..2 unknown words. Returns its MM_NOTES_FMT_* (a known
 * one when it fits), or -1 when none or MORE THAN ONE does: an ambiguous
 * buffer is refused, never guessed. A clip of one note can be ambiguous;
 * the next clip with more notes settles it. */
int mm_detect_note_layout(const uint8_t *raw, size_t len);

/* Decode a MidiClipContent notes buffer. Big-endian, VARIABLE-LENGTH records:
 *   a 29-byte head: i32 pitch, f64 start, f64 dur, f32 vel, f32 offvel, u8 flag
 *   [MM_NOTES_FMT_PROB only: f32 probability, 0..1]
 *   then EITHER  i64 id                         (first u32 of it is 0: a plain note)
 *   OR           u32 lane_count, lane_count x { i32 type, u32 point_count,
 *                point_count x {f64 time, f64 value} }, u32 id
 * Lane types: -2 PITCH (value = semitones * 8191/48), -1 PRESSURE (0..127).
 * Measured on hardware 2026-09-28 ("Lane Test", 16 Pitches + pressure).
 * Pressure points go to `pool` (NULL: counted, not kept).
 * Returns the count, or -1 if ANY record does not parse cleanly -- a lane type
 * we do not know, a lane or point list running past the end, records not
 * landing exactly on the end, more notes than `max`, more pressure points than
 * `pool_max`. Never a partial list: -1 means "this clip's notes are unknown",
 * the same three-answer rule as a param read. */
int mm_decode_notes_buf(const uint8_t *raw, size_t len, int format, mm_note_t *out, int max,
                        mm_expr_point_t *pool, int pool_max);
/* The edited clip's pressure points (the pool mm_note_t.pressure_first indexes). */
int move_model_edited_pressure(int previous, const mm_expr_point_t **pts);

/* "1/16" -> 0.25 beats, "1/8t" -> 1/3 and *trip = 1. 0 on success. */
int mm_parse_resolution(const char *name, double *beats, uint8_t *trip);

typedef int (*mm_read_fn)(void *ctx, uint64_t addr, void *buf, size_t n); /* 0 = ok */

/* Decode a flip member-accessor stub. Two shapes are emitted:
 *   add x0, x0, #imm[, lsl #12] ; ret
 *   mov w8, #imm16              ; add x0, x0, x8 ; ret
 * (and a bare `ret` for offset 0). Returns 0 and writes *off, or -1. */
int mm_decode_member_stub(const uint32_t insn[4], uint32_t *off);

/* WHERE THE READER LOOKS. One /proc/self/maps line, classified: MoveOriginal's
 * own mapped segment (the image), the main [heap], or ANONYMOUS read-write
 * memory -- which is where glibc puts every non-main thread's malloc arena.
 * Move builds objects on more than one thread, so a reader that searched only
 * [heap] could not find a Song made on another thread (seen in the field as
 * "re-found at 0" for an hour after a set switch). Returns the MM_MAP_* kind
 * and fills lo/hi; MM_MAP_SKIP for everything else (files, stack, guard
 * pages, executable or read-only memory). */
#define MM_MAP_SKIP  0
#define MM_MAP_IMAGE 1   /* readable MoveOriginal segment */
#define MM_MAP_HEAP  2   /* [heap] */
#define MM_MAP_ANON  3   /* rw-p, no backing file */
int mm_classify_maps_line(const char *line, uint64_t *lo, uint64_t *hi);

/* THE RESOLVE RETRY SCHEDULE: seconds to wait after failed attempt `n`
 * (1-based). Quick at first, because Move is still building its document at
 * boot; then once a minute for as long as it takes, never giving up. A
 * missing class can appear long after boot (heavy slot modules restored
 * first, a set that has not yet instantiated a type), and "giving up for the
 * boot" turned automation and p-locks off until the next restart. */
int mm_resolve_retry_delay_s(int n);

/* libc++ std::string (24 bytes, little-endian short/long layout). */
int mm_sso_string(mm_read_fn rd, void *ctx, const uint8_t raw[24], char *out, size_t cap);

/* In-order walk of a libc++ std::map whose header ({begin, root, size}) is at
 * `hdr`, returning each flip element pointer. A flip container node is
 * {left, right, parent, color, key..., ObjectWrapper{vptr, T*, ...}}; the key
 * differs by container (KeyFloat / KeyRandom), so the element is taken as the
 * word after the first IMAGE pointer following the key's own vptr -- the
 * wrapper's vtable. Returns the count, or -1 on a malformed tree. */
int mm_tree_elems(mm_read_fn rd, void *ctx, uint64_t hdr, uint64_t img_lo, uint64_t img_hi,
                  uint64_t *out, int max);

/* flip::History<HistoryStoreMemory> at `obj`, as libc++ lays it out:
 *   +0x00 vptr (History)          +0x08 DocumentBase &
 *   +0x10 vptr (HistoryStoreMemory) +0x18 max_size
 *   +0x20 std::list<Transaction> sentinel {prev, next}, +0x30 size
 *   +0x38 _it_redo (a node; == the sentinel when nothing is redoable)
 * and a node is {prev, next, Transaction{vptr, TxId{vptr, user, actor, nbr}}},
 * so a step's number is at node+0x30. last_undo is prev(_it_redo). Every
 * vptr is checked against the resolved sets; any mismatch is invalid. */
typedef struct {
    const uint64_t *hist; int nh;
    const uint64_t *store; int ns;
    const uint64_t *tx; int nt;
} mm_hist_vps_t;
int mm_history_read(mm_read_fn rd, void *ctx, uint64_t obj, const mm_hist_vps_t *vps, move_model_t *m);
