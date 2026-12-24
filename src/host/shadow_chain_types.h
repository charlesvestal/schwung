/* shadow_chain_types.h - Shared chain slot and capture rule types
 * Extracted from schwung_shim.c so multiple modules can use them. */

#ifndef SHADOW_CHAIN_TYPES_H
#define SHADOW_CHAIN_TYPES_H

#include <stdint.h>

/* Capture rules: bitmaps for which notes/CCs a slot captures */
typedef struct shadow_capture_rules_t {
    uint8_t notes[16];   /* bitmap: 128 notes, 16 bytes */
    uint8_t ccs[16];     /* bitmap: 128 CCs, 16 bytes */
} shadow_capture_rules_t;

/* Fade envelope for seamless patch transitions */
typedef struct slot_fade_t {
    float gain;            /* current gain 0.0-1.0 */
    float target;          /* target gain: 0.0 (fading out) or 1.0 (fading in) */
    float step;            /* per-sample gain change (1.0/FADE_SAMPLES) */
    int pending_patch;     /* patch index to load after fade-out (-1 = none) */
    uint8_t pending_clear; /* tear down DSP after fade-out completes */
} slot_fade_t;

/* 50ms fade at 44100Hz */
#define SLOT_FADE_SAMPLES 2205
#define SLOT_FADE_STEP (1.0f / SLOT_FADE_SAMPLES)

/* forward_channel sentinel values */
#define SHADOW_FORWARD_THRU (-2)  /* passthrough: preserve original MIDI channel */
#define SHADOW_FORWARD_AUTO (-1)  /* auto: ask the module, else the receive channel */

typedef struct shadow_chain_slot_t {
    void *instance;
    int channel;
    int patch_index;
    int active;
    float volume;           /* 0.0 to 1.0, user-set level (never modified by mute/solo) */
    float pan;              /* -1 left .. 0 centre .. +1 right: a stereo BALANCE (see shadow_pan_gain) */
    /* A SCENE's override of volume / pan (shadow_scene_bus.c's host scope).
     * Consumed by shadow_effective_volume / shadow_pan_gains only -- never
     * written into the two fields above, so no save can record a morph. */
    float scene_volume;
    float scene_pan;
    uint8_t scene_volume_on;
    uint8_t scene_pan_on;
    /* The GAIN THE MIXER ACTUALLY APPLIES, gliding per frame toward the
     * block's target (shadow_mix_targets / shadow_mix_advance). Volume and pan
     * are read once per 128-frame block, so without this every change -- a
     * scene morph sweeping the fader, a CC stepping 1/127 at a time, an
     * override released, mute -- was a hard gain STEP each block: zipper. */
    float mix_vol, mix_pan_l, mix_pan_r;      /* current */
    float mix_vol_t, mix_pan_l_t, mix_pan_r_t; /* this block's targets */
    uint8_t mix_init;
    uint8_t empty_send[2];  /* Send A/B 0..127 for a slot with NO module (its chain holds them otherwise) */
    int muted;              /* 1 = muted (Mute+Track or Move speakerOn sync) */
    int soloed;             /* 1 = soloed (Shift+Mute+Track or Move solo-cue sync) */
    int feedback_hold;      /* 1 = booted muted as a line-input feedback guard; JS clears once jack state is safe */
    int forward_channel;    /* -2 = passthrough, -1 = auto, 0-15 = forward MIDI to this channel */
    /* What the loaded synth declared as capabilities.default_forward_channel,
     * cached at load: -2 = THRU, 0-15 = channel, -1 = the module said nothing.
     * AUTO consults this before falling back to the receive channel, so "Auto"
     * keeps meaning Auto instead of being silently rewritten to a fixed channel
     * the first time a load path happens to run. Cached, never queried from
     * shadow_chain_remap_channel -- that runs per MIDI event. */
    int default_forward_channel;
    int transpose;          /* semitone offset applied to incoming note-on/off/poly-AT, range -12..+12 */
    /* 1 = some component in this slot declared capabilities.wants_sysex, so
     * cable-2 SysEx fragments are delivered to it. Read from the chain host at
     * load; slots that did not ask see no SysEx at all, which is the behaviour
     * every slot had before. */
    int wants_sysex;
    /* 1 = the loaded sound generator asked to receive physical knob-touch
     * edges directly from the hardware mailbox. This bypasses the UI/param
     * round-trip for performance controls while remaining opt-in. */
    int touch_observe;
    char patch_name[64];
    shadow_capture_rules_t capture;  /* MIDI controls this slot captures when focused */
    slot_fade_t fade;                /* fade envelope for seamless transitions */
} shadow_chain_slot_t;

/*
 * THE ONLY WAY TO TURN A SLOT ON. `active` and the fade are one state: an
 * active slot is mixed through its fade envelope, and the envelope starts at
 * 0 with a target of 0. Setting `active` alone leaves a slot that renders and
 * is multiplied by zero for good -- and under Move->Schwung it takes Move's
 * own track down with it, because that track goes through the slot.
 */
static inline void shadow_slot_activate(shadow_chain_slot_t *s) {
    s->active = 1;
    s->fade.target = 1.0f;
}

/* Turn an EMPTIED slot off, so Move's track takes the passthrough again. */
static inline void shadow_slot_deactivate(shadow_chain_slot_t *s) {
    s->active = 0;
    s->patch_index = -1;
    s->fade.target = 0.0f;
}

#endif /* SHADOW_CHAIN_TYPES_H */
