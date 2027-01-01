/* shadow_led_queue.c - Rate-limited LED output queue
 * Extracted from schwung_shim.c for maintainability. */

#include <string.h>
#include <time.h>
#include "shadow_led_queue.h"
#include "pad_layout_shim.h"
#include "unified_log.h"
#include "clip_state.h"
#include "rec_arm.h"

/* Transport pulse counter (shadow_sampler.c). Read-only here, and only from
 * the SPI callback, which is also the only writer — no barrier needed. */
extern int shadow_transport_pulses;
extern int sampler_transport_playing;

/* Declared up here because clip_selected_track() and led_capture_record()
 * both read host.shadow_control, and they are the first users in the file. */
static led_queue_host_t host;

/* Move's clip state, decoded from the cable-0 scan below. Written on the SPI
 * callback, read by the worker. See clip_state.h -- in particular, this MUST
 * be fed at the scan rather than from move_note_led_state[], which is indexed
 * by note and so collapses the channel that carries the whole signal. */
static clip_state_t g_clip_state;
static int g_clip_state_ready;

/* Initialised on first ACCESS, not on the first LED event. Gating this on the
 * scan made seeding from Song.abl impossible in exactly the case it exists
 * for: a freshly booted device with nothing lit emits no cable-0 traffic, so
 * the table stayed NULL, the seed was skipped, and every track read "unknown"
 * until the user visited Session mode -- which is the problem, not the fix. */
static void clip_state_ensure(void) {
    if (!g_clip_state_ready) {
        clip_state_reset(&g_clip_state);
        g_clip_state_ready = 1;
    }
}
const clip_state_t *clip_state_current(void) {
    clip_state_ensure();
    return &g_clip_state;
}
int clip_selected_track(void) {
    shadow_control_t *c = host.shadow_control ? *host.shadow_control : 0;
    if (!c) return -1;
    int t = (int)c->selected_slot;
    return (t >= 0 && t < CLIP_TRACKS) ? t : -1;
}
clip_state_t *clip_state_mutable(void) {
    clip_state_ensure();
    return &g_clip_state;
}

/* ============================================================================
 * MIDI_OUT cable-0 capture ring (diagnostic)
 * ============================================================================ */
#define LED_CAPTURE_RING_SIZE 2048  /* power of 2 */
static led_capture_entry_t led_capture_ring[LED_CAPTURE_RING_SIZE];
static volatile uint32_t led_capture_head = 0;
static volatile int led_capture_enabled = 0;

static inline uint64_t led_capture_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

static inline void led_capture_record(uint8_t cable, uint8_t status,
                                      uint8_t d1, uint8_t d2) {
    if (!led_capture_enabled) return;
    uint32_t seq = ++led_capture_head;
    uint32_t idx = (seq - 1) & (LED_CAPTURE_RING_SIZE - 1);
    led_capture_ring[idx].seq = seq;
    led_capture_ring[idx].ts_us = led_capture_now_us();
    led_capture_ring[idx].cable = cable;
    led_capture_ring[idx].status = status;
    led_capture_ring[idx].d1 = d1;
    led_capture_ring[idx].d2 = d2;
    led_capture_ring[idx].pulses = (uint32_t)shadow_transport_pulses;
    {
        shadow_control_t *c = host.shadow_control ? *host.shadow_control : 0;
        led_capture_ring[idx].ui_mode = c ? c->move_ui_mode : 0;
    }
}

void led_queue_set_capture_enabled(int on) { led_capture_enabled = on ? 1 : 0; }
int led_queue_capture_enabled(void) { return led_capture_enabled; }

int led_queue_drain_capture(uint32_t *last_seq, led_capture_entry_t *out,
                            int max_out) {
    if (!last_seq || !out || max_out <= 0) return 0;
    uint32_t head = led_capture_head;
    if (head == *last_seq) return 0;
    uint32_t start = *last_seq + 1;
    uint32_t available = head - *last_seq;
    if (available > LED_CAPTURE_RING_SIZE) {
        start = head - LED_CAPTURE_RING_SIZE + 1;
    }
    int n = 0;
    for (uint32_t s = start; s != head + 1 && n < max_out; s++) {
        uint32_t idx = (s - 1) & (LED_CAPTURE_RING_SIZE - 1);
        led_capture_entry_t e = led_capture_ring[idx];
        if (e.seq != s) continue;  /* slot reused mid-read */
        out[n++] = e;
    }
    *last_seq = head;
    return n;
}

/* ============================================================================
 * Static host callbacks
 * ============================================================================ */

static int led_queue_module_initialized = 0;

/* ============================================================================
 * Internal state
 * ============================================================================ */

/* Output LED queue */
static int shadow_pending_note_color[128];   /* -1 = not pending */
static uint8_t shadow_pending_note_status[128];
static uint8_t shadow_pending_note_cin[128];
static int shadow_pending_cc_color[128];     /* -1 = not pending */
static uint8_t shadow_pending_cc_status[128];
static uint8_t shadow_pending_cc_cin[128];
static int shadow_led_queue_initialized = 0;

/* Raw packet queue for sysex and other non-note/CC messages */
#define RAW_QUEUE_SIZE 256
static uint8_t raw_queue[RAW_QUEUE_SIZE][4];  /* 4 bytes per USB-MIDI packet */
static int raw_queue_head = 0;
static int raw_queue_tail = 0;

/* Move LED state cache — continuously accumulated from Move's MIDI_OUT.
 * When entering overtake we snapshot this, and on exit we restore it. */
static int move_note_led_state[128];         /* -1 = unknown, else color */
static uint8_t move_note_led_cin[128];
static uint8_t move_note_led_status[128];
static int move_cc_led_state[128];           /* -1 = unknown, else color */
static uint8_t move_cc_led_cin[128];
static uint8_t move_cc_led_status[128];

/* JACK LED state cache — continuously accumulated from JACK MIDI output.
 * On suspend we keep this intact; on resume we replay it to restore RNBO's LEDs. */
static int jack_note_led_state[128];
static uint8_t jack_note_led_cin[128];
static uint8_t jack_note_led_status[128];
static int jack_cc_led_state[128];
static uint8_t jack_cc_led_cin[128];
static uint8_t jack_cc_led_status[128];

/* Snapshot taken at overtake entry — this is what we restore on exit */
static int snapshot_note_color[128];
static uint8_t snapshot_note_cin[128];
static uint8_t snapshot_note_status[128];
static int snapshot_cc_color[128];
static uint8_t snapshot_cc_cin[128];
static uint8_t snapshot_cc_status[128];
static int snapshot_valid = 0;
static int snapshot_skip_restore = 0;  /* set when entering with skip_led_clear — skip restore on exit */

static int move_led_restore_pending = 0;
static int move_led_clear_pending = 0;
static int move_led_pass_count = 0;  /* how many clear/restore passes remain */
static int prev_overtake_mode = 0;

/* Defined alongside the Move sysex cache near the end of this file. */
static void cancel_move_sysex_restore_and_thaw(void);

/* ============================================================================
 * Hardware LED indices — only target LEDs that physically exist on Move.
 * ============================================================================ */
static const int hw_note_leds[] = {
    /* Steps 1-16 */
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    /* Pads 1-32 */
    68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,
    80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91,
    92, 93, 94, 95, 96, 97, 98, 99
};
#define HW_NOTE_LED_COUNT (sizeof(hw_note_leds) / sizeof(hw_note_leds[0]))

static const int hw_cc_leds[] = {
    /* UI buttons below sequencer steps */
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    /* Track row LEDs */
    40, 41, 42, 43,
    /* White LED buttons */
    49, 50, 51, 52, 54, 55, 56, 58, 60, 62, 63,
    /* Encoder/knob LEDs (RGB, set via CC on ch16) */
    71, 72, 73, 74, 75, 76, 77, 78,
    /* Transport / record (RGB) */
    85, 86, 88, 118, 119
};
#define HW_CC_LED_COUNT (sizeof(hw_cc_leds) / sizeof(hw_cc_leds[0]))

/* Input LED queue (external MIDI cable 2) */
static int shadow_input_pending_note_color[128];   /* -1 = not pending */
static uint8_t shadow_input_pending_note_status[128];
static uint8_t shadow_input_pending_note_cin[128];
static int shadow_input_queue_initialized = 0;

/* ============================================================================
 * Init
 * ============================================================================ */

void led_queue_init(const led_queue_host_t *h) {
    host = *h;
    shadow_led_queue_initialized = 0;
    shadow_input_queue_initialized = 0;
    snapshot_valid = 0;
    snapshot_skip_restore = 0;
    move_led_restore_pending = 0;
    move_led_clear_pending = 0;
    move_led_pass_count = 0;
    prev_overtake_mode = 0;
    for (int i = 0; i < 128; i++) {
        move_note_led_state[i] = -1;
        move_cc_led_state[i] = -1;
        snapshot_note_color[i] = -1;
        snapshot_cc_color[i] = -1;
    }
    for (int i = 0; i < 128; i++) {
        jack_note_led_state[i] = -1;
        jack_cc_led_state[i] = -1;
    }
    led_queue_module_initialized = 1;
}

/* ============================================================================
 * Output LED queue
 * ============================================================================ */

void shadow_init_led_queue(void) {
    if (shadow_led_queue_initialized) return;
    for (int i = 0; i < 128; i++) {
        shadow_pending_note_color[i] = -1;
        shadow_pending_cc_color[i] = -1;
    }
    shadow_led_queue_initialized = 1;
}

void shadow_queue_led(uint8_t cin, uint8_t status, uint8_t data1, uint8_t data2) {
    uint8_t type = status & 0xF0;
    if (type == 0x90) {
        /* Note-on: queue by note number (last-writer-wins) */
        shadow_pending_note_color[data1] = data2;
        shadow_pending_note_status[data1] = status;
        shadow_pending_note_cin[data1] = cin;
    } else if (type == 0xB0) {
        /* CC: queue by CC number (last-writer-wins) */
        shadow_pending_cc_color[data1] = data2;
        shadow_pending_cc_status[data1] = status;
        shadow_pending_cc_cin[data1] = cin;
    } else {
        /* Sysex and other messages: FIFO queue */
        int next = (raw_queue_head + 1) % RAW_QUEUE_SIZE;
        if (next != raw_queue_tail) {
            raw_queue[raw_queue_head][0] = cin;
            raw_queue[raw_queue_head][1] = status;
            raw_queue[raw_queue_head][2] = data1;
            raw_queue[raw_queue_head][3] = data2;
            raw_queue_head = next;
        }
    }
}

/* Queue all-off for only the real hardware LEDs */
static void queue_hw_leds_off(void) {
    shadow_init_led_queue();
    const uint8_t *passthrough = host.passthrough_ccs;
    for (int j = 0; j < (int)HW_NOTE_LED_COUNT; j++) {
        int i = hw_note_leds[j];
        shadow_pending_note_color[i] = 0;
        shadow_pending_note_status[i] = 0x90;
        shadow_pending_note_cin[i] = 0x09;
    }
    for (int j = 0; j < (int)HW_CC_LED_COUNT; j++) {
        int i = hw_cc_leds[j];
        /* Passthrough CCs stay driven by Move firmware — don't force them off. */
        if (passthrough && i >= 0 && i < 128 && passthrough[i]) continue;
        shadow_pending_cc_color[i] = 0;
        shadow_pending_cc_status[i] = 0xB0;
        shadow_pending_cc_cin[i] = 0x0B;
    }
}

/* Queue snapshot restore for real hardware LEDs:
 * restore snapshotted color, or off if snapshot was -1 */
static void queue_hw_leds_restore(void) {
    shadow_init_led_queue();
    const uint8_t *passthrough = host.passthrough_ccs;
    for (int j = 0; j < (int)HW_NOTE_LED_COUNT; j++) {
        int i = hw_note_leds[j];
        if (snapshot_note_color[i] >= 0) {
            shadow_pending_note_color[i] = snapshot_note_color[i];
            shadow_pending_note_status[i] = snapshot_note_status[i];
            shadow_pending_note_cin[i] = snapshot_note_cin[i];
        } else {
            shadow_pending_note_color[i] = 0;
            shadow_pending_note_status[i] = 0x90;
            shadow_pending_note_cin[i] = 0x09;
        }
    }
    for (int j = 0; j < (int)HW_CC_LED_COUNT; j++) {
        int i = hw_cc_leds[j];
        /* Passthrough CCs have been driven live by Move during overtake —
         * hardware already matches firmware. Snapshot is stale; skip restore. */
        if (passthrough && i >= 0 && i < 128 && passthrough[i]) continue;
        if (snapshot_cc_color[i] >= 0) {
            shadow_pending_cc_color[i] = snapshot_cc_color[i];
            shadow_pending_cc_status[i] = snapshot_cc_status[i];
            shadow_pending_cc_cin[i] = snapshot_cc_cin[i];
        } else {
            shadow_pending_cc_color[i] = 0;
            shadow_pending_cc_status[i] = 0xB0;
            shadow_pending_cc_cin[i] = 0x0B;
        }
    }
}

/* A suspend-keeps-JS tool can explicitly hand LED ownership back to Move.
 * In that path, replaying any queued tool LEDs after the mode transition would
 * immediately overwrite Move's native note-layout repaint. Drop every pending
 * framework write and thaw the pre-overtake sysex cache instead. */
static void discard_pending_shadow_leds(void) {
    shadow_init_led_queue();
    for (int i = 0; i < 128; i++) {
        shadow_pending_note_color[i] = -1;
        shadow_pending_cc_color[i] = -1;
    }
    raw_queue_tail = raw_queue_head;
    move_led_restore_pending = 0;
    move_led_clear_pending = 0;
    move_led_pass_count = 0;
    cancel_move_sysex_restore_and_thaw();
}

/*
 * Hand the encoder rings back to Move.
 *
 * THE COLOUR IS IN THE SYSEX, NOT IN THE CC. The first version of this
 * replayed move_cc_led_state[71..78] and every ring came back BLANK, because
 * that cache does not hold what it looks like it holds: this file already says
 * so a few hundred lines down, in the Move sysex cache header --
 *
 *     "Move firmware emits RGB LED colors for the track row, KNOB LEDS,
 *      transport, etc. via ... sysex. The CC packets are just latch triggers
 *      — the actual color comes from the sysex."
 *
 * So move_cc_led_state[71..78] is a latch or nothing at all, restoring it
 * restored a latch or a zero, and dark is what you get. I read that comment
 * before writing the first version and used the CC cache anyway.
 *
 * The right cache is move_sysex_led_cache, and the right call is the one
 * overtake exit already makes — which is exactly what was asked for: "we need
 * to do the same thing we do with overtake/tools". It replays every LED Move
 * has told us about, the rings among them, at Move's own last colour.
 *
 * WHY THE WHOLE SURFACE AND NOT JUST THE EIGHT. The sysex addresses LEDs by an
 * index whose mapping to the encoders is not recorded anywhere in this tree,
 * and the capture facility that could establish it (led_queue_set_capture_
 * enabled) has no caller and no dump path. Replaying everything needs no such
 * mapping and is the proven path. It is also harmless where it lands: the
 * grid is exited either into the chain editor, which repaints its own LEDs
 * from the next tick, or out of shadow altogether, where Move's state IS the
 * correct state.
 *
 * SPI-callback safe: this only arms the restore; the packets go out over the
 * following frames from led_queue_flush_move_sysex_restore.
 */
static void service_knob_led_restore(shadow_control_t *ctrl) {
    if (!ctrl || !ctrl->restore_knob_leds) return;
    ctrl->restore_knob_leds = 0;   /* an edge, not a state */
    led_queue_restore_move_sysex_leds();
}

/* Move's Record button, decoded from its LED (rec_arm.h). Written on the SPI
 * callback by the cable-0 scan below; read by the shim to arm the lanes and by
 * the worker to log it. Independent ints, so a torn read is at worst one frame
 * stale, and the recording window is beats long. */
static rec_arm_t g_rec_arm;

int shadow_rec_arm_recording(void) { return g_rec_arm.recording; }
int shadow_rec_arm_flashing(void)  { return g_rec_arm.flashing; }
int shadow_rec_arm_seen(void)      { return g_rec_arm.seen; }

/* Move's LED writes for one note range out of this frame's MIDI_OUT: note
 * on/off, and the 6-packet RGB sysex command whose index is in the range
 * (same framing the co-run strip below reads). Pads are 68-99, steps 16-31. */
static void strip_move_note_leds(uint8_t *midi_out, int lo, int hi) {
    for (int i = 0; i < HW_MIDI_OUT_SIZE; i += 4) {
        if (((midi_out[i] >> 4) & 0x0F) != 0) continue;
        uint8_t type = midi_out[i+1] & 0xF0;
        uint8_t d1 = midi_out[i+2];
        if ((type == 0x90 || type == 0x80) && d1 >= lo && d1 <= hi) {
            midi_out[i] = 0; midi_out[i+1] = 0; midi_out[i+2] = 0; midi_out[i+3] = 0;
        }
    }
    for (int i = 8; i + 12 < HW_MIDI_OUT_SIZE; i += 4) {
        if ((midi_out[i] & 0x0F) != 0x04) continue;
        if (((midi_out[i] >> 4) & 0x0F) != 0) continue;
        if (midi_out[i+1] != 0x3B) continue;
        uint8_t idx = midi_out[i+3];
        if (idx < lo || idx > hi) continue;
        int start = i - 8;
        if ((midi_out[start] & 0x0F) != 0x04 || midi_out[start+1] != 0xF0) continue;
        for (int z = start; z <= i + 12 && z < HW_MIDI_OUT_SIZE; z += 4) {
            midi_out[z] = 0; midi_out[z+1] = 0; midi_out[z+2] = 0; midi_out[z+3] = 0;
        }
    }
}

void shadow_clear_move_leds_if_overtake(void) {
    shadow_control_t *ctrl = host.shadow_control ? *host.shadow_control : NULL;
    int cur_overtake = (ctrl && ctrl->overtake_mode >= 2) ? 1 : 0;

    uint8_t *midi_out = host.midi_out_buf;
    if (!midi_out) {
        prev_overtake_mode = cur_overtake;
        return;
    }

    /* Scan Move's MIDI_OUT and cache LED state.
     * When not in overtake, always cache. When in overtake with skip_led_clear,
     * also cache since Move's LEDs are passing through and we want an up-to-date
     * snapshot for restore on exit. */
    if (!cur_overtake || (ctrl && ctrl->skip_led_clear)) {
        for (int i = 0; i < HW_MIDI_OUT_SIZE; i += 4) {
            uint8_t cable = (midi_out[i] >> 4) & 0x0F;
            uint8_t cin_type = midi_out[i] & 0x0F;
            uint8_t type = midi_out[i+1] & 0xF0;
            if (cable == 0 && (type == 0x90 || type == 0x80 || type == 0xB0)) {
                uint8_t d1 = midi_out[i+2];
                uint8_t d2 = midi_out[i+3];
                clip_state_ensure();
                /* Move's step playhead: the lit step button, d2=126. An
                 * INDEPENDENT measure of musical position, used to check our
                 * phase rather than to produce it. */
                if (d1 >= 16 && d1 <= 31 && type == 0x90 && d2 == 126)
                    clip_playhead_record((uint8_t)(d1 - 16),
                                         (uint32_t)shadow_transport_pulses);
                g_clip_state.track_window = ctrl ? (int)ctrl->track_window : 0;
                clip_state_on_led(&g_clip_state, midi_out[i+1], d1, d2,
                                  (uint32_t)shadow_transport_pulses,
                                  sampler_transport_playing,
                                  ctrl ? ctrl->move_ui_mode : 0);
                /* Move's Record button, read over its shoulder. Accumulates
                 * only -- the decision is rec_arm_frame_end() after the loop,
                 * because a burst holds `static 127` followed by `blink`. */
                rec_arm_on_led(&g_rec_arm, midi_out[i+1], d1, d2);
                if (type == 0x90 || type == 0x80) {
                    /* Move turns pad LEDs off via note-off (0x80); normalize
                     * to note-on with d2=0 so restore emits a uniform 0x90. */
                    int color = (type == 0x80) ? 0 : d2;
                    move_note_led_state[d1] = color;
                    move_note_led_status[d1] = 0x90;
                    move_note_led_cin[d1] = 0x09;
                } else {
                    move_cc_led_state[d1] = d2;
                    move_cc_led_status[d1] = midi_out[i+1];
                    move_cc_led_cin[d1] = midi_out[i];
                }
                led_capture_record(cable, midi_out[i+1], d1, d2);
            } else if (cable == 0 && cin_type >= 0x04 && cin_type <= 0x07) {
                /* Cable-0 sysex from Move firmware. Feed the Move-side parser
                 * so we can cache RGB LED commands for overtake-exit restore. */
                led_queue_move_sysex_packet(midi_out[i], midi_out[i+1],
                                            midi_out[i+2], midi_out[i+3]);
                led_capture_record(cable, midi_out[i+1], midi_out[i+2], midi_out[i+3]);
            }
        }

        /* ONE decision per frame, from the LAST CC 86 in it. Inside the same
         * gate as the scan that feeds it: when the scan does not run (overtake
         * without skip_led_clear) nothing was offered, and a frame that offered
         * nothing must leave the state alone rather than clear it. */
        rec_arm_frame_end(&g_rec_arm);

        /* A deferred ch-9 OFF is resolved by TIME when nothing contradicts it,
         * and no LED event announces that -- Move said all it was going to say
         * at the OFF. Inside the same gate as the scan on purpose: while we are
         * blind (overtake without skip_led_clear) nothing COULD have come along
         * to call it a replacement, so expiring it there would be a verdict
         * reached without evidence. See clip_state.h, pending_off_slot. */
        clip_state_ensure();
        clip_state_expire_pending_off(&g_clip_state,
                                      (uint32_t)shadow_transport_pulses);
    }

    /* AFTER the scan, so the cache is this frame's, and only outside overtake,
     * which owns the whole surface and runs its own snapshot/restore. */
    if (!cur_overtake) service_knob_led_restore(ctrl);

    /* Finger-drumming layouts: Move's pad lights go where its sounds went.
     * After the scan, so its cache keeps Move's view; before the Scenes
     * strip, which would hide writes from the layout's own. */
    pad_layout_leds_out(ctrl, midi_out, HW_MIDI_OUT_SIZE,
                        !cur_overtake && ctrl && ctrl->display_mode &&
                        (ctrl->scene_surface & SCENE_SURF_PADS));

    /* WHAT THE SCENES SCREEN HAS TAKEN (shadow_control_t.scene_surface):
     * Move keeps repainting pads and steps -- a playing clip, the step
     * playhead -- and each repaint would land over the scene colours.
     * Stripped AFTER the scan above, so the cache stays current and a release
     * puts back what Move last drew, not what it drew before the screen
     * opened. */
    {
        static int prev_surface = 0;
        const int cur_surface = (!cur_overtake && ctrl && ctrl->display_mode)
                                ? (ctrl->scene_surface & (SCENE_SURF_PADS | SCENE_SURF_STEPS)) : 0;
        if (cur_surface & SCENE_SURF_PADS) strip_move_note_leds(midi_out, 68, 99);
        if (cur_surface & SCENE_SURF_STEPS) strip_move_note_leds(midi_out, 16, 31);
        const int released = prev_surface & ~cur_surface;
        for (int part = 0; part < 2; part++) {
            const int bit = part ? SCENE_SURF_STEPS : SCENE_SURF_PADS;
            if (!(released & bit)) continue;
            const int lo = part ? 16 : 68, hi = part ? 31 : 99;
            for (int n = lo; n <= hi; n++) {
                shadow_queue_led(move_note_led_status[n] ? move_note_led_cin[n] : 0x09,
                                 move_note_led_status[n] ? move_note_led_status[n] : 0x90,
                                 (uint8_t)n, (uint8_t)(move_note_led_state[n] > 0 ? move_note_led_state[n] : 0));
            }
        }
        if (released) led_queue_restore_move_sysex_leds();
        prev_surface = cur_surface;
    }

    /* On transition into overtake: snapshot LED state, then clear (or restore).
     * Two passes to catch any Move re-asserts between frames.
     * If skip_led_clear is set, restore the snapshot instead of clearing
     * so pad colors stay visible (e.g. song-mode). */
    if (!prev_overtake_mode && cur_overtake) {
        memcpy(snapshot_note_color, move_note_led_state, sizeof(snapshot_note_color));
        memcpy(snapshot_note_cin, move_note_led_cin, sizeof(snapshot_note_cin));
        memcpy(snapshot_note_status, move_note_led_status, sizeof(snapshot_note_status));
        memcpy(snapshot_cc_color, move_cc_led_state, sizeof(snapshot_cc_color));
        memcpy(snapshot_cc_cin, move_cc_led_cin, sizeof(snapshot_cc_cin));
        memcpy(snapshot_cc_status, move_cc_led_status, sizeof(snapshot_cc_status));
        snapshot_valid = 1;

        snapshot_skip_restore = (ctrl && ctrl->skip_led_clear) ? 1 : 0;
        if (snapshot_skip_restore) {
            /* Do nothing — LEDs are already correct and Move's MIDI_OUT
             * passes through during overtake with skip_led_clear.
             * No restore needed (avoids LED flicker from re-sending). */
            move_led_restore_pending = 0;
            move_led_clear_pending = 0;
            move_led_pass_count = 0;
        } else {
            queue_hw_leds_off();
            move_led_clear_pending = 1;
            move_led_restore_pending = 0;
            move_led_pass_count = 1;
            /* Freeze the Move sysex cache so the tool's own sysex doesn't
             * pollute the pre-overtake RGB snapshot. Unfrozen after restore. */
            led_queue_freeze_move_sysex_cache();
        }
    }

    /* On transition out of overtake: normally restore from snapshot.
     * LEDs we captured get restored; unknowns get turned off.
     * Two passes to catch stragglers.
     * If skip_led_clear was active at entry, LEDs have been passing through
     * live so Move's current state is already on hardware — no restore needed.
     * A suspend-keeps-JS tool may also set skip_led_clear immediately before
     * dropping overtake_mode. That is a one-shot request to let Move repaint
     * natively instead of replaying an incomplete entry snapshot. */
    if (prev_overtake_mode && !cur_overtake) {
        int native_repaint = (ctrl && ctrl->skip_led_clear) ? 1 : 0;
        if (snapshot_valid && !snapshot_skip_restore && !native_repaint) {
            queue_hw_leds_restore();
            move_led_restore_pending = 1;
            move_led_clear_pending = 0;
            move_led_pass_count = 1;
            /* Also restore Move-firmware-side sysex RGB commands so track row
             * and other RGB LEDs get their pre-overtake colors back. */
            led_queue_restore_move_sysex_leds();
        } else if (native_repaint && !snapshot_skip_restore) {
            /* The entry snapshot can be incomplete for dynamic note layouts
             * and Shift-row icons. Keep Move's fresh output authoritative. */
            discard_pending_shadow_leds();
        }
        /* skip_led_clear doubles as the exit repaint request. Consume it on
         * the audio-side transition so JS cannot clear it too early. */
        if (ctrl) ctrl->skip_led_clear = 0;
        snapshot_skip_restore = 0;
        snapshot_valid = 0;
    }

    prev_overtake_mode = cur_overtake;

    /* During overtake: clear Move's cable-0 LED packets from MIDI_OUT
     * so the overtake module has full LED control.
     * If skip_led_clear is set, let Move's LEDs pass through (e.g. song-mode
     * wants Move's pad colors to update as clips play). */
    if (!cur_overtake) return;

    /* Move-native co-run: the tool sets skip_led_clear=1 so Move's CC + sysex
     * LED writes pass through (knob rings, master, track buttons, etc.). But
     * Move also re-asserts the surfaces the tool keeps (per keep_mask), which
     * would clobber the tool's own LED rendering. Strip Move's CC / note-on /
     * note-off LED writes for any surface group the tool keeps; events the
     * tool cedes pass through so Move's LEDs reach hardware. Sysex writes
     * (status 0xF0-0xF7) and unclassified events aren't currently
     * group-mapped and pass through unchanged — sysex carries knob-ring +
     * master colors (palette idx 71-79) and the framework leaves those alone.
     * Runs BEFORE the skip_led_clear early-return so it takes priority. */
    if (corun_target(ctrl) == CORUN_TARGET_MOVE_NATIVE) {
        /* LED ownership uses led_keep_mask (falls back to keep_mask): a tool can
         * own a surface's LEDs while still ceding its input — input routing in
         * corun_event_owner still uses keep_mask. */
        uint32_t keep = corun_led_keep_mask_eff(ctrl);
        for (int i = 0; i < HW_MIDI_OUT_SIZE; i += 4) {
            uint8_t cable = (midi_out[i] >> 4) & 0x0F;
            if (cable != 0) continue;
            uint8_t type = midi_out[i+1] & 0xF0;
            uint8_t d1 = midi_out[i+2];
            uint32_t grp = corun_group_for_event(type, d1);
            if (grp && (keep & grp)) {
                midi_out[i] = 0; midi_out[i+1] = 0; midi_out[i+2] = 0; midi_out[i+3] = 0;
            }
        }
        /* RGB-sysex LEDs: Move lights pads / track buttons / knob rings via the
         * Ableton LED sysex (F0 00 21 1D 01 01 3B <subcmd> <idx> <6 rgb bytes> F7,
         * one LED per command, 6 USB-MIDI packets). The idx equals the control's
         * CC (buttons/knobs) or note (pads), so the SAME group map classifies it.
         * Strip the whole command for groups the tool owns for LEDs — so a tool
         * that owns e.g. the track-button LEDs (CC 40-43) beats Move's playback
         * repaints, while groups it cedes (knob rings) still show Move's colors.
         * The note/CC loop above doesn't touch sysex, hence this second pass.
         * The marker packet is "04 3B <subcmd> <idx>" (3rd of the 6); the command
         * spans [i-8 .. i+12], starting at the "04 F0 ..." packet. */
        for (int i = 8; i + 12 < HW_MIDI_OUT_SIZE; i += 4) {
            if ((midi_out[i] & 0x0F) != 0x04) continue;        /* sysex start/continue */
            if (((midi_out[i] >> 4) & 0x0F) != 0) continue;    /* cable 0 */
            if (midi_out[i+1] != 0x3B) continue;               /* RGB LED command marker */
            uint8_t idx = midi_out[i+3];
            uint32_t grp = corun_group_for_event(0xB0, idx);   /* idx as a CC (buttons/knobs) */
            if (!grp) grp = corun_group_for_event(0x90, idx);  /* idx as a note (pads/steps) */
            if (!(grp && (keep & grp))) continue;
            int start = i - 8;
            /* Confirm this is a real 6-packet command before zeroing the span. */
            if ((midi_out[start] & 0x0F) != 0x04 || midi_out[start+1] != 0xF0) continue;
            for (int z = start; z <= i + 12 && z < HW_MIDI_OUT_SIZE; z += 4) {
                midi_out[z] = 0; midi_out[z+1] = 0; midi_out[z+2] = 0; midi_out[z+3] = 0;
            }
        }
        return;
    }

    if (ctrl && ctrl->skip_led_clear) return;

    /* Per-module passthrough list: CCs the module yielded to Move
     * (capabilities.button_passthrough) keep their firmware LEDs. */
    const uint8_t *passthrough = host.passthrough_ccs;

    int suppress_sysex = (ctrl && ctrl->overtake_suppress_sysex);
    for (int i = 0; i < HW_MIDI_OUT_SIZE; i += 4) {
        uint8_t cable = (midi_out[i] >> 4) & 0x0F;
        uint8_t cin  = midi_out[i] & 0x0F;
        uint8_t type = midi_out[i+1] & 0xF0;
        if (cable != 0) continue;
        if (type == 0x90) {
            /* Note LEDs (pads) — always cleared; no passthrough list. */
            midi_out[i] = 0;
            midi_out[i+1] = 0;
            midi_out[i+2] = 0;
            midi_out[i+3] = 0;
        } else if (type == 0xB0) {
            uint8_t d1 = midi_out[i+2];
            if (passthrough && d1 < 128 && passthrough[d1]) continue;
            midi_out[i] = 0;
            midi_out[i+1] = 0;
            midi_out[i+2] = 0;
            midi_out[i+3] = 0;
        } else if (suppress_sysex && cin >= 0x04 && cin <= 0x07) {
            /* Move's RGB pad/clip/grid LEDs ride cable-0 sysex (the Ableton
             * F0 00 21 1D ... LED command). The note/CC strips above don't
             * touch sysex, so by default Move's RGB repaints pass through —
             * fine when its sequencer is stopped, but they fight the tool's
             * LEDs once a tool (dAVEBOx Clock Follow) keeps Move running.
             * Opt-in: strip every cable-0 sysex packet (start/continue/end,
             * CIN 0x04-0x07) so the tool owns RGB too. Safe because such a
             * tool paints its own pads via note-palette / CC, injected into
             * the mailbox AFTER this strip. */
            midi_out[i] = 0;
            midi_out[i+1] = 0;
            midi_out[i+2] = 0;
            midi_out[i+3] = 0;
        }
    }
}

void shadow_flush_pending_leds(void) {
    shadow_init_led_queue();

    uint8_t *midi_out = host.midi_out_buf;
    if (!midi_out) return;

    shadow_control_t *ctrl = host.shadow_control ? *host.shadow_control : NULL;
    int overtake = ctrl && ctrl->overtake_mode >= 2;

    /* Count how many slots are already used */
    int used = 0;
    for (int i = 0; i < HW_MIDI_OUT_SIZE; i += 4) {
        if (midi_out[i] != 0 || midi_out[i+1] != 0 ||
            midi_out[i+2] != 0 || midi_out[i+3] != 0) {
            used += 4;
        }
    }

    /* In overtake mode use full buffer (after clearing Move's LEDs).
     * In normal mode stay within safe limit to coexist with Move's packets.
     * During restore, use a higher budget to get LEDs back quickly. */
    int skip_led_clear = ctrl && ctrl->skip_led_clear;
    int max_bytes = overtake ? HW_MIDI_OUT_SIZE : SHADOW_LED_QUEUE_SAFE_BYTES;
    int available = (max_bytes - used) / 4;
    int budget;
    if (overtake) {
        budget = SHADOW_LED_OVERTAKE_BUDGET;
    } else if (move_led_restore_pending || move_led_clear_pending) {
        budget = SHADOW_LED_RESTORE_BUDGET;
    } else {
        budget = SHADOW_LED_MAX_UPDATES_PER_TICK;
    }
    /* When skip_led_clear is active, Move's packets fill the buffer.
     * We can still replace matching packets, so don't bail on available<=0.
     * Note: restore-pending intentionally does NOT replace in place — letting
     * Move's fresh post-exit packets win avoids restoring stale snapshot
     * values from views that no longer match (e.g. mid-Shift session/note). */
    int replace_in_place = skip_led_clear;
    if (!replace_in_place && (available <= 0 || budget <= 0)) return;
    if (budget <= 0) return;
    if (!replace_in_place && budget > available) budget = available;

    int sent = 0;
    int hw_offset = 0;

    /* First flush pending note-on messages */
    int notes_remaining = 0;
    for (int i = 0; i < 128 && sent < budget; i++) {
        if (shadow_pending_note_color[i] >= 0) {
            int slot = -1;
            /* When skip_led_clear or restore is active, first try to replace
             * Move's existing packet for the same note (buffer may be full). */
            if (replace_in_place) {
                for (int s = 0; s < HW_MIDI_OUT_SIZE; s += 4) {
                    uint8_t type = midi_out[s+1] & 0xF0;
                    if (type == 0x90 && midi_out[s+2] == (uint8_t)i) {
                        slot = s;
                        break;
                    }
                }
            }
            /* Fall back to finding an empty slot */
            if (slot < 0) {
                while (hw_offset < HW_MIDI_OUT_SIZE) {
                    if (midi_out[hw_offset] == 0 && midi_out[hw_offset+1] == 0 &&
                        midi_out[hw_offset+2] == 0 && midi_out[hw_offset+3] == 0) {
                        break;
                    }
                    hw_offset += 4;
                }
                if (hw_offset < HW_MIDI_OUT_SIZE) {
                    slot = hw_offset;
                    hw_offset += 4;
                }
            }
            if (slot < 0) break;  /* No slot found at all */

            midi_out[slot] = shadow_pending_note_cin[i];
            midi_out[slot+1] = shadow_pending_note_status[i];
            midi_out[slot+2] = (uint8_t)i;
            midi_out[slot+3] = (uint8_t)shadow_pending_note_color[i];
            shadow_pending_note_color[i] = -1;
            sent++;
        }
    }
    for (int i = 0; i < 128; i++) {
        if (shadow_pending_note_color[i] >= 0) { notes_remaining = 1; break; }
    }

    /* Then flush pending CC messages */
    int ccs_remaining = 0;
    for (int i = 0; i < 128 && sent < budget; i++) {
        if (shadow_pending_cc_color[i] >= 0) {
            int slot = -1;
            if (replace_in_place) {
                for (int s = 0; s < HW_MIDI_OUT_SIZE; s += 4) {
                    uint8_t type = midi_out[s+1] & 0xF0;
                    if (type == 0xB0 && midi_out[s+2] == (uint8_t)i) {
                        slot = s;
                        break;
                    }
                }
            }
            if (slot < 0) {
                while (hw_offset < HW_MIDI_OUT_SIZE) {
                    if (midi_out[hw_offset] == 0 && midi_out[hw_offset+1] == 0 &&
                        midi_out[hw_offset+2] == 0 && midi_out[hw_offset+3] == 0) {
                        break;
                    }
                    hw_offset += 4;
                }
                if (hw_offset < HW_MIDI_OUT_SIZE) {
                    slot = hw_offset;
                    hw_offset += 4;
                }
            }
            if (slot < 0) break;

            midi_out[slot] = shadow_pending_cc_cin[i];
            midi_out[slot+1] = shadow_pending_cc_status[i];
            midi_out[slot+2] = (uint8_t)i;
            midi_out[slot+3] = (uint8_t)shadow_pending_cc_color[i];
            shadow_pending_cc_color[i] = -1;
            sent++;
        }
    }
    for (int i = 0; i < 128; i++) {
        if (shadow_pending_cc_color[i] >= 0) { ccs_remaining = 1; break; }
    }

    /* Flush raw packet queue (sysex, etc.) */
    while (raw_queue_tail != raw_queue_head && sent < budget) {
        while (hw_offset < HW_MIDI_OUT_SIZE) {
            if (midi_out[hw_offset] == 0 && midi_out[hw_offset+1] == 0 &&
                midi_out[hw_offset+2] == 0 && midi_out[hw_offset+3] == 0) {
                break;
            }
            hw_offset += 4;
        }
        if (hw_offset >= HW_MIDI_OUT_SIZE) break;

        midi_out[hw_offset]   = raw_queue[raw_queue_tail][0];
        midi_out[hw_offset+1] = raw_queue[raw_queue_tail][1];
        midi_out[hw_offset+2] = raw_queue[raw_queue_tail][2];
        midi_out[hw_offset+3] = raw_queue[raw_queue_tail][3];
        hw_offset += 4;
        raw_queue_tail = (raw_queue_tail + 1) % RAW_QUEUE_SIZE;
        sent++;
    }

    /* When a pass completes, either queue the next pass or clear the flags */
    if ((move_led_restore_pending || move_led_clear_pending) &&
        !notes_remaining && !ccs_remaining) {
        if (move_led_pass_count > 0) {
            move_led_pass_count--;
            /* Queue another pass of the same type */
            if (move_led_clear_pending) {
                queue_hw_leds_off();
            } else {
                queue_hw_leds_restore();
            }
        } else {
            move_led_restore_pending = 0;
            move_led_clear_pending = 0;
        }
    }

    /* Progressive sysex LED restore — 1 LED per tick (6 packets).
     * The hardware's sysex parser appears to only process one complete
     * sysex message per SPI frame. Sending 2 causes the second to be
     * dropped. We do multiple passes for reliability. */
    led_queue_flush_jack_sysex_restore(1);
    led_queue_flush_move_sysex_restore(1);
}

/* ============================================================================
 * Input LED queue (external MIDI cable 2)
 * ============================================================================ */

static void shadow_init_input_led_queue(void) {
    if (shadow_input_queue_initialized) return;
    for (int i = 0; i < 128; i++) {
        shadow_input_pending_note_color[i] = -1;
    }
    shadow_input_queue_initialized = 1;
}

void shadow_queue_input_led(uint8_t cin, uint8_t status, uint8_t note, uint8_t velocity) {
    shadow_init_input_led_queue();
    uint8_t type = status & 0xF0;
    if (type == 0x90) {
        shadow_input_pending_note_color[note] = velocity;
        shadow_input_pending_note_status[note] = status;
        shadow_input_pending_note_cin[note] = cin;
    }
}

int led_queue_get_note_led_color(int note) {
    if (note < 0 || note >= 128) return -1;
    return move_note_led_state[note];
}

void led_queue_cache_jack_led(uint8_t cin, uint8_t status, uint8_t data1, uint8_t data2) {
    uint8_t type = status & 0xF0;
    if (type == 0x90) {
        jack_note_led_state[data1] = data2;
        jack_note_led_status[data1] = status;
        jack_note_led_cin[data1] = cin;
    } else if (type == 0xB0) {
        jack_cc_led_state[data1] = data2;
        jack_cc_led_status[data1] = status;
        jack_cc_led_cin[data1] = cin;
    }
}

void led_queue_clear_jack_cache(void) {
    for (int i = 0; i < 128; i++) {
        jack_note_led_state[i] = -1;
        jack_cc_led_state[i] = -1;
    }
    led_queue_clear_jack_sysex_cache();
}

void led_queue_restore_jack_leds(void) {
    shadow_init_led_queue();
    for (int j = 0; j < (int)HW_NOTE_LED_COUNT; j++) {
        int i = hw_note_leds[j];
        if (jack_note_led_state[i] >= 0) {
            shadow_pending_note_color[i] = jack_note_led_state[i];
            shadow_pending_note_status[i] = jack_note_led_status[i];
            shadow_pending_note_cin[i] = jack_note_led_cin[i];
        }
    }
    for (int j = 0; j < (int)HW_CC_LED_COUNT; j++) {
        int i = hw_cc_leds[j];
        if (jack_cc_led_state[i] >= 0) {
            shadow_pending_cc_color[i] = jack_cc_led_state[i];
            shadow_pending_cc_status[i] = jack_cc_led_status[i];
            shadow_pending_cc_cin[i] = jack_cc_led_cin[i];
        }
    }
}

void shadow_flush_pending_input_leds(void) {
    uint8_t *ui_midi = host.shadow_ui_midi_shm ? *host.shadow_ui_midi_shm : NULL;
    shadow_control_t *ctrl = host.shadow_control ? *host.shadow_control : NULL;
    if (!ui_midi || !ctrl) return;
    shadow_init_input_led_queue();

    int budget = SHADOW_INPUT_LED_MAX_PER_TICK;
    int sent = 0;

    for (int i = 0; i < 128 && sent < budget; i++) {
        if (shadow_input_pending_note_color[i] >= 0) {
            /* Find empty slot in UI MIDI buffer */
            int found = 0;
            for (int slot = 0; slot < HW_MIDI_OUT_SIZE; slot += 4) {
                if (ui_midi[slot] == 0) {
                    ui_midi[slot] = shadow_input_pending_note_cin[i];
                    ui_midi[slot + 1] = shadow_input_pending_note_status[i];
                    ui_midi[slot + 2] = (uint8_t)i;
                    ui_midi[slot + 3] = (uint8_t)shadow_input_pending_note_color[i];
                    ctrl->midi_ready++;
                    found = 1;
                    break;
                }
            }
            if (!found) break;  /* Buffer full, try again next tick */
            shadow_input_pending_note_color[i] = -1;
            sent++;
        }
    }
}

/* ============================================================================
 * JACK Sysex LED Cache
 *
 * RNBO sends LED colors via Ableton sysex: F0 00 21 1D 01 01 3B 10 <idx> <rgb...> F7
 * These arrive as USB-MIDI packets (CIN 0x04 = sysex continue, 0x05-07 = sysex end).
 * We reassemble the sysex stream, detect LED color commands, and cache the raw
 * USB-MIDI packets per LED index. On resume, replay the cached packets.
 * ============================================================================ */

#define JACK_SYSEX_MAX_LEDS 128
#define JACK_SYSEX_PACKETS_PER_LED 6  /* 16 bytes = 6 USB-MIDI packets */
#define JACK_SYSEX_SUBCMD_COUNT 2     /* subcmd 0x00 and 0x10 cached separately */

/* Each cached LED entry: 6 raw USB-MIDI packets (4 bytes each) */
typedef struct {
    uint8_t packets[JACK_SYSEX_PACKETS_PER_LED][4];
    int valid;
} jack_sysex_led_entry_t;

/* Cache indexed by [subcmd_slot][led_index].
 * Slot 0 = subcmd 0x00 (palette/mode), slot 1 = subcmd 0x10 (RGB).
 * Both subcmds are needed for full LED restore — 0x00 sets the mode,
 * 0x10 sets the RGB override. */
static jack_sysex_led_entry_t jack_sysex_led_cache[JACK_SYSEX_SUBCMD_COUNT][JACK_SYSEX_MAX_LEDS];

/* Freeze flag: set on suspend, cleared after restore completes.
 * While frozen, sysex caching is skipped so RNBO's init batch
 * (which sends dim/off values for all LEDs) doesn't overwrite
 * the pre-suspend cache with stale initialization values. */
static int sysex_cache_frozen = 0;

/* Sysex reassembly state */
static uint8_t sysex_buf[32];
static int sysex_buf_len = 0;
static int sysex_active = 0;
/* Raw packet accumulator for the current sysex message */
static uint8_t sysex_raw_packets[8][4];
static int sysex_raw_count = 0;

/* Debug counters for sysex cache */
static int sysex_packets_seen = 0;
static int sysex_starts_seen = 0;
static int sysex_leds_cached = 0;
static int sysex_last_cin = 0;

void led_queue_jack_sysex_packet(uint8_t cin, uint8_t b1, uint8_t b2, uint8_t b3) {
    uint8_t cin_type = cin & 0x0F;
    sysex_packets_seen++;
    sysex_last_cin = cin_type;

    /* CIN 0x04 = sysex start or continue (3 data bytes) */
    if (cin_type == 0x04) {
        if (b1 == 0xF0) {
            /* Sysex start */
            sysex_buf_len = 0;
            sysex_active = 1;
            sysex_raw_count = 0;
            sysex_starts_seen++;
        }
        if (sysex_active && sysex_buf_len + 3 <= (int)sizeof(sysex_buf)) {
            sysex_buf[sysex_buf_len++] = b1;
            sysex_buf[sysex_buf_len++] = b2;
            sysex_buf[sysex_buf_len++] = b3;
        }
        if (sysex_active && sysex_raw_count < 8) {
            sysex_raw_packets[sysex_raw_count][0] = cin;
            sysex_raw_packets[sysex_raw_count][1] = b1;
            sysex_raw_packets[sysex_raw_count][2] = b2;
            sysex_raw_packets[sysex_raw_count][3] = b3;
            sysex_raw_count++;
        }
    }
    /* CIN 0x05 = sysex end (1 byte), 0x06 = sysex end (2 bytes), 0x07 = sysex end (3 bytes) */
    else if (cin_type >= 0x05 && cin_type <= 0x07) {
        int end_bytes = cin_type - 0x04;  /* 1, 2, or 3 */
        if (sysex_active && sysex_buf_len + end_bytes <= (int)sizeof(sysex_buf)) {
            sysex_buf[sysex_buf_len++] = b1;
            if (end_bytes >= 2) sysex_buf[sysex_buf_len++] = b2;
            if (end_bytes >= 3) sysex_buf[sysex_buf_len++] = b3;
        }
        if (sysex_active && sysex_raw_count < 8) {
            sysex_raw_packets[sysex_raw_count][0] = cin;
            sysex_raw_packets[sysex_raw_count][1] = b1;
            sysex_raw_packets[sysex_raw_count][2] = b2;
            sysex_raw_packets[sysex_raw_count][3] = b3;
            sysex_raw_count++;
        }

        /* Check if this is an Ableton LED color sysex:
         * F0 00 21 1D 01 01 3B 10 <idx> <r_lo> <r_hi> <g_lo> <g_hi> <b_lo> <b_hi> F7
         * That's 16 bytes, 6 USB-MIDI packets */
        if (sysex_active && sysex_buf[0] == 0xF0 && sysex_buf_len >= 9 &&
            sysex_buf[1] == 0x00 && sysex_buf[2] == 0x21 &&
            sysex_buf[3] == 0x1D && sysex_buf[4] == 0x01 && sysex_buf[5] == 0x01 &&
            sysex_buf[6] == 0x3B) {
            /* Count Ableton sysex commands (no I/O in SPI path) */
            static int ableton_sysex_seen = 0;
            ableton_sysex_seen++;
            (void)ableton_sysex_seen;
        }
        if (sysex_active && sysex_buf_len >= 16 &&
            sysex_buf[0] == 0xF0 && sysex_buf[1] == 0x00 && sysex_buf[2] == 0x21 &&
            sysex_buf[3] == 0x1D && sysex_buf[4] == 0x01 && sysex_buf[5] == 0x01 &&
            sysex_buf[6] == 0x3B &&
            (sysex_buf[7] == 0x10 || sysex_buf[7] == 0x00) &&
            sysex_raw_count == JACK_SYSEX_PACKETS_PER_LED) {
            uint8_t subcmd = sysex_buf[7];
            uint8_t idx = sysex_buf[8];
            int slot = (subcmd == 0x10) ? 1 : 0;
            if (idx < JACK_SYSEX_MAX_LEDS && !sysex_cache_frozen) {
                for (int p = 0; p < JACK_SYSEX_PACKETS_PER_LED; p++) {
                    for (int b = 0; b < 4; b++) {
                        jack_sysex_led_cache[slot][idx].packets[p][b] = sysex_raw_packets[p][b];
                    }
                }
                jack_sysex_led_cache[slot][idx].valid = 1;
                sysex_leds_cached++;
            }
        }

        sysex_active = 0;
        sysex_buf_len = 0;
        sysex_raw_count = 0;
    }
}

void led_queue_clear_jack_sysex_cache(void) {
    for (int s = 0; s < JACK_SYSEX_SUBCMD_COUNT; s++) {
        for (int i = 0; i < JACK_SYSEX_MAX_LEDS; i++) {
            jack_sysex_led_cache[s][i].valid = 0;
        }
    }
    sysex_active = 0;
    sysex_buf_len = 0;
    sysex_raw_count = 0;
}

int led_queue_jack_sysex_debug_info(int *starts, int *cached, int *last_cin) {
    if (starts) *starts = sysex_starts_seen;
    if (cached) *cached = sysex_leds_cached;
    if (last_cin) *last_cin = sysex_last_cin;
    return sysex_packets_seen;
}

/* Progressive sysex LED restore state.
 * Iterates subcmd slots (0x00 first, then 0x10) × LED indices. */
static int sysex_restore_pending = 0;
static int sysex_restore_subcmd = 0;  /* Current subcmd slot (0 or 1) */
static int sysex_restore_index = 0;   /* Next LED index to restore */
static int sysex_restore_pass = 0;    /* Current pass (0=first, 1=repeat) */
#define SYSEX_RESTORE_PASSES 2        /* Repeat for reliability */

void led_queue_restore_jack_sysex_leds(void) {
    /* Start progressive restore — actual work done in flush function.
     * Send subcmd 0x00 (palette/mode) first, then 0x10 (RGB). */
    sysex_restore_pending = 1;
    sysex_restore_subcmd = 0;
    sysex_restore_index = 0;
    sysex_restore_pass = 0;
}

void led_queue_freeze_jack_sysex_cache(void) {
    sysex_cache_frozen = 1;
}

int led_queue_jack_sysex_restore_pending(void) {
    return sysex_restore_pending;
}

/* Find a contiguous block of `count` empty 4-byte slots starting at or after
 * `from` in midi_out. Returns the byte offset of the block, or -1 if not found. */
static int find_contiguous_empty_block(const uint8_t *midi_out, int from, int count) {
    int need = count * 4;  /* bytes needed */
    for (int s = from; s <= HW_MIDI_OUT_SIZE - need; s += 4) {
        int ok = 1;
        for (int p = 0; p < count; p++) {
            int pos = s + p * 4;
            if (midi_out[pos] || midi_out[pos+1] || midi_out[pos+2] || midi_out[pos+3]) {
                ok = 0;
                s = pos;  /* outer loop will += 4 past this */
                break;
            }
        }
        if (ok) return s;
    }
    return -1;
}

/* Called from shadow_flush_pending_leds to progressively drain sysex restore.
 * Restores 1 LED per call (6 raw packets per sysex command).
 * Iterates both subcmd slots (0x00 then 0x10) for each pass.
 *
 * IMPORTANT: All 6 USB-MIDI packets for a sysex LED command must be
 * contiguous in the buffer, and must not interleave with any other cable-0
 * sysex — the hardware's parser cannot tell two interleaved runs apart.
 *
 * This used to be achieved by CLEARING every cable-0 sysex packet in the
 * buffer first, which is a different thing entirely: it made room by
 * DESTROYING whatever was there. The comment reasoned only about RNBO's live
 * sysex, but Move's own firmware shares that cable — its RGB LED commands AND
 * its 37-family XMOS control messages, which are how the USB-C audio-out
 * source is set. A destroyed 37 pair is silent: Move's screen still shows the
 * new setting and the hardware never changed.
 *
 * So it defers instead. The restore is progressive (one LED per call, retried
 * every frame over several passes), so the cost of waiting for a clear frame is
 * a slower LED restore. The cost of the old behaviour was somebody else's
 * message. Not a trade. */
int led_queue_flush_jack_sysex_restore(int max_leds) {
    if (!sysex_restore_pending) return 0;

    uint8_t *midi_out = host.midi_out_buf;
    if (!midi_out) return 0;

    /* Somebody else's cable-0 sysex is in flight this frame — defer rather than
     * clear it. Returning 0 leaves sysex_restore_pending set, so the next frame
     * tries again; nothing is lost but time. */
    for (int s = 0; s < HW_MIDI_OUT_SIZE; s += 4) {
        uint8_t cin_type = midi_out[s] & 0x0F;
        uint8_t cable = (midi_out[s] >> 4) & 0x0F;
        if (cable == 0 && cin_type >= 0x04 && cin_type <= 0x07)
            return 0;
    }

    int leds_sent = 0;
    int search_from = 0;

    /* Walk (subcmd_slot, led_index) pairs. subcmd 0x00 before 0x10. */
    while (leds_sent < max_leds) {
        /* Advance past invalid entries */
        while (sysex_restore_subcmd < JACK_SYSEX_SUBCMD_COUNT) {
            if (sysex_restore_index >= JACK_SYSEX_MAX_LEDS) {
                sysex_restore_subcmd++;
                sysex_restore_index = 0;
                continue;
            }
            if (jack_sysex_led_cache[sysex_restore_subcmd][sysex_restore_index].valid)
                break;
            sysex_restore_index++;
        }
        if (sysex_restore_subcmd >= JACK_SYSEX_SUBCMD_COUNT)
            break;  /* All entries done for this pass */

        /* Find a contiguous block of 6 empty slots */
        int block = find_contiguous_empty_block(midi_out, search_from,
                                                 JACK_SYSEX_PACKETS_PER_LED);
        if (block < 0) break;  /* No room, try next tick */

        /* Write all 6 packets contiguously */
        jack_sysex_led_entry_t *entry =
            &jack_sysex_led_cache[sysex_restore_subcmd][sysex_restore_index];
        for (int p = 0; p < JACK_SYSEX_PACKETS_PER_LED; p++) {
            int pos = block + p * 4;
            midi_out[pos]   = entry->packets[p][0];
            midi_out[pos+1] = entry->packets[p][1];
            midi_out[pos+2] = entry->packets[p][2];
            midi_out[pos+3] = entry->packets[p][3];
        }
        search_from = block + JACK_SYSEX_PACKETS_PER_LED * 4;

        /* Log all knob LED entries (71-78) with full packet dump,
         * plus first 3 entries of each subcmd for general debugging */
        /* No logging here — this runs in the SPI callback path */

        sysex_restore_index++;
        leds_sent++;
    }

    /* Check if this pass is done (walked both subcmd slots) */
    if (sysex_restore_subcmd >= JACK_SYSEX_SUBCMD_COUNT) {
        sysex_restore_pass++;
        if (sysex_restore_pass < SYSEX_RESTORE_PASSES) {
            sysex_restore_subcmd = 0;
            sysex_restore_index = 0;
            /* No I/O in SPI path */
        } else {
            sysex_restore_pending = 0;
            sysex_cache_frozen = 0;  /* Unfreeze — RNBO's live updates can cache again */
            /* No I/O in SPI path */
        }
    }

    return leds_sent;
}

/* ============================================================================
 * Move firmware Sysex LED Cache
 *
 * Move firmware emits RGB LED colors for the track row, knob LEDs, transport,
 * etc. via the same Ableton sysex format as RNBO (F0 00 21 1D 01 01 3B 10
 * <idx> <rgb> F7). The CC packets (e.g. CC 43 d2=122 = "track 1 selected")
 * are just latch triggers — the actual color comes from the sysex.
 *
 * We cache Move's sysex commands per (subcmd, idx). On overtake entry we
 * freeze the cache. On overtake exit we replay the cached packets so the
 * RGB buffer in XMOS gets restored to what Move firmware had set, not what
 * the tool left behind.
 *
 * This is a parallel cache to the JACK one — same wire format, same cache
 * structure, but separate parser state and instance to avoid interleaving
 * when both sources emit sysex in the same SPI frame.
 * ============================================================================ */

static jack_sysex_led_entry_t move_sysex_led_cache[JACK_SYSEX_SUBCMD_COUNT][JACK_SYSEX_MAX_LEDS];
static int move_sysex_cache_frozen = 0;

/* Sysex reassembly state for Move-firmware-side. */
static uint8_t move_sysex_buf[32];
static int move_sysex_buf_len = 0;
static int move_sysex_active = 0;
static uint8_t move_sysex_raw_packets[8][4];
static int move_sysex_raw_count = 0;

/* Progressive restore state. */
static int move_sysex_restore_pending = 0;
static int move_sysex_restore_subcmd = 0;
static int move_sysex_restore_index = 0;
static int move_sysex_restore_pass = 0;

void led_queue_move_sysex_packet(uint8_t cin, uint8_t b1, uint8_t b2, uint8_t b3) {
    uint8_t cin_type = cin & 0x0F;

    if (cin_type == 0x04) {
        if (b1 == 0xF0) {
            move_sysex_buf_len = 0;
            move_sysex_active = 1;
            move_sysex_raw_count = 0;
        }
        if (move_sysex_active && move_sysex_buf_len + 3 <= (int)sizeof(move_sysex_buf)) {
            move_sysex_buf[move_sysex_buf_len++] = b1;
            move_sysex_buf[move_sysex_buf_len++] = b2;
            move_sysex_buf[move_sysex_buf_len++] = b3;
        }
        if (move_sysex_active && move_sysex_raw_count < 8) {
            move_sysex_raw_packets[move_sysex_raw_count][0] = cin;
            move_sysex_raw_packets[move_sysex_raw_count][1] = b1;
            move_sysex_raw_packets[move_sysex_raw_count][2] = b2;
            move_sysex_raw_packets[move_sysex_raw_count][3] = b3;
            move_sysex_raw_count++;
        }
    }
    else if (cin_type >= 0x05 && cin_type <= 0x07) {
        int end_bytes = cin_type - 0x04;
        if (move_sysex_active && move_sysex_buf_len + end_bytes <= (int)sizeof(move_sysex_buf)) {
            move_sysex_buf[move_sysex_buf_len++] = b1;
            if (end_bytes >= 2) move_sysex_buf[move_sysex_buf_len++] = b2;
            if (end_bytes >= 3) move_sysex_buf[move_sysex_buf_len++] = b3;
        }
        if (move_sysex_active && move_sysex_raw_count < 8) {
            move_sysex_raw_packets[move_sysex_raw_count][0] = cin;
            move_sysex_raw_packets[move_sysex_raw_count][1] = b1;
            move_sysex_raw_packets[move_sysex_raw_count][2] = b2;
            move_sysex_raw_packets[move_sysex_raw_count][3] = b3;
            move_sysex_raw_count++;
        }

        if (move_sysex_active && move_sysex_buf_len >= 16 &&
            move_sysex_buf[0] == 0xF0 && move_sysex_buf[1] == 0x00 &&
            move_sysex_buf[2] == 0x21 && move_sysex_buf[3] == 0x1D &&
            move_sysex_buf[4] == 0x01 && move_sysex_buf[5] == 0x01 &&
            move_sysex_buf[6] == 0x3B &&
            (move_sysex_buf[7] == 0x10 || move_sysex_buf[7] == 0x00) &&
            move_sysex_raw_count == JACK_SYSEX_PACKETS_PER_LED) {
            uint8_t subcmd = move_sysex_buf[7];
            uint8_t idx = move_sysex_buf[8];
            int slot = (subcmd == 0x10) ? 1 : 0;
            if (idx < JACK_SYSEX_MAX_LEDS && !move_sysex_cache_frozen) {
                for (int p = 0; p < JACK_SYSEX_PACKETS_PER_LED; p++) {
                    for (int b = 0; b < 4; b++) {
                        move_sysex_led_cache[slot][idx].packets[p][b] = move_sysex_raw_packets[p][b];
                    }
                }
                move_sysex_led_cache[slot][idx].valid = 1;
            }
        }

        move_sysex_active = 0;
        move_sysex_buf_len = 0;
        move_sysex_raw_count = 0;
    }
}

void led_queue_restore_move_sysex_leds(void) {
    move_sysex_restore_pending = 1;
    move_sysex_restore_subcmd = 0;
    move_sysex_restore_index = 0;
    move_sysex_restore_pass = 0;
}

void led_queue_freeze_move_sysex_cache(void) {
    move_sysex_cache_frozen = 1;
}

static void cancel_move_sysex_restore_and_thaw(void) {
    move_sysex_restore_pending = 0;
    move_sysex_restore_subcmd = 0;
    move_sysex_restore_index = 0;
    move_sysex_restore_pass = 0;
    move_sysex_cache_frozen = 0;
}

int led_queue_move_sysex_restore_pending(void) {
    return move_sysex_restore_pending;
}

/* Same contract as led_queue_flush_jack_sysex_restore above, and it had the
 * same indiscriminate clear — with no comment at all, which is how the second
 * copy outlived the reasoning of the first. Defer, never destroy. */
int led_queue_flush_move_sysex_restore(int max_leds) {
    if (!move_sysex_restore_pending) return 0;

    uint8_t *midi_out = host.midi_out_buf;
    if (!midi_out) return 0;

    for (int s = 0; s < HW_MIDI_OUT_SIZE; s += 4) {
        uint8_t cin_type = midi_out[s] & 0x0F;
        uint8_t cable = (midi_out[s] >> 4) & 0x0F;
        if (cable == 0 && cin_type >= 0x04 && cin_type <= 0x07)
            return 0;
    }

    int leds_sent = 0;
    int search_from = 0;

    while (leds_sent < max_leds) {
        while (move_sysex_restore_subcmd < JACK_SYSEX_SUBCMD_COUNT) {
            if (move_sysex_restore_index >= JACK_SYSEX_MAX_LEDS) {
                move_sysex_restore_subcmd++;
                move_sysex_restore_index = 0;
                continue;
            }
            if (move_sysex_led_cache[move_sysex_restore_subcmd][move_sysex_restore_index].valid)
                break;
            move_sysex_restore_index++;
        }
        if (move_sysex_restore_subcmd >= JACK_SYSEX_SUBCMD_COUNT)
            break;

        int block = find_contiguous_empty_block(midi_out, search_from,
                                                JACK_SYSEX_PACKETS_PER_LED);
        if (block < 0) break;

        jack_sysex_led_entry_t *entry =
            &move_sysex_led_cache[move_sysex_restore_subcmd][move_sysex_restore_index];
        for (int p = 0; p < JACK_SYSEX_PACKETS_PER_LED; p++) {
            int pos = block + p * 4;
            midi_out[pos]   = entry->packets[p][0];
            midi_out[pos+1] = entry->packets[p][1];
            midi_out[pos+2] = entry->packets[p][2];
            midi_out[pos+3] = entry->packets[p][3];
        }
        search_from = block + JACK_SYSEX_PACKETS_PER_LED * 4;

        move_sysex_restore_index++;
        leds_sent++;
    }

    if (move_sysex_restore_subcmd >= JACK_SYSEX_SUBCMD_COUNT) {
        move_sysex_restore_pass++;
        if (move_sysex_restore_pass < SYSEX_RESTORE_PASSES) {
            move_sysex_restore_subcmd = 0;
            move_sysex_restore_index = 0;
        } else {
            move_sysex_restore_pending = 0;
            move_sysex_cache_frozen = 0;
        }
    }

    return leds_sent;
}
