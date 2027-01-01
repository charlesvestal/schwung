/* pad_layout_shim.h -- where pad_layout.h meets Move: when a layout applies,
 * Move's incoming pads, and Move's outgoing pad lights. */
#ifndef PAD_LAYOUT_SHIM_H
#define PAD_LAYOUT_SHIM_H

#include <stdint.h>
#include "shadow_constants.h"

/* Model thread: does the selected track hold a Drum Rack? 1, 0, -1 unknown. */
void pad_layout_set_drum_track(int is_drum_rack);

/* SPI callback, on the RAW mailbox before anything swallows an event. */
void pad_layout_scan_raw(const uint8_t *hw_midi_in, int bytes);

/* SPI callback, on Move's mailbox straight after its compaction. */
void pad_layout_rewrite_in(const shadow_control_t *ctrl, uint8_t *midi_in, int bytes);

/* The Move pad a finger plays, for modules that watch the pads to learn which
 * sound was struck (pad_observe). A silent pad answers itself. Call before
 * this frame's rewrite. */
uint8_t pad_layout_observed(const shadow_control_t *ctrl, uint8_t note, int press);

/* SPI callback, on Move's outgoing lights after they have been cached and
 * before Schwung adds its own. `taken` = a Schwung screen owns the pads. */
void pad_layout_leds_out(const shadow_control_t *ctrl, uint8_t *midi_out, int bytes, int taken);

/* SPI callback, on the finished frame: someone else may have written a pad --
 * a screen that closed and put Move's own picture back. It is repainted. */
void pad_layout_leds_final(const uint8_t *midi_out, int bytes);

/* Unit tests only: back to the state at boot. */
void pad_layout_reset(void);

#endif /* PAD_LAYOUT_SHIM_H */
