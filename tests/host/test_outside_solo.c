/* A solo on Move track 5-8 silences the slots, as Move's own solo silences
 * every track that is not soloed -- and changes nothing that is saved.
 *
 * shadow_chain_mgmt.c is INCLUDED (no seam), the way test_slot_clip_phase.c
 * does it; the fakes below are that file's. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* The boot path reads <sets>/<uuid>/<name>/Song.abl: point it at a temp dir. */
static char g_sets_dir[256];
#define SAMPLER_SETS_DIR g_sets_dir

#include "shadow_chain_mgmt.c"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ------------------------------------------------------------------ fakes */
int move_model_get(move_model_t *out) { memset(out, 0, sizeof *out); return 0; }
double shadow_transport_beat_position(void) { return -1.0; }
int move_model_sync_active(void) { return 0; }
void shadow_set_pages_ack_aligned(uint32_t gen) { (void)gen; }
uint32_t shadow_set_pages_published_gen(void) { return 0; }
const clip_state_t *clip_state_current(void) { return NULL; }
int shadow_transport_pulses = 0;
char sampler_current_set_name[128];
char sampler_current_set_uuid[64];
_Atomic int schwung_trace_on = 0;
uint32_t schwung_trace_intern(const char *name) { (void)name; return 0; }
uint64_t schwung_trace_now_ns(void) { return 0; }
void schwung_trace_span_explicit(uint32_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{ (void)a; (void)b; (void)c; (void)d; (void)e; }
int set_page_current = 0;
int set_page_read_persisted(void) { return 0; }
void shadow_batch_migrate_sets(void) {}
int shadow_load_config_from_dir(const char *dir) { (void)dir; return 0; }
void shadow_save_state(void) {}
static int n_save_req;
void shadow_request_save_state(void) { n_save_req++; }
int shadow_chain_midi_inject(const uint8_t *msg, int len) { (void)msg; (void)len; return 0; }
void unified_log(const char *source, int level, const char *fmt, ...)
{ (void)source; (void)level; (void)fmt; }

/* Song.abl track JSON, for a set with 8 tracks. */
#define TRK(on, solo) "{\"name\": \"\", \"devices\": [], \"mixer\": {\"pan\": 0.0, " \
    "\"solo-cue\": " solo ", \"speakerOn\": " on ", \"volume\": 0.0, \"sends\": []}}"
#define ON_ TRK("true", "false")

static void write_song(const char *json)
{
    char path[512];
    snprintf(path, sizeof path, "%s/u1", g_sets_dir);  mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/u1/S", g_sets_dir); mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/u1/S/Song.abl", g_sets_dir);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("FAIL: cannot write %s\n", path); fails++; return; }
    fputs(json, f);
    fclose(f);
}

static void reset_slots(void)
{
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        shadow_chain_slots[i].muted = 0;
        shadow_chain_slots[i].soloed = 0;
    }
    shadow_solo_count = 0;
    shadow_song_outside_solo = 0;
}

/* Boot and set-change reads of Song.abl on sets with 4 and 8 tracks. */
static void test_song_paths(void)
{
    snprintf(g_sets_dir, sizeof g_sets_dir, "/tmp/test_outside_solo.XXXXXX");
    if (!mkdtemp(g_sets_dir)) { printf("FAIL: mkdtemp\n"); fails++; return; }

    /* 8 tracks: track 2 muted, track 3 soloed, track 5 soloed. */
    reset_slots();
    write_song("{\"tracks\": [" ON_ "," TRK("false", "false") "," TRK("true", "true") "," ON_ ","
               TRK("true", "true") "," ON_ "," ON_ "," ON_ "]}");
    CHECK(shadow_sync_mix_from_song("u1", "S") == 1);
    CHECK(shadow_chain_slots[1].muted == 1 && shadow_chain_slots[2].soloed == 1);
    CHECK(!shadow_chain_slots[0].muted && !shadow_chain_slots[3].muted && !shadow_chain_slots[0].soloed);
    CHECK(shadow_solo_count == 1);
    CHECK(shadow_song_outside_solo == 1);

    /* 8 tracks, a track 8 mute only: no outside solo. */
    reset_slots();
    shadow_song_outside_solo = 1;
    write_song("{\"tracks\": [" ON_ "," ON_ "," ON_ "," ON_ "," ON_ "," ON_ "," ON_ ","
               TRK("false", "false") "]}");
    CHECK(shadow_sync_mix_from_song("u1", "S") == 1);
    CHECK(shadow_song_outside_solo == 0);
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
        CHECK(!shadow_chain_slots[i].muted && !shadow_chain_slots[i].soloed);

    /* 4 tracks: unchanged, and never an outside solo. */
    reset_slots();
    shadow_song_outside_solo = 1;
    write_song("{\"tracks\": [" TRK("false", "false") "," ON_ "," ON_ "," TRK("true", "true") "]}");
    CHECK(shadow_sync_mix_from_song("u1", "S") == 1);
    CHECK(shadow_chain_slots[0].muted == 1 && shadow_chain_slots[3].soloed == 1);
    CHECK(shadow_song_outside_solo == 0);

    /* Three tracks is not a whole answer: slots keep their state. */
    reset_slots();
    shadow_chain_slots[0].muted = 1;
    write_song("{\"tracks\": [" ON_ "," ON_ "," ON_ "]}");
    CHECK(shadow_sync_mix_from_song("u1", "S") == 0);
    CHECK(shadow_chain_slots[0].muted == 1);

    /* The set-change path: the UI sends the flag as its own key. */
    reset_slots();
    CHECK(shadow_handle_slot_param_set(0, "slot:move_outside_solo", "1") == 1);
    CHECK(shadow_song_outside_solo == 1);
    CHECK(shadow_handle_slot_param_set(0, "slot:move_outside_solo", "0") == 1);
    CHECK(shadow_song_outside_solo == 0);
    reset_slots();

    char cmd[320];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_sets_dir);
    if (system(cmd) != 0) printf("warning: could not remove %s\n", g_sets_dir);
}

int main(void)
{
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        memset(&shadow_chain_slots[i], 0, sizeof shadow_chain_slots[i]);
        shadow_chain_slots[i].volume = 0.8f;
    }
    shadow_solo_count = 0;
    shadow_outside_solo = 0;
    n_save_req = 0;

    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) CHECK(shadow_effective_volume(i) == 0.8f);

    /* Track 6 soloed in Move: every slot goes quiet... */
    shadow_apply_outside_solo(1);
    CHECK(shadow_outside_solo == 1);
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) CHECK(shadow_effective_volume(i) == 0.0f);
    /* ...without touching any slot's own flags, and without a save. */
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++)
        CHECK(!shadow_chain_slots[i].soloed && !shadow_chain_slots[i].muted);
    CHECK(shadow_solo_count == 0);
    CHECK(n_save_req == 0);

    /* A slot track soloed too (Move allows several): that slot plays. */
    shadow_chain_slots[2].soloed = 1; shadow_solo_count = 1;
    CHECK(shadow_effective_volume(2) == 0.8f && shadow_effective_volume(0) == 0.0f);
    shadow_chain_slots[2].soloed = 0; shadow_solo_count = 0;

    /* Un-solo restores; muted slots stay muted. */
    shadow_chain_slots[1].muted = 1;
    shadow_apply_outside_solo(0);
    CHECK(shadow_outside_solo == 0);
    CHECK(shadow_effective_volume(0) == 0.8f && shadow_effective_volume(1) == 0.0f);
    CHECK(n_save_req == 0);

    /* Idempotent: repeating a state is not a change. */
    uint32_t seq = mix_log_seq;
    shadow_apply_outside_solo(0);
    CHECK(mix_log_seq == seq);
    shadow_apply_outside_solo(5);       /* any non-zero is on */
    CHECK(shadow_outside_solo == 1 && mix_log_seq == seq + 1);
    shadow_apply_outside_solo(0);

    test_song_paths();

    if (fails) { printf("test_outside_solo: %d FAILED\n", fails); return 1; }
    printf("test_outside_solo: PASS\n");
    return 0;
}
