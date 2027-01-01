/* shim_worker.c - Background housekeeping thread for the shim.
 * See shim_worker.h for the contract. Extracted as part of RT pass 1
 * (docs/plans/2026-06-11-codebase-cleanup-review.md §1). */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>
#include <errno.h>
#include <semaphore.h>

#include "shim_worker.h"
#include "rt_thread_audit.h"
#include "spi_tally.h"
#include "align_capture.h"
#include "shadow_set_pages.h"
#include "move_model_sync.h"
#include "move_model.h"
#include "step_plock.h"     /* set-load edge -> prompt identity poll */
#include "shadow_state.h"
#include "unified_log.h"
#include "usbc_out_gate.h"
#include "shadow_resample.h"   /* usbc_out_persist_enabled */
#include "ui_midi_out_carry.h" /* UI_MIDI_CARRY_PACKETS */
#include "perf_snapshot.h"
#include "shadow_shm_util.h"
#include "shadow_chain_mgmt.h"  /* shadow_fx_load_worker_tick */

volatile uint32_t shim_debug_flags = 0;

volatile int shim_pending_sysex_inject = -1;
volatile int shim_inject_boot_jack = -1;
volatile int shim_jack_persist = -1;
volatile int shim_usbc_out_persist = -1;
volatile int shim_usbc_out_replay = -1;
volatile int shim_usbc_out_level = -1;
volatile uint32_t shim_xmos_resend_lost = 0;
volatile uint32_t shim_xmos_resend_sent = 0;
volatile uint32_t shim_xmos_resend_gave_up = 0;
volatile int shim_usbc_monitor = -1;

/* Persisted jack state (last CC 115 value). Survives reboot so the worker can
 * re-assert it to Move at boot — XMOS doesn't report jack-in at boot, so an
 * already-plugged headphone otherwise leaves Move's enhancer on "speaker"
 * (hollow audio). */
#define JACK_STATE_PATH "/data/UserData/schwung/jack_state"

static int jack_state_read(void) {
    FILE *f = fopen(JACK_STATE_PATH, "r");
    if (!f) return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    if (v != 0 && v != 127) return -1;
    return v;
}

static void jack_state_write(int v) {
    FILE *f = fopen(JACK_STATE_PATH, "w");
    if (!f) return;
    fprintf(f, "%d\n", v);
    fclose(f);
}

/* USB-C audio-out source (0 = Mic, 1 = Main Out). Move's firmware forgets this
 * across reboots; we observe it on the wire and re-assert it after boot. */
#define USBC_OUT_STATE_PATH "/data/UserData/schwung/usbc_out_state"

static int usbc_out_state_read(void) {
    FILE *f = fopen(USBC_OUT_STATE_PATH, "r");
    if (!f) return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    if (v != 0 && v != 1) return -1;
    return v;
}

static void usbc_out_state_write(int v) {
    FILE *f = fopen(USBC_OUT_STATE_PATH, "w");
    if (!f) return;
    fprintf(f, "%d\n", v);
    fclose(f);
}

/* SPSC event ring: RT producer (SPI callbacks), worker consumer. */
#define EVT_RING_SIZE 16  /* power of two */
static volatile uint8_t evt_ring[EVT_RING_SIZE];
static volatile unsigned evt_head = 0;  /* producer writes */
static volatile unsigned evt_tail = 0;  /* consumer reads */

void shim_worker_post(uint8_t evt) {
    unsigned head = evt_head;
    if (head - evt_tail >= EVT_RING_SIZE) return;  /* full — drop */
    evt_ring[head & (EVT_RING_SIZE - 1)] = evt;
    __sync_synchronize();
    evt_head = head + 1;
}

/* ---- flag polling ---------------------------------------------------- */

typedef struct {
    const char *path;
    uint32_t bit;
    int oneshot;  /* unlink on detect; RT consumes via test-and-clear */
} flag_spec_t;

static const flag_spec_t FLAGS[] = {
    { "/data/UserData/schwung/spi_snap_trigger",     SHIM_FLAG_SPI_SNAP,     0 },
    { "/data/UserData/schwung/log_xmos_sysex_on",    SHIM_FLAG_XMOS_LOG,     0 },
    { "/data/UserData/schwung/spi_midi_log_on",      SHIM_FLAG_SPI_MIDI_LOG, 0 },
    { "/data/UserData/schwung/slot_fx_dump_trigger", SHIM_FLAG_SLOT_FX_DUMP, 1 },
    { "/data/UserData/schwung/main_fx_dump_trigger", SHIM_FLAG_MAIN_FX_DUMP, 1 },
    { "/data/UserData/schwung/rt_thread_audit_on",   SHIM_FLAG_RT_AUDIT,     0 },
    { "/data/UserData/schwung/spi_tally_on",         SHIM_FLAG_SPI_TALLY,    0 },
    /* The lanes kill switch -- lanes are ON unless this file exists. Polled
     * like the rest so it needs no restart, and so the feature can be turned
     * off the moment it misbehaves. */
    { "/data/UserData/schwung/lanes_off",            SHIM_FLAG_LANES_OFF,    0 },
};

/* ---- SPI frame tally --------------------------------------------------- */

/* Pairs the kernel's per-transfer spi_tx_time (accumulated on the SPI callback,
 * see spi_tally.h) with /proc/ableton/<dev>/irq_count, which only the worker
 * may read — it is file I/O. Off unless armed:
 *     touch /data/UserData/schwung/spi_tally_on
 */

#define ABLSPI_IRQ_COUNT_PATH "/proc/ableton/ablspi0.0/irq_count"

/* Returns 0 and fills *out on success. The counter is printed from an int that
 * only ever increments, so it eventually prints negative; parse it wide, then
 * narrow to exactly 32 bits so spi_tally_fold's modular subtraction sees the
 * same width the kernel counts in. */
static int ablspi_irq_count_read(uint32_t *out)
{
    FILE *f = fopen(ABLSPI_IRQ_COUNT_PATH, "r");
    if (!f) return -1;
    long v = 0;
    int got = (fscanf(f, "%ld", &v) == 1);
    fclose(f);
    if (!got) return -1;
    *out = (uint32_t)v;
    return 0;
}

static void spi_tally_tick(void)
{
    static spi_tally_state_t state;
    static int armed = 0;

    if (!(shim_debug_flags & SHIM_FLAG_SPI_TALLY)) {
        /* Disarmed: drop the accumulator so a later session does not inherit
         * this one's peak transfer time or backlog. */
        if (armed) {
            spi_tally_reset(&shim_spi_tally, &state);
            armed = 0;
        }
        return;
    }

    /* Same rule as the RT-thread audit: do not start measuring into a log that
     * is still dropping writes, or the whole session reads as "armed, nothing
     * found" — which is indistinguishable from a clean result. */
    if (!unified_log_enabled()) return;

    if (!armed) {
        spi_tally_reset(&shim_spi_tally, &state);
        armed = 1;
    }

    uint32_t irqs = 0;
    if (ablspi_irq_count_read(&irqs) != 0) {
        /* A tally that cannot read the counter must SAY so — reporting frames
         * with no IRQ side would look like a clean zero-backlog result while
         * measuring only half of the comparison that is the entire point. */
        static int moaned = 0;
        if (!moaned) {
            moaned = 1;
            unified_log("shim", LOG_LEVEL_ERROR,
                        "spi-tally: armed but " ABLSPI_IRQ_COUNT_PATH
                        " is unreadable — NO backlog measurement is running");
        }
        return;
    }

    spi_tally_sample_t s;
    spi_tally_fold(&state, &shim_spi_tally, irqs, &s);

    char line[256];
    if (s.late) {
        spi_tally_format_late(&s, line, sizeof(line));
        unified_log("shim", LOG_LEVEL_WARN, line);
    }
    spi_tally_format(&s, line, sizeof(line));
    unified_log("shim", LOG_LEVEL_INFO, line);
}

/* ---- realtime-thread audit ------------------------------------------- */

/* Module entry points run on the SPI callback at SCHED_FIFO 90, and POSIX
 * inherits scheduling by default — so a pthread_create from create_instance or
 * set_param yields a worker born at FIFO 90 that starves Move's Link Main
 * (FIFO 35). It also inherits the parent's `comm`, so it reports as
 * "Audio Main/SPI" and is invisible in top or any thread list. See
 * rt_thread_audit.h; the detector is a set diff over tids for that reason.
 *
 * Reading /proc is file I/O, which is why this lives on the worker and not in
 * the callback. Off unless armed:
 *     touch /data/UserData/schwung/rt_thread_audit_on
 */

static char rt_audit_module[64];
static volatile int rt_audit_module_seq;

void shim_rt_audit_note_module(const char *id)
{
    /* RT-safe: bounded copy, no allocation, no lock. */
    if (!id || !id[0]) {
        rt_audit_module[0] = '\0';
    } else {
        size_t n = strnlen(id, sizeof(rt_audit_module) - 1);
        memcpy(rt_audit_module, id, n);
        rt_audit_module[n] = '\0';
    }
    __sync_fetch_and_add(&rt_audit_module_seq, 1);
}

/* ---- /schwung-perf publish -------------------------------------------- */

/* The CPU page's frame-budget panel reads this. Retried until it succeeds
 * rather than attempted once: /dev/shm may not be writable at the instant the
 * shim initialises, and a single silent failure would leave the page reporting
 * "shim not running" forever with nothing to say why.
 *
 * ALWAYS ON — no arming flag. The timing it publishes is already collected
 * unconditionally, so this costs one mmap and two stores per ~1000 frames.
 * Arming it would make the page blank by default, which reads as a broken
 * build (see docs/DIAGNOSTICS.md on the SPI tally's 20 s silence). */
extern void shim_perf_publish_to(volatile schwung_perf_snapshot_t *dst);

void perf_shm_attach_tick(void)
{
    static schwung_perf_snapshot_t *shm = NULL;
    static int moaned = 0;
    if (shm) return;

    shm = (schwung_perf_snapshot_t *)shadow_shm_map(
        SHM_SCHWUNG_PERF, SCHWUNG_PERF_SHM_SIZE, 1, 1);
    if (!shm) {
        if (!moaned) {
            moaned = 1;
            unified_log("shim", LOG_LEVEL_WARN,
                        "perf: could not create " SHM_SCHWUNG_PERF
                        " - the manager's CPU page will report no shim");
        }
        return;
    }

    /* Fault every page in before the SPI callback ever writes here. A first
     * touch from the callback is a page fault on the realtime thread. */
    memset(shm, 0, SCHWUNG_PERF_SHM_SIZE);

    shim_perf_publish_to((volatile schwung_perf_snapshot_t *)shm);
    unified_log("shim", LOG_LEVEL_INFO,
                "perf: publishing to " SHM_SCHWUNG_PERF " (v%u, %zu bytes)",
                SCHWUNG_PERF_VERSION, sizeof(schwung_perf_snapshot_t));
}

static void rt_audit_tick(void)
{
    static rt_thread_info_t prev[RT_AUDIT_MAX_THREADS];
    static int prev_n = 0;
    static int have_baseline = 0;
    /* The pre-module snapshot, kept separately from `prev`: Move's own audio
     * threads are permanently busy at FIFO 70 and would otherwise be reported
     * as burners on every single tick, burying the finding. */
    static rt_thread_info_t base[RT_AUDIT_MAX_THREADS];
    static int base_n = 0;
    static long clk_hz = 0;

    /* CPU accounting is in whole clock ticks (10 ms at the usual USER_HZ 100),
     * so the floor cannot usefully go below one tick. 20 ms in a ~1 s window is
     * 2% of a core — well under what starves `Link Main`, and high enough that
     * an idle thread never trips it. */
    const int RT_BURN_FLOOR_MS = 20;
    const int RT_BURN_WINDOW_MS = 1000;   /* nominal; the tick is ~1 Hz */

    if (!(shim_debug_flags & SHIM_FLAG_RT_AUDIT)) {
        /* Disarmed: drop the baseline so re-arming starts clean rather than
         * diffing against a snapshot from minutes ago. */
        have_baseline = 0;
        prev_n = 0;
        return;
    }

    /* Do not latch a baseline the log will not accept.
     *
     * The baseline is emitted ONCE and is the whole report for anything
     * already loaded, so losing it loses the finding. unified_log only starts
     * accepting after it notices debug_log_on, which it rechecks every 100
     * calls — so arming both flags together, or leaving rt_thread_audit_on in
     * place across a reboot, latched the baseline into a log that was still
     * dropping writes. The audit then ran for twelve minutes reporting
     * nothing, which is indistinguishable from a clean result. Wait for the
     * log instead; the audit is a diagnostic and has nothing to do until
     * someone can read it. */
    if (!unified_log_enabled()) return;

    rt_thread_info_t cur[RT_AUDIT_MAX_THREADS];
    int cur_n = rt_thread_audit_scan(cur, RT_AUDIT_MAX_THREADS);

    char line[256];

    /* A scan that cannot read /proc must SAY so. Returning quietly here reads
     * downstream as "armed, nothing realtime found" — a false all-clear, which
     * is the one answer this tool must never give. */
    if (cur_n < 0) {
        static int moaned = 0;
        if (!moaned) {
            moaned = 1;
            snprintf(line, sizeof(line),
                     "rt-audit: armed but /proc/self/task is unreadable (errno=%d) — NO audit is running",
                     errno);
            unified_log("shim", LOG_LEVEL_ERROR, line);
        }
        return;
    }

    if (!have_baseline) {
        /* Report the whole realtime set once. Arming mid-session cannot
         * retroactively see a thread inherited at boot, so the baseline IS the
         * finding for anything already loaded — printing only the diff would
         * silently exonerate every module in the current set. */
        snprintf(line, sizeof(line),
                 "rt-audit: armed — %d thread(s), %d realtime (baseline)",
                 cur_n, rt_thread_count_realtime(cur, cur_n));
        unified_log("shim", LOG_LEVEL_INFO, line);

        for (int i = 0; i < cur_n; i++) {
            if (!rt_thread_is_realtime(&cur[i])) continue;
            char desc[224];
            rt_thread_format(&cur[i], NULL, desc, sizeof(desc));
            snprintf(line, sizeof(line), "rt-audit: baseline %s", desc);
            unified_log("shim", LOG_LEVEL_INFO, line);
        }

        if (cur_n >= RT_AUDIT_MAX_THREADS)
            unified_log("shim", LOG_LEVEL_WARN,
                        "rt-audit: thread table full — some threads not scanned");

        memcpy(prev, cur, sizeof(rt_thread_info_t) * (size_t)cur_n);
        prev_n = cur_n;
        memcpy(base, cur, sizeof(rt_thread_info_t) * (size_t)cur_n);
        base_n = cur_n;
        clk_hz = sysconf(_SC_CLK_TCK);
        if (clk_hz <= 0) clk_hz = 100;
        have_baseline = 1;
        return;
    }

    rt_thread_info_t found[RT_AUDIT_MAX_THREADS];
    int n = rt_thread_new_realtime(prev, prev_n, cur, cur_n,
                                   found, RT_AUDIT_MAX_THREADS);
    for (int i = 0; i < n; i++) {
        char desc[224];
        rt_thread_format(&found[i],
                         rt_audit_module[0] ? rt_audit_module : NULL,
                         desc, sizeof(desc));
        snprintf(line, sizeof(line), "rt-audit: NEW realtime thread %s", desc);
        unified_log("shim", LOG_LEVEL_WARN, line);
    }

    /* WHICH threads exist is the suspect list; how much CPU they BURN at
     * realtime priority is the harm. `Link Main` runs at FIFO 35 and only gets
     * what a FIFO 70 thread leaves it, so a parked worker costs nothing and a
     * sample loader costs everything. Report the second. */
    rt_thread_burn_t burn[RT_AUDIT_MAX_THREADS];
    int bn = rt_thread_burners(base, base_n, prev, prev_n, cur, cur_n,
                               (int)clk_hz, RT_BURN_FLOOR_MS,
                               burn, RT_AUDIT_MAX_THREADS);
    for (int i = 0; i < bn; i++) {
        char desc[224];
        rt_thread_format_burn(&burn[i],
                              rt_audit_module[0] ? rt_audit_module : NULL,
                              RT_BURN_WINDOW_MS, desc, sizeof(desc));
        snprintf(line, sizeof(line), "rt-audit: %s", desc);
        unified_log("shim", LOG_LEVEL_WARN, line);
    }

    memcpy(prev, cur, sizeof(rt_thread_info_t) * (size_t)cur_n);
    prev_n = cur_n;
}

/* Knob-touch ground truth — see the touch trace block in schwung_shim.c.
 * A plain int rather than a shim_debug_flags bit because the SPI callback
 * reads it on every note event and a plain load is the cheapest thing it can
 * do; correctness does not depend on when the change is observed. */
extern int shim_touch_trace_on;

/* Clip-state readout. Diagnostic: prints the decoded table once a second so
 * the decode can be checked against what the device is visibly doing -- which
 * is the only way to find out whether the LED protocol was read correctly.
 *   arm:  touch /data/UserData/schwung/clip_state_on
 *   read: /data/UserData/schwung/clip_state.log
 */
#include "clip_state.h"
#include "lane_trace.h"
/* Defined in schwung_shim.c; see its comment. */
void shim_gesture_state(int *shift, int *vol, unsigned *pending,
                        unsigned *fired, unsigned *vol_during);
#include <sys/stat.h>
#include "shadow_led_queue.h"
extern int shadow_transport_pulses;
extern int sampler_transport_playing;
/* Is this thread alive at all? Three separate worker-driven diagnostics went
 * quiet at once and I argued about the cause instead of measuring it. This
 * answers it in one deploy: it needs no arming file and touches nothing. */
static void worker_heartbeat(void)
{
    static unsigned n = 0;
    if (n++ % 25) return;              /* ~5 s */
    FILE *f = fopen("/data/UserData/schwung/worker_alive.txt", "w");
    if (!f) return;
    fprintf(f, "worker tick %u\n", n);
    fclose(f);
}

/* THE MODEL'S PHASE, scored against Move's own step playhead: for each lit
 * step on the selected track, where the live model says that track's clip is
 * at the LED's clock pulse, minus the lit step's start -- in beats. Right is a
 * small, steady positive number (the LED's ~25 ms latency) whatever the
 * tempo, loop or page. Written only while move_model_on is armed; the ring is
 * drained either way so it never holds stale sightings.
 *
 * (The Song.abl re-parse, the "Bar N" capture and the step-strip decode that
 * used to be scored here are retired -- the model answers all of it.) */
static void model_phase_check_tick(void)
{
    const int mm_log = (access("/data/UserData/schwung/move_model_on", F_OK) == 0);
    FILE *mmf = NULL;
    clip_playhead_ev_t ev[32];
    int n;
    while ((n = clip_playhead_take(ev, 32)) > 0) {
        for (int i = 0; mm_log && i < n; i++) {
            static move_model_t mm;
            if (!move_model_get(&mm) || !mm.clock_valid || mm.selected_track < 0 ||
                !(mm.step_beats > 0.0))
                continue;
            const mm_track_t *T = &mm.track[mm.selected_track];
            const int cs2 = (T->mode == 1) ? T->playing_slot : -1;
            if (cs2 < 0 || cs2 >= MM_SLOTS || !T->slot[cs2].exists || T->slot[cs2].scroll < 0.0)
                continue;
            const mm_clip_t *c = &T->slot[cs2];
            const double pos = mm_clip_position(c, T->start_beats, ev[i].pulses / 24.0);
            const int step = step_plock_button_to_step(ev[i].idx, mm.step_triplet);
            if (pos < 0.0 || step < 0) continue;
            const double d = (pos - c->scroll) - step * mm.step_beats;
            if (!mmf) mmf = fopen("/data/UserData/schwung/phase_model.log", "a");
            if (mmf) fprintf(mmf, "pul=%u T%d s%d idx=%u pos=%.4f scroll=%.2f grid=%.4f d=%+.4f bpm=%.1f\n",
                             ev[i].pulses, mm.selected_track + 1, cs2 + 1, ev[i].idx, pos,
                             c->scroll, mm.step_beats, d, mm.tempo);
        }
        if (n < 32) break;
    }
    if (mmf) fclose(mmf);
}

/* THE LANE TRACE, drained. The callback fills a preallocated ring (lane_trace.h);
 * this is the only side that opens a file. Armed by
 * /data/UserData/schwung/lanes_trace_on, polled here so the callback never
 * calls access().
 *
 * Drained at the worker's full 5 Hz rather than the 1 Hz the clip readout uses:
 * the ring holds ~51 s and a take plus its following loops is ~15 s, so this is
 * belt and braces -- but a diagnostic that loses the take because its consumer
 * was lazy is worse than no diagnostic, and the drops would only show up as a
 * number after the fact. */
static void lane_trace_tick(void)
{
    static int armed;
    const int now = (access("/data/UserData/schwung/lanes_trace_on", F_OK) == 0);
    if (now != armed) {
        armed = now;
        lane_trace_set_armed(now);
        FILE *m = fopen("/data/UserData/schwung/lanes_trace.log", "a");
        if (m) {
            fprintf(m, "# lane trace %s\n", now ? "ARMED" : "disarmed");
            fclose(m);
        }
        if (!now) return;
    }
    if (!armed) return;

    lane_trace_entry_t e;
    FILE *fp = NULL;
    while (lane_trace_pop(lane_trace_ring(), &e)) {
        if (!fp) {
            /* Opened only when there is something to write, and closed each
             * drain -- same reasoning as clip_state_tick: a FILE* held across
             * an `rm` of the log writes to an unlinked inode and the readout
             * goes silent in a way that looks like a dead worker. */
            fp = fopen("/data/UserData/schwung/lanes_trace.log", "a");
            if (!fp) return;
        }
        fprintf(fp, "f=%-9u s%u %s\n", e.frame, e.slot, e.line);
    }
    if (fp) {
        const uint32_t d = lane_trace_ring()->dropped;
        if (d) fprintf(fp, "# DROPPED %u samples (ring lapped)\n", d);
        fclose(fp);
    }
}

/* THE STEP TAP PATH, reported. Always on and silent unless a step moved --
 * same shape as param_slow_tick, and for the same reason: the condition is
 * rare, the cost of missing it is a user telling us their step buttons are
 * dead, and arming a flag after the fact means asking them to reproduce it. */
static void step_tap_tick(void)
{
    static int last_retimed;
    const int retimed = shim_midi_in_retimed;
    if (retimed != last_retimed) {
        char line[96];
        snprintf(line, sizeof(line), "midi-in: %d event(s) kept from running back in time", retimed);
        LOG_DEBUG("shim", line);
        last_retimed = retimed;
    }
    static int last_press, last_rel;
    const int press = shim_step_press_seen, rel = shim_step_release_seen;
    if (press == last_press && rel == last_rel) return;
    last_press = press; last_rel = rel;
    char msg[240];
    snprintf(msg, sizeof(msg),
             "step-tap: press=%d release=%d used_skip=%d nopress_skip=%d "
             "queued=%d emitted=%d noroom=%d last_hold=%dms (tap<%dms) "
             "last_plock_key=%s",
             press, rel, shim_step_used_skip, shim_step_nopress_skip,
             shim_step_tap_queued, shim_step_tap_emitted,
             shim_step_tap_noroom, shim_step_hold_ms_last, 500,
             shim_step_plock_key[0] ? shim_step_plock_key : "(none)");
    LOG_DEBUG("shim", msg);
}

static void clip_state_tick(void)
{
    if (access("/data/UserData/schwung/clip_state_on", F_OK) != 0) return;
    /* The worker ticks at 200 ms; one line a second is enough to read. */
    static unsigned n = 0;
    if (n++ % 5) return;
    /* Opened and closed per line, deliberately. A static FILE* held across a
     * `rm` of the log sends every later write to an unlinked inode, and the
     * reopen was gated on an arming transition that never came -- so the
     * readout goes silent and looks exactly like a dead worker or a broken
     * decode. At 1 Hz the open costs nothing and cannot lie. */
    FILE *fp = fopen("/data/UserData/schwung/clip_state.log", "a");
    if (!fp) return;
    const clip_state_t *cs = clip_state_current();
    if (!cs) { fprintf(fp, "(no cable-0 scan yet)\n"); fclose(fp); return; }
    uint32_t pul = (uint32_t)shadow_transport_pulses;
    /* Move's Record button. Without this, "the arm never fired" and "the lane
     * never recorded" are the same silence, and neither is distinguishable
     * from the other by ear. SOLID is the only state that records; FLASH is
     * armed or counting in; `?` means the button has never reported, which is
     * not the same zero as off. */
    const char *rec = !shadow_rec_arm_seen()  ? "?"     :
                      shadow_rec_arm_recording() ? "SOLID" :
                      shadow_rec_arm_flashing()  ? "FLASH" : "off";
    fprintf(fp, "pul=%-7u rec=%-5s ui=%d", pul, rec, cs->last_ui_mode);
    /* THE DECODED SELECTION, per track, beside the playing clip — the two are
     * different questions. `sel=-1` is "not known" and `sel=E` is "an EMPTY
     * slot is selected", which is how a new clip is made. */
    fprintf(fp, " sel[");
    for (int t = 0; t < CLIP_TRACKS; t++) {
        const int sv = cs->tracks[t].selected_slot;
        if (sv == CLIP_SEL_EMPTY)  fprintf(fp, "E");
        else if (sv < 0)           fprintf(fp, "?");
        else                       fprintf(fp, "%d", sv + 1);
    }
    fprintf(fp, "]");
    /* The LED decode's own view: which clip, and elapsed beats since its
     * anchor. The PHASE is the live model's (move_model_on / phase_model.log);
     * the Song.abl loop geometry this used to print is retired. */
    for (int t = 0; t < CLIP_TRACKS; t++) {
        const clip_track_state_t *tr = &cs->tracks[t];
        if (!tr->identity_valid)      fprintf(fp, " | T%d ?        ", t + 1);
        else if (tr->clip_slot < 0)   fprintf(fp, " | T%d -        ", t + 1);
        else if (!tr->anchor_valid)   fprintf(fp, " | T%d c%d ph?   ", t + 1, tr->clip_slot + 1);
        else fprintf(fp, " | T%d c%d +%-6.2f", t + 1, tr->clip_slot + 1,
                     (double)(pul - tr->anchor_pulse) / 24.0);
    }
    fprintf(fp, "\n");
    fclose(fp);

    /* JSON snapshot for the web manager's debug page. Truncated each time --
     * it is a STATE, not a log. Written beside the log rather than into SHM
     * because the manager is a separate process with no mapping for this and
     * a 1 Hz file is plenty for a human watching along. */
    FILE *jf = fopen("/data/UserData/schwung/clip_state.json", "w");
    if (!jf) return;
    fprintf(jf, "{\"pulses\":%u,\"beat\":%.2f,\"record\":\"%s\",\"tracks\":[",
            pul, pul / 24.0, rec);
    for (int t = 0; t < CLIP_TRACKS; t++) {
        const clip_track_state_t *tr = &cs->tracks[t];
        double el = tr->anchor_valid ? (double)(pul - tr->anchor_pulse) / 24.0 : 0.0;
        fprintf(jf, "%s{\"track\":%d,\"known\":%s,\"clip\":%d,"
                    "\"anchored\":%s,\"anchor_pulse\":%u,\"anchor_src\":%d,\"elapsed_beats\":%.2f}",
                t ? "," : "", t + 1,
                tr->identity_valid ? "true" : "false",
                tr->identity_valid ? tr->clip_slot + 1 : 0,
                tr->anchor_valid ? "true" : "false",
                tr->anchor_pulse, tr->anchor_source, el);
    }
    fprintf(jf, "],\"ui_mode\":%d,\"selected_track\":%d",
            cs->last_ui_mode, clip_selected_track() + 1);

    /* THE GESTURE GATE, because a long press that opens nothing is silent
     * in exactly the way a refused p-lock was: five terms, and from
     * outside the device every one of them looks like "nothing
     * happened". */
    {
        int g_shift = 0, g_vol = 0;
        unsigned g_pend = 0, g_fired = 0, g_voldur = 0;
        shim_gesture_state(&g_shift, &g_vol, &g_pend, &g_fired, &g_voldur);
        fprintf(jf, ",\n \"gesture\": {\"shift_held\":%d,\"vol_touched\":%d,"
                "\"track_pending\":%u,\"track_fired\":%u,"
                "\"vol_during_press\":%u}",
                g_shift, g_vol, g_pend, g_fired, g_voldur);
    }
    fprintf(jf, "}\n");
    fclose(jf);
}
void shim_touch_trace_drain(void);

/* ---- align capture ---------------------------------------------------- */

/* The align dump is armed HERE, not on the SPI callback, because arming
 * allocates. The callback only memcpys (align_capture_record); this side does
 * the malloc, the fopen and the fwrite. See align_capture.h.
 *
 * The trigger file's contents are the capture length in seconds; empty or
 * unparseable means ALIGN_CAPTURE_DEFAULT_SECONDS. A single 2.9 s snapshot was
 * too short to tell a real signal from run-to-run variance — the measured
 * splice ratio moved between 1.01x and 5.61x across five consecutive captures
 * of the same configuration.
 */
#define ALIGN_CAPTURE_TRIGGER_PATH "/data/UserData/schwung/align_dump_trigger"
#define ALIGN_CAPTURE_DEFAULT_SECONDS 30

extern align_capture_t g_align_capture;

static void align_capture_tick(void) {
    /* Finish any capture already in flight before starting another. */
    align_capture_poll(&g_align_capture);

    if (access(ALIGN_CAPTURE_TRIGGER_PATH, F_OK) != 0) return;

    int seconds = 0, slot = 0;
    FILE *f = fopen(ALIGN_CAPTURE_TRIGGER_PATH, "r");
    if (f) {
        int n = fscanf(f, "%d %d", &seconds, &slot);
        if (n < 1) seconds = 0;
        if (n < 2) slot = 0;
        fclose(f);
    }
    unlink(ALIGN_CAPTURE_TRIGGER_PATH);
    if (seconds <= 0) seconds = ALIGN_CAPTURE_DEFAULT_SECONDS;
    if (slot < 0 || slot >= 4) slot = 0;   /* SHADOW_CHAIN_INSTANCES */

    /* Six streams: the chosen slot's two summands and its post-FX output,
     * the finished mailbox, and Send A's input and output. Inputs alone
     * cannot tell "Move sent bad audio" from "we damaged good audio" --
     * capture the chain, not its ends. The trigger's optional second number
     * picks the slot (0-3); the file names carry it. */
    static char pbuf[6][96];
    snprintf(pbuf[0], sizeof(pbuf[0]), "/data/UserData/schwung/slot%d_move_track.pcm", slot);
    snprintf(pbuf[1], sizeof(pbuf[1]), "/data/UserData/schwung/slot%d_synth_src.pcm", slot);
    snprintf(pbuf[2], sizeof(pbuf[2]), "/data/UserData/schwung/slot%d_post_fx.pcm", slot);
    snprintf(pbuf[3], sizeof(pbuf[3]), "/data/UserData/schwung/mailbox_out.pcm");
    snprintf(pbuf[4], sizeof(pbuf[4]), "/data/UserData/schwung/send_a_in.pcm");
    snprintf(pbuf[5], sizeof(pbuf[5]), "/data/UserData/schwung/send_a_out.pcm");
    const char *const paths[6] = { pbuf[0], pbuf[1], pbuf[2], pbuf[3], pbuf[4], pbuf[5] };
    extern volatile int g_align_capture_slot;
    g_align_capture_slot = slot;
    uint32_t samples = (uint32_t)seconds * 44100u * 2u;
    if (align_capture_arm(&g_align_capture, paths, 6, samples) == 0) {
        unified_log("shim", LOG_LEVEL_INFO,
                    "align capture armed: %d s per stream, slot %d", seconds, slot);
    } else {
        /* Almost always "a capture is already running" — say so rather than
         * leaving the user to wonder why the trigger did nothing. */
        unified_log("shim", LOG_LEVEL_WARN,
                    "align capture NOT armed (already running, or out of memory)");
    }
}

static void poll_flags(void) {
    shim_touch_trace_on =
        (access("/data/UserData/schwung/touch_trace_on", F_OK) == 0);

    for (size_t i = 0; i < sizeof(FLAGS) / sizeof(FLAGS[0]); i++) {
        int present = (access(FLAGS[i].path, F_OK) == 0);
        if (FLAGS[i].oneshot) {
            if (present) {
                unlink(FLAGS[i].path);
                __sync_fetch_and_or(&shim_debug_flags, FLAGS[i].bit);
            }
        } else {
            if (present) __sync_fetch_and_or(&shim_debug_flags, FLAGS[i].bit);
            else         __sync_fetch_and_and(&shim_debug_flags, ~FLAGS[i].bit);
        }
    }

    /* SysEx inject trigger: file content is the value byte. Publish once;
     * the RT consumer swaps shim_pending_sysex_inject back to -1. */
    static const char inject_path[] = "/data/UserData/schwung/spi_sysex_inject";
    if (shim_pending_sysex_inject < 0 && access(inject_path, F_OK) == 0) {
        int fd = open(inject_path, O_RDONLY);
        int val = 0;
        if (fd >= 0) {
            char buf[8] = {0};
            if (read(fd, buf, sizeof(buf) - 1) > 0) val = atoi(buf);
            close(fd);
        }
        unlink(inject_path);
        shim_pending_sysex_inject = val;
    }
}

/* ---- deferred events -------------------------------------------------- */

/* Overtake exit hook: resolve per-module hook from .exiting-module-id,
 * fall back to the global hook. Runs on the worker (SCHED_OTHER), so the
 * fork/exec inside system() inherits safe scheduling. Moved verbatim from
 * shim_post_transfer. */
static void run_overtake_exit_hook(void) {
    char module_id[64] = {0};
    FILE *f = fopen("/data/UserData/schwung/hooks/.exiting-module-id", "r");
    if (f) {
        if (fgets(module_id, sizeof(module_id), f)) {
            char *nl = strchr(module_id, '\n');
            if (nl) *nl = '\0';
        }
        fclose(f);
        unlink("/data/UserData/schwung/hooks/.exiting-module-id");
    }

    char hook_path[256];
    int have_per_module = 0;
    if (module_id[0]) {
        snprintf(hook_path, sizeof(hook_path),
                 "/data/UserData/schwung/hooks/overtake-exit-%s.sh", module_id);
        have_per_module = (access(hook_path, X_OK) == 0);
    }

    if (have_per_module) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "%s &", hook_path);
        system(cmd);
    } else if (!module_id[0]) {
        /* No module ID file — old-style exit, run global hook for backward compat */
        system("sh -c 'test -x /data/UserData/schwung/hooks/overtake-exit.sh && "
               "/data/UserData/schwung/hooks/overtake-exit.sh' &");
    }
    /* If module ID was set but no per-module hook exists, skip cleanup —
     * don't run the global hook which may belong to another module */
}

static shim_worker_hooks_t worker_hooks;

void shim_worker_set_hooks(const shim_worker_hooks_t *hooks) {
    if (hooks) worker_hooks = *hooks;
}

static void drain_events(void) {
    while (evt_tail != evt_head) {
        uint8_t evt = evt_ring[evt_tail & (EVT_RING_SIZE - 1)];
        __sync_synchronize();
        evt_tail++;
        switch (evt) {
        case SHIM_EVT_OVERTAKE_EXIT_HOOK:
            run_overtake_exit_hook();
            break;
        case SHIM_EVT_RESTART_MOVE:
            /* Clean restart (kill as root, start fresh). Fork+exec won't
             * work because MoveOriginal has file capabilities that trigger
             * AT_SECURE, blocking LD_PRELOAD from a non-root process. */
            system("/data/UserData/schwung/restart-move.sh");
            break;
        case SHIM_EVT_SAMPLER_PREP:
            if (worker_hooks.sampler_prepare) worker_hooks.sampler_prepare();
            break;
        case SHIM_EVT_SAMPLER_FINALIZE:
            if (worker_hooks.sampler_finalize) worker_hooks.sampler_finalize();
            break;
        case SHIM_EVT_SAMPLER_CANCEL:
            if (worker_hooks.sampler_cancel_preroll) worker_hooks.sampler_cancel_preroll();
            break;
        case SHIM_EVT_SKIPBACK_SAVE:
            if (worker_hooks.skipback_save) worker_hooks.skipback_save();
            break;
        case SHIM_EVT_SKIPBACK_RESIZE:
            if (worker_hooks.skipback_resize) worker_hooks.skipback_resize();
            break;
        case SHIM_EVT_PREVIEW_PLAY:
            if (worker_hooks.preview_play_pending) worker_hooks.preview_play_pending();
            break;
        case SHIM_EVT_OVERTAKE_DSP_LOAD:
            if (worker_hooks.overtake_dsp_load_pending) worker_hooks.overtake_dsp_load_pending();
            break;
        case SHIM_EVT_OVERTAKE_DSP_FREE:
            if (worker_hooks.overtake_dsp_free_pending) worker_hooks.overtake_dsp_free_pending();
            break;
        case SHIM_EVT_BOOT_HEALTHY:
            if (worker_hooks.boot_healthy) worker_hooks.boot_healthy();
            break;
        default:
            break;
        }
    }
}

/* ---- thread ------------------------------------------------------------ */

/* Report ROUTE_EXTERNAL ring-full drops at ~1 Hz, and only when there are any.
 * Silent on an idle device by construction: no drops, no line. Reports the
 * DELTA and the running total, because "is it still dropping?" is the question
 * a stale motor raises and a cumulative counter alone cannot answer. */
static void ext_midi_drop_tick(void)
{
    static int last_total = 0;
    int total = shim_ext_midi_drops;
    int delta = total - last_total;
    if (delta <= 0) { last_total = total; return; }
    last_total = total;

    char msg[128];
    snprintf(msg, sizeof(msg),
             "ext-midi: %d MIDI_OUT ring drop(s) this window (%d total) - "
             "mailbox saturated, external CC out is lagging",
             delta, total);
    LOG_DEBUG("shim", msg);
}

/* The same shape for the shadow_ui MIDI ring. A large SysEx burst -- a Yamaha
 * 5F bulk dump is 53 USB-MIDI packets per message -- can outrun the drain, and
 * a dropped packet leaves the message still well-framed and still parseable,
 * so nothing downstream can tell. Only the dump's own declared byte count
 * disagrees. Reporting the rate is what turns that into something a user can
 * see without a capture rig (#358). */
static void ui_midi_drop_tick(void)
{
    static int last_total = 0;
    int total = shim_ui_midi_drops;
    int delta = total - last_total;
    if (delta <= 0) { last_total = total; return; }
    last_total = total;

    char msg[160];
    snprintf(msg, sizeof(msg),
             "ui-midi: %d shadow_ui ring drop(s) this window (%d total) - "
             "MIDI to tools is being lost; a large SysEx burst is outrunning "
             "the %d-packet ring",
             delta, total, SHADOW_UI_MIDI_BYTES / 4);
    LOG_DEBUG("shim", msg);
}

/* And the outbound direction, which had no counter at all until the carry gave
 * the condition a name. This one firing means a module is queueing MIDI faster
 * than the 20-slot mailbox can carry it for long enough to fill a 256-packet
 * backlog — i.e. it is ignoring the `false` that move_midi_external_send()
 * returns once backpressure engages, not merely sending something large. */
static void ui_midi_out_drop_tick(void)
{
    static int last_total = 0;
    int total = shim_ui_midi_out_drops;
    int delta = total - last_total;
    if (delta <= 0) { last_total = total; return; }
    last_total = total;

    char msg[160];
    snprintf(msg, sizeof(msg),
             "ui-midi-out: %d carry drop(s) this window (%d total) - MIDI from "
             "a module is being lost on the way OUT; it is outrunning the "
             "%d-packet carry and ignoring the send() return",
             delta, total, UI_MIDI_CARRY_PACKETS);
    LOG_DEBUG("shim", msg);
}

/*
 * Foreign cable-2 packets landing in the mailbox while a message of ours is
 * still going out -- i.e. Move's own output spliced into the middle of a SysEx
 * the receiving device is still assembling.
 *
 * Separate from the drop counter because it is a different failure with the
 * opposite remedy: a drop says we are sending too FAST for the carry, while
 * this says our message is on the wire too LONG and somebody else wrote into
 * it. Reading one as the other is what kept an interleave problem being
 * treated as a rate problem.
 */
/*
 * Packets we placed in Move's mailbox that Move never took.
 *
 * The last uninstrumented hand-off on the way out. Everything upstream of it
 * counts its own drops and reports zero under load while the screen garbles,
 * so this is where a loss inside our own system would still be invisible.
 */
/*
 * How many packets we actually placed this window.
 *
 * The positive control for every other counter here: they fire only on
 * failure, so without this a window of zeros cannot be told from a window
 * where nothing was sent -- which is how three separate captures on
 * 2026-09-11 read as "clean" while proving nothing at all.
 */
static void ui_midi_out_volume_tick(void)
{
    static int last_total = 0;
    int total = shim_ui_midi_out_placed;
    int delta = total - last_total;
    if (delta <= 0) { last_total = total; return; }
    last_total = total;

    char msg[140];
    snprintf(msg, sizeof(msg),
             "ui-midi-out: %d packet(s) placed this window (%d total)",
             delta, total);
    LOG_DEBUG("shim", msg);
}

static void ui_midi_out_stranded_tick(void)
{
    static int last_total = 0;
    int total = shim_ui_midi_out_stranded;
    int delta = total - last_total;
    if (delta <= 0) { last_total = total; return; }
    last_total = total;

    char msg[200];
    snprintf(msg, sizeof(msg),
             "ui-midi-out: %d packet(s) would have REPEATED this window (%d "
             "total) - still in the mailbox a frame later and cleared before "
             "they could be transmitted twice; a repeat corrupts a SysEx as "
             "badly as a drop",
             delta, total);
    LOG_DEBUG("shim", msg);
}

/*
 * Messages re-sent because Move's own notes were spliced into them.
 *
 * THE POSITIVE CONTROL FOR THE FIX, and the reason it is a number rather than
 * an inference from the screen: "it stopped garbling" is equally consistent
 * with the retry working and with the retry never firing while something else
 * changed. A count tells those apart; eyes do not -- and this feature has
 * already lost two days to a capture that read clean while measuring nothing.
 *
 * `unretryable` is a message too long for the retry buffer. Counted rather
 * than skipped, because a repair that quietly does not happen looks exactly
 * like one that happened and collided again.
 */
static void ui_midi_out_retry_tick(void)
{
    static int last_total = 0;
    static int last_unret = 0;
    int total = shim_ui_midi_out_retries;
    int unret = shim_ui_midi_out_unretryable;
    int delta = total - last_total;
    int udelta = unret - last_unret;
    if (delta <= 0 && udelta <= 0) { last_total = total; last_unret = unret; return; }
    last_total = total;
    last_unret = unret;

    char msg[200];
    snprintf(msg, sizeof(msg),
             "ui-midi-out: %d message(s) RESENT this window (%d total) after "
             "Move's own notes were spliced into them; %d too long to resend "
             "(%d total)",
             delta, total, udelta, unret);
    LOG_DEBUG("shim", msg);
}

static void ui_midi_out_foreign_tick(void)
{
    static int last_total = 0;
    int total = shim_ui_midi_out_foreign;
    int delta = total - last_total;
    if (delta <= 0) { last_total = total; return; }
    last_total = total;

    char msg[200];
    snprintf(msg, sizeof(msg),
             "ui-midi-out: %d foreign cable-2 packet(s) in the mailbox this "
             "window (%d total) while our own message was still going out - "
             "Move's output is interleaving with our SysEx, which corrupts it "
             "at the receiver regardless of pace",
             delta, total);
    LOG_DEBUG("shim", msg);
}

/*
 * Drain the slow-param ring.
 *
 * WHY IT IS WORTH A LOG LINE OF ITS OWN. `param=7/20051` in the spi_timing
 * block already said a serve took 20 ms; what it could not say is WHICH KEY,
 * and without that the only way forward is a differential experiment against
 * the user's ears. Twice now that has cost a full session (overtake dlopen,
 * then dr32's kit load inside synth:state). The key is in the request; this
 * carries it out.
 *
 * WARN, not DEBUG: unlike the drop counters above, this fires only when
 * something has already overrun the audio budget, so it is never noise.
 */
static void param_slow_tick(void)
{
    param_slow_entry_t e;
    char msg[256];
    int n = 0;
    while (n < PARAM_SLOW_ENTRIES && param_slow_take(&shim_param_slow, &e)) {
        if (param_slow_format(&e, msg, sizeof(msg)) > 0)
            unified_log("shim", LOG_LEVEL_WARN, "%s", msg);
        n++;
    }

    /* Loss is by construction (the callback may not wait for us) but must not
     * be silent: a non-zero count means slow serves are arriving faster than
     * 1 Hz, which is a different and worse finding than any single line above. */
    uint32_t dropped = param_slow_take_dropped(&shim_param_slow);
    if (dropped)
        unified_log("shim", LOG_LEVEL_WARN,
                    "param-slow: %u further slow serve(s) not recorded — they "
                    "are arriving faster than this report drains",
                    (unsigned)dropped);
}

static void *worker_main(void *arg) {
    (void)arg;

    /* SCHED_OTHER, pinned to cores 0-2 — keep core 3 free for the SPI
     * SCHED_FIFO 90 callback (same pattern as the link subscriber). */
    struct sched_param sp = { .sched_priority = 0 };
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(0, &mask);
    CPU_SET(1, &mask);
    CPU_SET(2, &mask);
    pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask);

    unsigned tick = 0;
    /* Engage debug flags immediately on worker start (before the first 200 ms
     * sleep) so frame-0 diagnostics (e.g. boot-window XMOS jack capture) don't
     * miss the early frames waiting for the first poll. */
    poll_flags();

    /* Jack-state persistence + boot re-assert. XMOS reports jack state only on
     * a physical plug/unplug and (observed) at boot only when the jack is OUT —
     * so booting with headphones already plugged leaves Move's enhancer on
     * "speaker" → hollow headphone audio. Read the last persisted state now and
     * re-assert it to Move ~5 s in (once its firmware is up). If the real state
     * differs (cable swapped while off), XMOS's own report corrects it shortly
     * after — this only closes the boot-with-HP-plugged gap. */
    int boot_jack = jack_state_read();        /* -1 if never persisted */
    int last_persisted = boot_jack;
    int boot_reasserted = 0;

    /* USB-C audio-out arbitration. The gate decides what is Move's boot
     * default and what is the user; see usbc_out_gate.h for why that cannot be
     * a deadline. `usbc_last_fed` is the edge detector for the level the RT
     * path publishes — it only ever writes on a change, so feeding the gate
     * once per distinct value is exactly one call per real transition. */
    usbc_gate_t usbc_gate;
    usbc_gate_init(&usbc_gate, usbc_out_state_read());  /* -1 if never persisted */
    int usbc_last_fed = -1;

    for (;;) {
        usleep(200 * 1000);             /* 200 ms cadence */
        drain_events();                 /* event latency ≤ ~200 ms */
        /* Master FX / send FX module loading: the dlopen, create_instance and
         * module.json parse of a picked module, plus the destroy_instance and
         * dlclose of the one it replaced. All of it used to run on the SPI
         * callback — one 7.7 MB CLAP bundle cost ~708 dropped frames. The RT
         * side only records the request; see shadow_fx_load_request. This
         * thread is already SCHED_OTHER on cores 0-2 and is created from shim
         * init, which is why the loader needs no thread of its own: a
         * pthread_create from a module entry point inherits SCHED_FIFO 70 and
         * starves Move's own Link Main at 35. */
        shadow_fx_load_worker_tick();
        shim_touch_trace_drain();       /* file I/O for the SPI callback */

        /* Persist jack state when the RT path reports a new CC 115 value. */
        int jp = shim_jack_persist;
        if (jp >= 0 && jp != last_persisted) {
            last_persisted = jp;
            jack_state_write(jp);
        }

        /* Feed the USB-C arbitration gate. Two things put values on the wire
         * that carry no user intent: Move's own Mic default at boot, and our
         * re-assert echoing back (the shim's SysEx emit runs earlier in the
         * same pre_transfer than its scan, so scan cannot tell our bytes from
         * Move's). Neither may reach the state file.
         *
         * This used to be a ~7 s deadline, which raced Move's assert: the
         * worker's clock starts when MoveOriginal opens the SPI device, while
         * Move's assert floats with boot load, so a slow boot landed it on the
         * trusting side and wrote Mic over a stored Main Out — reverting in
         * session and forgetting across the reboot. The gate replaces the
         * deadline with the one thing that genuinely separates the two: we
         * only ever re-assert Main Out, so during the boot window an observed
         * Mic can only have come from Move. */
        int up = shim_usbc_out_persist;
        if (up >= 0 && up != usbc_last_fed) {
            usbc_last_fed = up;
            usbc_gate_out_t act = {0};
            usbc_gate_observe(&usbc_gate, up, &act);
            if (act.replay) {
                shim_usbc_out_replay = act.replay_value;
                unified_log("shim", LOG_LEVEL_DEBUG,
                            "USB-C out: Move asserted Mic over a stored Main Out (boot) — re-asserting");
            }
            if (act.persist) usbc_out_state_write(act.persist_value);
        }

        /* Defend against Move's sampling page clearing monitoring behind our
         * back. It emits a lone 37 12 to set bit0 (the USB-C input select) and
         * carries bit1 from its own stale "Mic" UI state, which reverts the
         * hardware while 37 14 still reads Main Out — so there is no edge for
         * the observe path above to see. Debounced inside the gate so the
         * leading half of a split 37 12 / 37 14 Mic selection is not mistaken
         * for it. */
        {
            usbc_gate_out_t act = {0};
            usbc_gate_tick_monitor(&usbc_gate, shim_usbc_out_level,
                                   shim_usbc_monitor, &act);
            if (act.replay) {
                /* REPORT IT EVEN THOUGH WE NO LONGER ACT ON IT (1.3.2).
                 *
                 * This is the exact signature of the field complaint "USB-C
                 * went back to the microphone": 37 14 still reads Main Out, so
                 * Move's own Settings screen still SAYS Main Out, while bit1 —
                 * which is how Main Out actually reaches USB-C — is gone. The
                 * failure is silent at every layer, which is why the reports
                 * arrive as "it needs a reboot" with nothing to go on.
                 *
                 * The gate's verdict is the right trigger rather than a raw
                 * edge: it is already debounced over USBC_GATE_MONITOR_DEBOUNCE
                 * ticks, so the leading half of a split Mic selection cannot
                 * raise a false alarm in the very log a reporter sends us, and
                 * it is already bounded by monitor_replays_left, so one loss
                 * event costs at most USBC_GATE_MAX_REPLAYS lines.
                 *
                 * Logging is still gated on debug_log_on like everything else —
                 * this does not make the failure self-reporting, it makes a
                 * reporter's capture contain the one line that names it. */
                unified_log("shim", LOG_LEVEL_INFO,
                            "USB-C out: monitoring (37 12 bit1) cleared while the source still "
                            "reads Main Out — USB-C is now carrying the mic, and Move's screen "
                            "does not show it");
                if (usbc_out_persist_enabled) {
                    shim_usbc_out_replay = act.replay_value;
                    unified_log("shim", LOG_LEVEL_DEBUG,
                                "USB-C out: monitoring cleared by a lone 37 12 — re-asserting Main Out");
                }
            }
        }

        /* Report MIDI_OUT losses of Move's XMOS control messages. This is the
         * only place they can be reported: detection happens on the SPI
         * callback, which may not log.
         *
         * A `lost` with no `gave_up` is the defence working — the message was
         * dropped and put back. A `gave_up` means it stayed dropped, which is
         * the silent USB-C failure this exists to close, and the one line that
         * says so. */
        {
            static uint32_t last_lost = 0, last_gave_up = 0;
            uint32_t lost = shim_xmos_resend_lost;
            uint32_t gave = shim_xmos_resend_gave_up;
            if (lost != last_lost || gave != last_gave_up) {
                unified_log("shim", LOG_LEVEL_INFO,
                            "XMOS ctl msg: %u dropped from MIDI_OUT, %u re-sent, "
                            "%u gave up (a 37-family message that never reached "
                            "the wire is a silent setting change)",
                            lost, (unsigned)shim_xmos_resend_sent, gave);
                last_lost = lost;
                last_gave_up = gave;
            }
        }

        /* Backstop: on a boot where Move never asserts at all, the gate would
         * otherwise stay closed and silently swallow every user change for the
         * rest of the session. Opening it persists nothing by itself. */
        if (tick == 300) usbc_gate_force_settle(&usbc_gate);   /* ~60 s */

        /* Re-assert jack state to Move once, ~5 s after start (Move's firmware
         * is up by then). Prefer the value XMOS actually reported THIS boot
         * (captured at ~f6 into shim_jack_persist) — that's the true current
         * state and handles cables swapped while powered off. Fall back to the
         * persisted file only if XMOS hasn't reported yet this boot. */
        if (!boot_reasserted && tick >= 25) {
            boot_reasserted = 1;
            int v = (shim_jack_persist >= 0) ? shim_jack_persist : boot_jack;
            if (v >= 0) shim_inject_boot_jack = v;

            /* Re-assert the USB-C audio-out source too. The gate puts nothing
             * on the wire when the stored value is Mic — that's Move's own
             * boot default, so there is nothing to correct.
             *
             * With restore switched off in Global Settings the shim drops the
             * replay, so defending would mean guarding a re-assert that never
             * reaches the wire: the gate would spend its whole budget on
             * Move's assert and stay shut meanwhile. Restore-off still
             * *remembers* (the setting governs only whether we re-assert), so
             * open the gate instead and let the ordinary differs-from-stored
             * test run from the start. */
            if (usbc_out_persist_enabled) {
                usbc_gate_out_t act = {0};
                usbc_gate_boot_replay(&usbc_gate, &act);
                if (act.replay) shim_usbc_out_replay = act.replay_value;
            } else {
                usbc_gate_force_settle(&usbc_gate);
            }
        }

        if (tick % 5 == 0) poll_flags();          /* ~1 Hz */
        if (tick % 5 == 0) perf_shm_attach_tick();/* ~1 Hz until attached */
        if (tick % 5 == 0) rt_audit_tick();       /* ~1 Hz, no-op unless armed */
        if (tick % 5 == 0) spi_tally_tick();      /* ~1 Hz, no-op unless armed */
        model_phase_check_tick();                /* 5 Hz drain; logs only if move_model_on */
        clip_state_tick();
        lane_trace_tick();                       /* 5 Hz drain, no-op unless armed */
        worker_heartbeat();
        align_capture_tick();                    /* 5 Hz: arm on trigger, drain when full */
        if (tick % 5 == 0) {
            ext_midi_drop_tick();
            ui_midi_drop_tick();
            ui_midi_out_drop_tick();
    ui_midi_out_foreign_tick();
    ui_midi_out_retry_tick();
    ui_midi_out_stranded_tick();
    ui_midi_out_volume_tick();
            param_slow_tick();        /* always on; silent unless one overran */
            step_tap_tick();          /* always on; silent unless a step moved */
        }
        /* ~1.4 s FS scan -- every tick (200 ms) while a set load the model saw
         * is not yet aligned, so identity lands promptly even if the model's
         * own edge-triggered read raced Move's Settings.json rewrite. */
        if (tick % 7 == 0 || move_model_sync_misaligned()) shadow_poll_current_set();
        move_model_sync_housekeep();   /* liveness -> UI; expire an unresolvable misalignment */
        shadow_save_state_service();   /* the slot mix mutators only ask */
        shadow_mix_log_service();      /* ...and only count; the log is here */
        tick++;
    }
    return NULL;
}

/* ---------------------------------------------------------------------------
 * The slot loader: a chain slot's module load (see slot_load_job.h).
 *
 * Its own thread rather than a step of worker_main, whose 200 ms sleep and
 * ~1.4 s set scan would sit in front of every module pick. Woken by a
 * semaphore the SPI callback posts (sem_post is a futex wake: no allocation,
 * no lock held across it). Same scheduling as worker_main, for the same
 * reason: created here at shim init, demoted to SCHED_OTHER and pinned off
 * core 3, so neither the load nor any thread a module spawns from
 * create_instance inherits the callback's SCHED_FIFO 70.
 * ------------------------------------------------------------------------- */
static sem_t slot_loader_sem;
static void (*slot_loader_run)(void);

static void *slot_loader_main(void *arg) {
    (void)arg;
    struct sched_param sp = { .sched_priority = 0 };
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(0, &mask);
    CPU_SET(1, &mask);
    CPU_SET(2, &mask);
    pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask);
    pthread_setname_np(pthread_self(), "schwung-load");

    for (;;) {
        if (sem_wait(&slot_loader_sem) != 0) continue;   /* EINTR */
        slot_loader_run();
    }
    return NULL;
}

int shim_slot_loader_start(void (*run)(void)) {
    static volatile int started = 0;
    if (!run) return 0;
    if (__sync_lock_test_and_set(&started, 1)) return 1;
    slot_loader_run = run;
    if (sem_init(&slot_loader_sem, 0, 0) != 0) {
        started = 0;
        return 0;
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, slot_loader_main, NULL) != 0) {
        sem_destroy(&slot_loader_sem);
        started = 0;
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

void shim_slot_loader_wake(void) {
    sem_post(&slot_loader_sem);
}

void shim_worker_start(void) {
    static volatile int started = 0;
    if (__sync_lock_test_and_set(&started, 1)) return;
    pthread_t tid;
    if (pthread_create(&tid, NULL, worker_main, NULL) != 0) {
        started = 0;
        unified_log("shim", LOG_LEVEL_ERROR, "shim_worker: pthread_create failed");
        return;
    }
    pthread_detach(tid);
}
