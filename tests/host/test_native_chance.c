/*
 * Does Move edit note probability itself? (native_chance.h)
 *
 * Move 2.1.5 shipped the Chance UI behind a hidden feature flag; 2.2 removed
 * the flag and shipped it. 2.1.1 stores a probability in every note but has
 * no UI to set one -- so "the note format has probability" is NOT the
 * question, and treating it as one would hide Schwung's percentages on a
 * firmware that offers no replacement.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "native_chance.h"

int main(void)
{
    /* ---- the decision -------------------------------------------------- */
    assert(nc_decide(0, 0, 0) == 0);   /* 2.1.0 / 2.1.1: no Chance UI at all */
    assert(nc_decide(0, 0, 1) == 0);   /* ...and a flag cannot conjure one */
    assert(nc_decide(1, 1, 0) == 0);   /* 2.1.5-2.1.10b1: UI behind the flag, off */
    assert(nc_decide(1, 1, 1) == 1);   /* ...turned on by the user */
    assert(nc_decide(1, 0, 0) == 1);   /* 2.2+: the flag is gone, the UI ships */

    /* ---- FeatureFlags.json -------------------------------------------- */
    const char *K = NC_FLAG_NAME;
    assert(nc_flag_true("{\"enableNoteProbabilityEditing\": true}", K) == 1);
    assert(nc_flag_true("{\n  \"enableAudioLoadMeter\": true,\n  \"enableNoteProbabilityEditing\":true\n}", K) == 1);
    assert(nc_flag_true("{\"enableNoteProbabilityEditing\" :\n\ttrue }", K) == 1);
    assert(nc_flag_true("{\"enableNoteProbabilityEditing\": false}", K) == 0);
    assert(nc_flag_true("{\"enableAudioLoadMeter\": true}", K) == 0);         /* absent */
    assert(nc_flag_true("{\"enableNoteProbabilityEditing\": truex}", K) == 0);
    assert(nc_flag_true("{\"xenableNoteProbabilityEditing\": true}", K) == 0); /* not our key */
    assert(nc_flag_true("{\"enableNoteProbabilityEditingX\": true}", K) == 0);
    assert(nc_flag_true("", K) == 0);
    assert(nc_flag_true(NULL, K) == 0);
    /* the key mentioned as a VALUE is not the key */
    assert(nc_flag_true("{\"note\": \"enableNoteProbabilityEditing\", \"x\": true}", K) == 0);

    /* ---- the constants match what was measured --------------------------
     * Both halves of the flag's stored hash, as they sit in MoveOriginal
     * (present once each in 2.1.5b1, 2.1.5 and 2.1.10b1; absent in 2.2). */
    assert(sizeof NC_GATE_HALF1 == 16 && sizeof NC_GATE_HALF2 == 16);
    assert(NC_GATE_HALF1[0] == 0x8c && NC_GATE_HALF1[15] == 0x0f);
    assert(NC_GATE_HALF2[0] == 0x55 && NC_GATE_HALF2[15] == 0x3c);
    assert(strstr(NC_UI_SOURCE, "NoteEditingProbabilityView.cpp") != NULL);

    printf("test_native_chance: PASS\n");
    return 0;
}
