/*
 * Does Move edit note probability itself?
 *
 * Move 2.2 ships a per-note Chance (hold a step, click the wheel, Chance), and
 * a note it rolls out never reaches a Schwung slot. When that is available,
 * Schwung's step menu stops offering percentages of its own -- they would be
 * a second, compounding roll -- and keeps the A:B conditions Move has no
 * equivalent of (step_chance.h, sc_step).
 *
 * Three facts decide it, all read on the model thread at boot:
 *
 *   1. The Chance UI's code is in MoveOriginal (NC_UI_SOURCE): 2.1.5 onward.
 *      2.1.1 stores a probability in every note but has NO UI to set one, so
 *      the note format (hasProbability()) is the wrong question.
 *   2. The hidden feature flag that gated that UI is still compiled in: its
 *      salted name hash, NC_GATE_HALF1/2, is in 2.1.5-2.1.10b1 and gone in
 *      2.2, removed when the feature shipped. Its name, recovered from the
 *      hash, is "enableNoteProbabilityEditing".
 *   3. With the flag compiled in, whether the user turned it on in
 *      /data/UserData/settings/FeatureFlags.json -- which also turns Move's
 *      Chance on early on 2.1.5-2.1.10b1.
 *
 * Measured 2026-12-01 against the archived 2.1.5b1, 2.1.5, 2.1.10b1 and
 * 2.2.0b1 binaries. Pure, so tests/host can run it.
 */
#ifndef NATIVE_CHANCE_H
#define NATIVE_CHANCE_H

#include <string.h>

#define NC_UI_SOURCE   "products/move/MoveLib/src/NoteEditingProbabilityView.cpp"
#define NC_FLAG_NAME   "enableNoteProbabilityEditing"
#define NC_FLAGS_PATH  "/data/UserData/settings/FeatureFlags.json"

/* The flag's stored hash, as its two halves sit in MoveOriginal. The
 * compiler pools them separately, so each is searched for on its own. */
static const unsigned char NC_GATE_HALF1[16] = {
    0x8c, 0x6f, 0xe2, 0xd6, 0xe8, 0x92, 0x2e, 0x42, 0x30, 0x78, 0xd4, 0xd4, 0x6f, 0x46, 0x5a, 0x0f };
static const unsigned char NC_GATE_HALF2[16] = {
    0x55, 0x0e, 0x2e, 0xc2, 0x6c, 0x8b, 0x2f, 0x3d, 0xca, 0xf3, 0xb0, 0x28, 0xa6, 0x78, 0xfe, 0x3c };

/* has_ui: fact 1. gate_present: fact 2. flag_on: fact 3. */
static inline int nc_decide(int has_ui, int gate_present, int flag_on)
{
    return has_ui && (!gate_present || flag_on);
}

/* Is `"key": true` in this JSON text? Tolerant of whitespace; the key must be
 * a whole key (a quoted string followed by a colon), never a value. */
static inline int nc_flag_true(const char *json, const char *key)
{
    if (!json || !key) return 0;
    const size_t kl = strlen(key);
    for (const char *p = json; (p = strchr(p, '"')) != NULL; ) {
        const char *k = p + 1;
        if (strncmp(k, key, kl) == 0 && k[kl] == '"') {
            const char *q = k + kl + 1;
            while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
                if (strncmp(q, "true", 4) == 0) {
                    const char c = q[4];
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_'))
                        return 1;
                }
            }
        }
        /* Skip to the end of this string, so a value is never read as a key. */
        const char *e = strchr(k, '"');
        if (!e) return 0;
        p = e + 1;
    }
    return 0;
}

#endif /* NATIVE_CHANCE_H */
