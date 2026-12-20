/*
 * Issue #711: a key past MAX_CHAIN_PARAMS must not re-parse chain_params on
 * every metadata miss.
 *
 * find_param_by_key() falls back to chain_mod_refresh_target_param_cache() on
 * a miss: ask the module for chain_params again and re-parse it, in case the
 * module's parameters changed at runtime. For a key that is not in the table
 * -- declared past the 256-entry cap, or not declared at all -- the re-parse
 * can never find it, so it ran again every MOD_PARAM_CACHE_REFRESH_MS for as
 * long as a lane kept setting that key. On the Move that is ~23 ms on the SPI
 * callback for a 309-key, 72 KB chain_params (param-slow: synth:mac1).
 *
 * This runs the real chain_mod.c / chain_params.c against a fake synth that
 * declares 309 keys, and proves:
 *   1. the first miss refreshes the table (the dynamic-params path is kept);
 *   2. later misses for an over-cap or unknown key do NOT re-parse while the
 *      module's chain_params text is unchanged;
 *   3. when the module's chain_params does change, the next miss re-parses and
 *      finds the new key;
 *   4. the same holds for an audio FX position.
 *
 * "Re-parsed" is observed directly: the test overwrites a cached entry's name
 * between lookups, and a re-parse writes it back.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "chain_internal.h"

/* ------------------------------------------------------------------ stubs */
void chain_log(const char *msg) { (void)msg; }
void parse_debug_log(const char *msg) { (void)msg; }
void v2_chain_log(chain_instance_t *inst, const char *msg) { (void)inst; (void)msg; }
void v2_synth_panic(chain_instance_t *inst) { (void)inst; }
int v2_load_synth(chain_instance_t *inst, const char *m) { (void)inst; (void)m; return 0; }
void v2_unload_synth(chain_instance_t *inst) { (void)inst; }
int v2_load_audio_fx(chain_instance_t *inst, const char *m) { (void)inst; (void)m; return 0; }
void v2_unload_all_audio_fx(chain_instance_t *inst) { inst->fx_count = 0; }
int v2_load_midi_fx(chain_instance_t *inst, const char *m) { (void)inst; (void)m; return 0; }
void v2_unload_all_midi_fx(chain_instance_t *inst) { inst->midi_fx_count = 0; }

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("  FAIL "); printf(__VA_ARGS__); \
    printf("\n"); fails++; } else { printf("  ok   " __VA_ARGS__); printf("\n"); } } while (0)

/* ------------------------------------------------- fake module (309 keys) */
#define DECLARED 309
static char *fake_json;          /* the module's chain_params answer */
static int chain_params_reads;   /* get_param("chain_params") calls */

static void build_json(const char *extra_first_key) {
    size_t cap = 256 * 1024, n = 0;
    free(fake_json);
    fake_json = malloc(cap);
    n += (size_t)snprintf(fake_json + n, cap - n, "[");
    int first = 1;
    if (extra_first_key) {
        n += (size_t)snprintf(fake_json + n, cap - n,
            "{\"key\":\"%s\",\"name\":\"%s\",\"type\":\"float\",\"min\":0,\"max\":1,\"default\":0.5,\"step\":0.01}",
            extra_first_key, extra_first_key);
        first = 0;
    }
    for (int i = 0; i < DECLARED; i++) {
        n += (size_t)snprintf(fake_json + n, cap - n,
            "%s{\"key\":\"p%d\",\"name\":\"Param %d\",\"type\":\"float\",\"min\":0,\"max\":1,\"default\":0.5,\"step\":0.01,\"unit\":\"%%\"}",
            first ? "" : ",", i, i);
        first = 0;
    }
    snprintf(fake_json + n, cap - n, "]");
}

static int fake_get_param(void *inst, const char *key, char *buf, int len) {
    (void)inst;
    if (strcmp(key, "chain_params") == 0) {
        chain_params_reads++;
        return snprintf(buf, (size_t)len, "%s", fake_json);
    }
    return -1;
}
static void fake_set_param(void *inst, const char *key, const char *val) {
    (void)inst; (void)key; (void)val;
}
static plugin_api_v2_t fake_api = {
    .api_version = 2,
    .set_param = fake_set_param,
    .get_param = fake_get_param,
};
static audio_fx_api_v2_t fake_fx_api = {
    .api_version = 2,
    .set_param = fake_set_param,
    .get_param = fake_get_param,
};

/* ----------------------------------------------------------------- helpers */
static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* Let the 250 ms refresh throttle expire so the next miss may refresh. */
static void past_throttle(void) { usleep((MOD_PARAM_CACHE_REFRESH_MS + 30) * 1000); }

#define POISON "~poisoned~"

/* One miss after the throttle. Returns 1 if it re-parsed the table. */
static int miss_reparses(chain_instance_t *inst, const char *target,
                         chain_param_info_t *table, const char *key,
                         chain_param_info_t **hit, double *took_us) {
    past_throttle();
    snprintf(table[0].name, sizeof(table[0].name), "%s", POISON);
    double t0 = now_us();
    *hit = find_param_by_key(inst, target, key);
    *took_us = now_us() - t0;
    return strcmp(table[0].name, POISON) != 0;
}

static void run(chain_instance_t *inst, const char *target,
                chain_param_info_t *table, int *count) {
    chain_param_info_t *hit;
    double us;
    int reads;

    build_json(NULL);
    printf("%s: module declares %d keys, %zu bytes of chain_params\n",
           target, DECLARED, strlen(fake_json));

    /* 1. First miss: the table is empty (as if module.json had none), so the
     *    refresh must run once and fill it to the cap. */
    reads = chain_params_reads;
    hit = find_param_by_key(inst, target, "p300");
    CHECK(chain_params_reads == reads + 1, "%s: first miss asks the module for chain_params", target);
    CHECK(*count == MAX_CHAIN_PARAMS, "%s: table filled to the cap (%d)", target, *count);
    CHECK(hit == NULL, "%s: p300 (past the cap) is still not found", target);
    CHECK(find_param_by_key(inst, target, "p10") != NULL, "%s: p10 (inside the cap) is found", target);

    /* 2. Later misses for the over-cap key, and for an undeclared key, must
     *    not re-parse while the module's answer is the same. */
    const char *keys[] = { "p300", "p308", "xmac1", "p300" };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        reads = chain_params_reads;
        int reparsed = miss_reparses(inst, target, table, keys[k], &hit, &us);
        CHECK(chain_params_reads == reads + 1,
              "%s: miss on %s past the throttle still asks the module", target, keys[k]);
        CHECK(!reparsed, "%s: miss on %s does not re-parse unchanged chain_params (%.0f us)",
              target, keys[k], us);
        CHECK(hit == NULL, "%s: %s still not found", target, keys[k]);
        snprintf(table[0].name, sizeof(table[0].name), "Param 0");
    }

    /* 3. The module's chain_params changes (a key now declared first). The
     *    next miss must re-parse and find it. */
    build_json("newkey");
    int reparsed = miss_reparses(inst, target, table, "newkey", &hit, &us);
    CHECK(reparsed, "%s: changed chain_params IS re-parsed (%.0f us)", target, us);
    CHECK(hit != NULL && strcmp(hit->key, "newkey") == 0,
          "%s: a key the module added at runtime is found", target);

    /* ...and once it has been taken in, it is not re-parsed again. */
    reparsed = miss_reparses(inst, target, table, "p300", &hit, &us);
    CHECK(!reparsed, "%s: and not re-parsed again while it stays the same", target);
}

int main(void) {
    chain_instance_t *inst = calloc(1, sizeof(*inst));
    if (!inst) return 2;

    inst->synth_plugin_v2 = &fake_api;
    inst->synth_instance = (void *)0x1;
    inst->synth_param_count = 0;
    run(inst, "synth", inst->synth_params, &inst->synth_param_count);

    inst->fx_params[0] = calloc(MAX_CHAIN_PARAMS, sizeof(chain_param_info_t));
    inst->fx_is_v2[0] = 1;
    inst->fx_plugins_v2[0] = &fake_fx_api;
    inst->fx_instances[0] = (void *)0x2;
    inst->fx_count = 1;
    inst->fx_param_counts[0] = 0;
    run(inst, "fx1", inst->fx_params[0], &inst->fx_param_counts[0]);

    if (fails) {
        printf("FAILURES: %d\n", fails);
        return 1;
    }
    printf("PASS: an over-cap or unknown key does not re-parse unchanged chain_params\n");
    return 0;
}
