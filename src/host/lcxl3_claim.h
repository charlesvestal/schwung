#ifndef LCXL3_CLAIM_H
#define LCXL3_CLAIM_H

/*
 * What a Novation Launch Control XL 3 in DAW mode owns on the wire, and on
 * which USB-MIDI cables it may arrive.
 *
 * Same contract as e16_claim.h: the shim publishes a claimed message to the
 * shadow UI and swallows it from Move, and everything else on the port falls
 * through untouched. Header-only and pure so tests/host can run it.
 * src/shared/lcxl3_protocol.mjs claims() is the same predicate in JS;
 * tests/host/test_lcxl3_claim.sh compares them over every input.
 *
 * The messages (Novation's programmer's reference, v1.0):
 *   ch 16  faders CC 5-12, encoders CC 13-36 (absolute) / 77-100 (relative)
 *   ch 1   buttons
 *   ch 7   mode report, Shift, and confirmations of the settings we send
 *   9F/8F  notes 11-12: the echo of "enter DAW mode"
 */

/* shadow_control_t.external_surface: which device's map is claimed. */
#define SURFACE_CLAIM_NONE  0
#define SURFACE_CLAIM_E16   1   /* E16 and EC4: e16_claim.h */
#define SURFACE_CLAIM_LCXL3 2

static inline int lcxl3_claims_msg(int surface_active, int status, int d1) {
    if (!surface_active) return 0;
    switch (status) {
    case 0xBF: return (d1 >= 5 && d1 <= 36) || (d1 >= 77 && d1 <= 100);
    case 0xB0: return (d1 >= 37 && d1 <= 52) || d1 == 65 || d1 == 66 ||
                      (d1 >= 102 && d1 <= 104) || d1 == 106 || d1 == 107 ||
                      d1 == 116 || d1 == 118;
    case 0xB6: return d1 == 30 || d1 == 31 || d1 == 63 || (d1 >= 69 && d1 <= 73);
    case 0x9F:
    case 0x8F: return d1 == 11 || d1 == 12;
    default:   return 0;
    }
}

/*
 * Cable 2 is Move's external port and every other surface's only cable. The
 * LCXL3 has several USB-MIDI ports and DAW mode is on the SECOND, which may
 * reach the mailbox as the next cable along. On the one device tried it came in
 * on cable 2; cable 3 is taken too in case another differs.
 * Never cable 0 (Move's own controls), 14 or 15 (system, SPI protocol).
 */
static inline int surface_cable_ok(int claim, int cable) {
    if (claim == SURFACE_CLAIM_NONE) return 0;
    return cable == 2 || (claim == SURFACE_CLAIM_LCXL3 && cable == 3);
}

#endif /* LCXL3_CLAIM_H */
