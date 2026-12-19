/*
 * Send-bus audio FX receive MIDI (#680).
 *
 * The two global sends are hosted like Master FX, and each send position
 * resolves `move_audio_fx_on_midi` through the same loader, but the one MIDI
 * chokepoint -- shadow_master_fx_forward_midi -- walked Master FX only. A
 * ducker on a reverb return never heard its trigger; moved to Master FX, it
 * did.
 *
 * This drives the REAL shadow_master_fx_forward_midi. shadow_chain_mgmt.c is
 * INCLUDED, the way test_slot_clip_phase.c does it: 5000 lines with
 * file-static state and no seam.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "shadow_chain_mgmt.c"

static int failures = 0;
static int checks = 0;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("FAIL: "); printf(__VA_ARGS__); \
                   printf("\n      (%s:%d: %s)\n", __FILE__, __LINE__, #cond); } \
} while (0)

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
void shadow_request_save_state(void) {}
int shadow_chain_midi_inject(const uint8_t *msg, int len) { (void)msg; (void)len; return 0; }
void unified_log(const char *source, int level, const char *fmt, ...)
{ (void)source; (void)level; (void)fmt; }

/* ---------------------------------------------------------- recording FX */
/* Each fake instance is a tag naming where it sits; on_midi records who heard
 * what. The instance pointer is all the dispatch passes back, so it is what
 * identifies the receiver. */
typedef struct { int bus; int pos; } tag_t;   /* bus -1 = Master FX */
typedef struct { tag_t who; uint8_t status; uint8_t d1; int source; } heard_t;
static heard_t heard[64];
static int n_heard;

static void rec_on_midi(void *instance, const uint8_t *msg, int len, int source)
{
    if (n_heard >= 64 || len < 2) return;
    const tag_t *t = (const tag_t *)instance;
    heard[n_heard++] = (heard_t){ *t, msg[0], msg[1], source };
}

static int heard_by(int bus, int pos)
{
    int n = 0;
    for (int i = 0; i < n_heard; i++)
        if (heard[i].who.bus == bus && heard[i].who.pos == pos) n++;
    return n;
}

static tag_t mfx_tags[MASTER_FX_SLOTS];
static tag_t send_tags[SEND_BUSES][SEND_FX_SLOTS];

static void reset_world(void)
{
    memset(shadow_master_fx_slots, 0, sizeof shadow_master_fx_slots);
    for (int sb = 0; sb < SEND_BUSES; sb++)
        for (int i = 0; i < SEND_FX_SLOTS; i++) {
            shadow_send_fx_slots[sb][i].on_midi = NULL;
            shadow_send_fx_slots[sb][i].instance = NULL;
        }
    master_fx_midi_channel = FX_MIDI_CHANNEL_ALL;
    n_heard = 0;
}

static void load_mfx(int pos)
{
    mfx_tags[pos] = (tag_t){ -1, pos };
    shadow_master_fx_slots[pos].instance = &mfx_tags[pos];
    shadow_master_fx_slots[pos].on_midi = rec_on_midi;
}

static void load_send(int sb, int pos)
{
    send_tags[sb][pos] = (tag_t){ sb, pos };
    shadow_send_fx_slots[sb][pos].instance = &send_tags[sb][pos];
    shadow_send_fx_slots[sb][pos].on_midi = rec_on_midi;
}

static void send_msg(uint8_t s, uint8_t d1, uint8_t d2, int source)
{
    const uint8_t m[3] = { s, d1, d2 };
    shadow_master_fx_forward_midi(m, 3, source);
}

int main(void)
{
    /* 1. The bug: a ducker on Send A, Master FX empty. */
    reset_world();
    load_send(0, 1);
    send_msg(0x90, 36, 100, MOVE_MIDI_SOURCE_EXTERNAL);
    CHECK(heard_by(0, 1) == 1, "Send A pos 2 heard %d notes, want 1", heard_by(0, 1));
    CHECK(n_heard == 1 && heard[0].status == 0x90 && heard[0].d1 == 36 &&
          heard[0].source == MOVE_MIDI_SOURCE_EXTERNAL,
          "Send A did not receive the message and source unchanged");

    /* 2. Send B, and a position that is not 0. */
    reset_world();
    load_send(1, SEND_FX_SLOTS - 1);
    send_msg(0x80, 36, 0, MOVE_MIDI_SOURCE_INTERNAL);
    CHECK(heard_by(1, SEND_FX_SLOTS - 1) == 1, "Send B's last position heard %d, want 1",
          heard_by(1, SEND_FX_SLOTS - 1));

    /* 3. Master FX and both sends all hear one event, once each. */
    reset_world();
    load_mfx(0);
    load_send(0, 0);
    load_send(1, 3);
    send_msg(0x99, 36, 100, MOVE_MIDI_SOURCE_EXTERNAL);
    CHECK(n_heard == 3, "one event reached %d receivers, want 3", n_heard);
    CHECK(heard_by(-1, 0) == 1 && heard_by(0, 0) == 1 && heard_by(1, 3) == 1,
          "each of MFX 1, Send A 1, Send B 4 hears it exactly once");

    /* 4. A position with on_midi but no instance (mid-load, or unloaded) is
     *    skipped, the same guard Master FX has. */
    reset_world();
    shadow_send_fx_slots[0][2].on_midi = rec_on_midi;
    shadow_send_fx_slots[0][2].instance = NULL;
    send_msg(0x90, 36, 100, MOVE_MIDI_SOURCE_EXTERNAL);
    CHECK(n_heard == 0, "a send position with no instance was called");

    /* 5. The sends sit behind the MASTER listen channel. */
    reset_world();
    load_send(0, 0);
    master_fx_midi_channel = 9;                         /* MIDI ch 10 */
    send_msg(0x90, 36, 100, MOVE_MIDI_SOURCE_EXTERNAL);  /* ch 1: dropped */
    CHECK(n_heard == 0, "a ch-1 note reached a send while MFX listens on ch 10");
    send_msg(0x99, 36, 100, MOVE_MIDI_SOURCE_EXTERNAL);  /* ch 10: passes */
    CHECK(heard_by(0, 0) == 1, "a ch-10 note did not reach the send on ch 10");
    send_msg(0xF8, 0, 0, MOVE_MIDI_SOURCE_EXTERNAL);     /* clock: no channel */
    CHECK(heard_by(0, 0) == 2, "MIDI clock was filtered from a send");

    /* 6. An empty device calls nothing. */
    reset_world();
    send_msg(0x90, 36, 100, MOVE_MIDI_SOURCE_EXTERNAL);
    CHECK(n_heard == 0, "an empty device dispatched %d calls", n_heard);

    if (failures) {
        printf("%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("PASS: %d checks -- send-bus FX receive MIDI behind the master listen channel\n", checks);
    return 0;
}
