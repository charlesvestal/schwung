/* shadow_set_pages.c - Set page switching and per-set state management
 * Extracted from schwung_shim.c for maintainability. */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/xattr.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <pwd.h>
#include <grp.h>

#include "shadow_set_pages.h"
#include "child_signals.h"
#include "shadow_sampler.h"  /* for SAMPLER_SETS_DIR, sampler_read_set_tempo */
#include "shadow_chain_mgmt.h"  /* for MASTER_FX_SLOTS */
#include "move_model_sync.h"   /* the set-load edge and document generation */

/* ============================================================================
 * Globals
 * ============================================================================ */

int set_page_current = 0;            /* 0-7 */
int set_page_overlay_active = 0;
int set_page_overlay_timeout = 0;    /* Frames remaining for toast */
int set_page_loading = 0;            /* 1 = pre-restart "Loading...", 0 = post-boot */
volatile int set_page_change_in_flight = 0;  /* Guard against double-press */

/* Set tracking globals */
float sampler_set_tempo = 0.0f;              /* 0 = not yet detected */
char sampler_current_set_name[128] = "";      /* current set name */
char sampler_current_set_uuid[64] = "";       /* UUID from Sets/<UUID>/<Name>/ path */
int sampler_last_song_index = -1;             /* last seen currentSongIndex */
int sampler_pending_song_index = -1;          /* unresolved currentSongIndex without UUID dir yet */
uint32_t sampler_pending_set_seq = 0;         /* synthetic pending-set UUID sequence */

/* Xattr names to preserve when stashing/restoring set UUID dirs */
static const char *set_page_xattr_names[] = {
    "user.song-index",
    "user.song-color",
    "user.last-modified-time",
    "user.was-externally-modified",
    "user.local-cloud-state",
    NULL
};

/* ============================================================================
 * Host callbacks (set during init)
 * ============================================================================ */

static set_pages_host_t host;

static const char *sp_root = "/data/UserData";

/* Test hook: run the swap against a scratch tree. */
void set_pages_set_root_for_test(const char *root) { sp_root = root; }

static void sp_path(char *out, size_t n, const char *rel)
{
    snprintf(out, n, "%s/%s", sp_root, rel);
}


/* The page swap runs from the shim's constructor, before set_pages_init has
 * given us a logger. Lines logged then are held here and flushed on init. */
static char sp_early_log[2048];

static void sp_log(const char *msg)
{
    if (host.log) {
        host.log(msg);
        return;
    }
    size_t used = strlen(sp_early_log);
    if (used + strlen(msg) + 2 < sizeof(sp_early_log)) {
        strcat(sp_early_log, msg);
        strcat(sp_early_log, "\n");
    }
}

void set_pages_init(const set_pages_host_t *h) {
    host = *h;
    if (sp_early_log[0] && host.log) {
        char *line = sp_early_log;
        char *nl;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = '\0';
            if (*line) host.log(line);
            line = nl + 1;
        }
        sp_early_log[0] = '\0';
    }
}

/* ============================================================================
 * Utility functions
 * ============================================================================ */

/* Fix file ownership after writing as root */
/* A direct chown, not a forked `chown`: the page swap runs from the shim's
 * constructor, before host.run_command exists. */
static void chown_to_ableton(const char *path) {
    struct passwd *pw = getpwnam("ableton");
    struct group *gr = getgrnam("users");
    if (!pw) return;
    if (chown(path, pw->pw_uid, gr ? gr->gr_gid : pw->pw_gid) != 0) {
        /* not root (tests) or path gone: ownership is best effort */
    }
}

/* Ensure a directory exists, creating it if needed (like mkdir -p) */
/* mkdir -p in C rather than a forked `mkdir`: the page swap runs from the
 * shim's constructor, before host.run_command exists. */
void shadow_ensure_dir(const char *dir) {
    struct stat st;
    if (stat(dir, &st) == 0) return;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

/* Copy a single file from src_path to dst_path. Returns 1 on success. */
int shadow_copy_file(const char *src_path, const char *dst_path) {
    FILE *sf = fopen(src_path, "r");
    if (!sf) return 0;
    fseek(sf, 0, SEEK_END);
    long sz = ftell(sf);
    fseek(sf, 0, SEEK_SET);
    if (sz <= 0 || sz > 1024 * 1024) { fclose(sf); return 0; }
    char *buf = malloc(sz);
    if (!buf) { fclose(sf); return 0; }
    size_t nr = fread(buf, 1, sz, sf);
    fclose(sf);
    if (nr == 0) { free(buf); return 0; }
    FILE *df = fopen(dst_path, "w");
    if (!df) { free(buf); return 0; }
    size_t nw = fwrite(buf, 1, nr, df);
    fclose(df);
    chown_to_ableton(dst_path);
    free(buf);
    if (nw != nr) { unlink(dst_path); return 0; }
    return 1;
}

/* Write a small text file and fix ownership (we run as root). */
static int write_text_file_as_ableton(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fputs(content, f);
    fclose(f);
    chown_to_ableton(path);
    return 1;
}

/* Seed a set directory with EMPTY per-set state. The global default
 * (SLOT_STATE_DIR) must never carry module config into per-set state — a stale
 * global slot (e.g. an old line-in + reverb autosave) would otherwise propagate
 * into every set and reload on boot (boot-feedback fix, 2026-06-25). Mirrors the
 * JS "new set" seed in shadow_ui.js: empty slot/master_fx files + a default
 * chain config (receive Ch 1-4, unity volume, auto forward, unmuted). */
static void seed_empty_set_state(const char *set_dir) {
    shadow_ensure_dir(set_dir);
    char path[700];
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        snprintf(path, sizeof(path), "%s/slot_%d.json", set_dir, i);
        write_text_file_as_ableton(path, "{}\n");
    }
    /* Master FX files are bounded by MASTER_FX_SLOTS, not by the chain-slot
     * count. The two constants happen to both be 4 today, and this loop used
     * to seed both families together off SHADOW_CHAIN_INSTANCES — so raising
     * only the Master FX cap would have left the higher slots unseeded, with
     * nothing to say so. */
    for (int i = 0; i < MASTER_FX_SLOTS; i++) {
        snprintf(path, sizeof(path), "%s/master_fx_%d.json", set_dir, i);
        write_text_file_as_ableton(path, "{}\n");
    }
    snprintf(path, sizeof(path), "%s/" SHADOW_CHAIN_CONFIG_FILENAME, set_dir);
    FILE *f = fopen(path, "w");
    if (f) {
        fputs("{\n  \"slots\": [\n", f);
        for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
            fprintf(f,
                "    { \"name\": \"\", \"channel\": %d, \"volume\": 1.0, "
                "\"forward_channel\": -1, \"muted\": 0, \"soloed\": 0 }%s\n",
                i + 1, (i < SHADOW_CHAIN_INSTANCES - 1) ? "," : "");
        }
        fputs("  ]\n}\n", f);
        fclose(f);
        chown_to_ableton(path);
    }
}

/* ============================================================================
 * Batch migration
 * ============================================================================ */

void shadow_batch_migrate_sets(void) {
    char migrated_path[256];
    snprintf(migrated_path, sizeof(migrated_path), SET_STATE_DIR "/.migrated");
    struct stat mst;
    if (stat(migrated_path, &mst) == 0) return;  /* Already migrated */

    host.log("Batch migration: seeding per-set state for all existing sets");
    shadow_ensure_dir(SET_STATE_DIR);

    DIR *sets_dir = opendir(SAMPLER_SETS_DIR);
    if (!sets_dir) {
        host.log("Batch migration: cannot open Sets dir, writing .migrated anyway");
        goto write_marker;
    }

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(sets_dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;

        /* Each entry under Sets/ is a UUID directory */
        const char *uuid = entry->d_name;
        char set_dir[512];
        snprintf(set_dir, sizeof(set_dir), SET_STATE_DIR "/%s", uuid);

        /* Skip if already has state files */
        char test_path[768];
        snprintf(test_path, sizeof(test_path), "%s/slot_0.json", set_dir);
        struct stat tst;
        if (stat(test_path, &tst) == 0) continue;

        /* Seed EMPTY per-set state — never copy the global default's module
         * config (boot-feedback fix, 2026-06-25). A stale global slot must not
         * propagate into every set. */
        seed_empty_set_state(set_dir);

        count++;
    }
    closedir(sets_dir);

    char m[128];
    snprintf(m, sizeof(m), "Batch migration: seeded %d sets with empty per-set state", count);
    host.log(m);

write_marker:
    {
        FILE *mf = fopen(migrated_path, "w");
        if (mf) {
            fputs("1\n", mf);
            fclose(mf);
            chown_to_ableton(migrated_path);
        }
    }
}

/* ============================================================================
 * Config save/load
 * ============================================================================ */

void shadow_save_config_to_dir(const char *dir) {
    shadow_ensure_dir(dir);
    char path[512];
    snprintf(path, sizeof(path), "%s/" SHADOW_CHAIN_CONFIG_FILENAME, dir);

    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "{\n  \"slots\": [\n");
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        int display_ch = host.chain_slots[i].channel < 0
            ? 0 : host.chain_slots[i].channel + 1;
        int display_fwd = host.chain_slots[i].forward_channel >= 0
            ? host.chain_slots[i].forward_channel + 1
            : host.chain_slots[i].forward_channel;
        fprintf(f, "    {\"name\": \"%s\", \"channel\": %d, \"volume\": %.3f, \"forward_channel\": %d, \"muted\": %d, \"soloed\": %d}%s\n",
                host.chain_slots[i].patch_name, display_ch,
                host.chain_slots[i].volume, display_fwd,
                host.chain_slots[i].muted, host.chain_slots[i].soloed,
                i < SHADOW_CHAIN_INSTANCES - 1 ? "," : "");
    }
    fprintf(f, "  ]\n}\n");
    fclose(f);
    chown_to_ableton(path);
}

int shadow_load_config_from_dir(const char *dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/" SHADOW_CHAIN_CONFIG_FILENAME, dir);

    FILE *f = fopen(path, "r");
    if (!f) return 0;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 4096) { fclose(f); return 0; }

    char *json = malloc(size + 1);
    if (!json) { fclose(f); return 0; }
    size_t nread = fread(json, 1, size, f);
    json[nread] = '\0';
    fclose(f);

    /* Parse slots - same logic as shadow_chain_load_config */
    char *cursor = json;
    *host.solo_count = 0;
    for (int i = 0; i < SHADOW_CHAIN_INSTANCES; i++) {
        char *name_pos = strstr(cursor, "\"name\"");
        if (!name_pos) break;
        char *colon = strchr(name_pos, ':');
        if (colon) {
            char *q1 = strchr(colon, '"');
            if (q1) {
                q1++;
                char *q2 = strchr(q1, '"');
                if (q2 && q2 > q1) {
                    size_t len = (size_t)(q2 - q1);
                    if (len < sizeof(host.chain_slots[i].patch_name)) {
                        memcpy(host.chain_slots[i].patch_name, q1, len);
                        host.chain_slots[i].patch_name[len] = '\0';
                    }
                }
            }
        }
        char *chan_pos = strstr(name_pos, "\"channel\"");
        if (chan_pos) {
            char *chan_colon = strchr(chan_pos, ':');
            if (chan_colon) {
                int ch = atoi(chan_colon + 1);
                if (ch >= 0 && ch <= 16)
                    host.chain_slots[i].channel = host.chain_parse_channel(ch);
            }
            cursor = chan_pos + 8;
        } else {
            cursor = name_pos + 6;
        }
        char *vol_pos = strstr(name_pos, "\"volume\"");
        if (vol_pos) {
            char *vol_colon = strchr(vol_pos, ':');
            if (vol_colon) {
                float vol = atof(vol_colon + 1);
                if (vol >= 0.0f && vol <= 1.0f)
                    host.chain_slots[i].volume = vol;
            }
        }
        char *fwd_pos = strstr(name_pos, "\"forward_channel\"");
        if (fwd_pos) {
            char *fwd_colon = strchr(fwd_pos, ':');
            if (fwd_colon) {
                int ch = atoi(fwd_colon + 1);
                if (ch >= -2 && ch <= 15)
                    host.chain_slots[i].forward_channel = ch;
            }
        }
        char *muted_pos = strstr(name_pos, "\"muted\"");
        if (muted_pos) {
            char *muted_colon = strchr(muted_pos, ':');
            if (muted_colon) {
                host.chain_slots[i].muted = atoi(muted_colon + 1);
            }
        }
        char *soloed_pos = strstr(name_pos, "\"soloed\"");
        if (soloed_pos) {
            char *soloed_colon = strchr(soloed_pos, ':');
            if (soloed_colon) {
                host.chain_slots[i].soloed = atoi(soloed_colon + 1);
                if (host.chain_slots[i].soloed) (*host.solo_count)++;
            }
        }
        /* An empty track's Send A/B. Bounded to THIS slot's object: a slot
         * saved without the field must not pick up the next one's. */
        char *es_pos = strstr(name_pos, "\"empty_sends\"");
        char *slot_end = strstr(name_pos + 6, "\"name\"");
        if (es_pos && (!slot_end || es_pos < slot_end)) {
            char *br = strchr(es_pos, '[');
            int a = 0, b = 0;
            if (br && sscanf(br, "[ %d , %d", &a, &b) == 2) {
                if (a < 0) a = 0;
                if (a > 127) a = 127;
                if (b < 0) b = 0;
                if (b > 127) b = 127;
                host.chain_slots[i].empty_send[0] = (uint8_t)a;
                host.chain_slots[i].empty_send[1] = (uint8_t)b;
            }
        }
    }
    free(json);
    host.ui_state_refresh();
    return 1;
}

/* ============================================================================
 * Set detection
 * ============================================================================ */

/* Find Song.abl size for a given UUID by scanning its subdirectory.
 * Returns file size, or -1 if not found. */
static long shadow_get_song_abl_size(const char *uuid) {
    char uuid_path[512];
    snprintf(uuid_path, sizeof(uuid_path), "%s/%s", SAMPLER_SETS_DIR, uuid);
    DIR *d = opendir(uuid_path);
    if (!d) return -1;
    struct dirent *sub;
    long result = -1;
    while ((sub = readdir(d)) != NULL) {
        if (sub->d_name[0] == '.') continue;
        char song_path[768];
        snprintf(song_path, sizeof(song_path), "%s/%s/Song.abl", uuid_path, sub->d_name);
        struct stat st;
        if (stat(song_path, &st) == 0 && S_ISREG(st.st_mode)) {
            result = (long)st.st_size;
            break;
        }
    }
    closedir(d);
    return result;
}

/* Returns non-zero if set name indicates user asked for duplication. */
static int shadow_set_name_looks_like_copy(const char *set_name) {
    if (!set_name || !set_name[0]) return 0;
    if (strcasestr(set_name, "copy")) return 1;
    if (strcasestr(set_name, "duplicate")) return 1;
    return 0;
}

/* Detect if a new set is a copy of an existing tracked set.
 * Compares Song.abl file sizes between the new set and all sets
 * that have per-set state directories.
 * Returns 1 and fills copy_source_uuid if a likely source is found. */
static int shadow_detect_copy_source(const char *set_name, const char *new_uuid,
                                     char *copy_source_uuid, int buf_len) {
    copy_source_uuid[0] = '\0';
    if (!shadow_set_name_looks_like_copy(set_name)) {
        return 0;
    }

    /* Get new set's Song.abl size */
    long new_size = shadow_get_song_abl_size(new_uuid);
    if (new_size <= 0) return 0;

    /* Scan set_state/ for existing tracked sets */
    DIR *state_dir = opendir(SET_STATE_DIR);
    if (!state_dir) return 0;

    int match_count = 0;
    char best_uuid[64] = "";
    struct dirent *entry;
    while ((entry = readdir(state_dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        if (strcmp(entry->d_name, new_uuid) == 0) continue;  /* Skip self */

        /* Check if this tracked set's Song.abl matches */
        long existing_size = shadow_get_song_abl_size(entry->d_name);
        if (existing_size == new_size) {
            snprintf(best_uuid, sizeof(best_uuid), "%s", entry->d_name);
            match_count++;
        }
    }
    closedir(state_dir);

    if (match_count == 1) {
        snprintf(copy_source_uuid, buf_len, "%s", best_uuid);
        return 1;
    }

    return 0;
}

/* Handle a Set being loaded — called from Settings.json poll.
 * set_name: human-readable name (e.g. "My Song")
 * uuid: UUID directory name from Sets/<UUID>/<Name>/ path
 *
 * This runs on the audio thread during the periodic set poll.
 * Heavy file I/O (config save/load, copy detection, mkdir) has been
 * removed and is handled by the UI thread via SHADOW_UI_FLAG_SET_CHANGED.
 * Only small writes (active_set.txt) and tempo read remain here. */
/* The generation of the read being consumed, and of the SET_CHANGED last
 * raised -- all on the SPI thread, which is the only caller of both. */
static uint32_t s_consume_gen, s_published_gen, s_acked_gen;
static int s_consume_settled;

uint32_t shadow_set_pages_published_gen(void) { return s_published_gen; }

void shadow_handle_set_loaded(const char *set_name, const char *uuid) {
    if (!set_name || !set_name[0]) return;

    /* Avoid re-triggering for the same set */
    if (strcmp(sampler_current_set_name, set_name) == 0 &&
        (uuid == NULL || strcmp(sampler_current_set_uuid, uuid) == 0)) {
        /* Same set -- including Move RELOADING it, which is a new document with
         * the same name. Nothing for the UI to switch, so this read aligns us,
         * but only once it is known to postdate Move's Settings.json rewrite. */
        /* ...and only once the UI has ACKED the last change it was told
         * about. Otherwise a set loaded while the UI was still switching to
         * the previous one would be "the same set" here and align unhandled,
         * letting autosave write into the wrong folder. */
        if (s_consume_gen && s_consume_settled && *host.shadow_control_ptr &&
            s_acked_gen == s_published_gen &&
            (*host.shadow_control_ptr)->set_doc_gen != s_consume_gen &&
            !((*host.shadow_control_ptr)->ui_flags & SHADOW_UI_FLAG_SET_CHANGED))
            (*host.shadow_control_ptr)->set_doc_gen = s_consume_gen;
        return;
    }
    s_published_gen = s_consume_gen;

    /* Update in-memory state */
    snprintf(sampler_current_set_name, sizeof(sampler_current_set_name), "%s", set_name);
    if (uuid) {
        snprintf(sampler_current_set_uuid, sizeof(sampler_current_set_uuid), "%s", uuid);
    }

    /* Signal shadow UI to handle ALL file I/O (active_set.txt, config,
     * tempo read, etc.) — zero file ops on the audio thread. */
    if (*host.shadow_control_ptr) {
        /* DISARM an armed scene snapshot first. The UI is about to restore
         * the incoming set -- slot volumes and pans, Master FX params and LFOs,
         * send levels -- and armed, each of those writes is taken as a LOCK in
         * the OUTGOING bank (which the bank load then discards), so the new set
         * would play at the old set's levels. Here, at detection, as an
         * invariant: no write made after the set changed -- by the UI's
         * handler or by any other client -- can be taken as a lock. */
        (*host.shadow_control_ptr)->scene_edit = SCENE_NONE;
        (*host.shadow_control_ptr)->scene_unlock = 0;
        (*host.shadow_control_ptr)->ui_flags |= SHADOW_UI_FLAG_SET_CHANGED;
        /* A set loaded from Set Overview has LEFT it, and what Move announces
         * on the load is the set's name, not a view -- so a label of Set
         * Overview is now stale. Unknown is the honest answer until the next
         * view announcement or Track press (move_ui_mode_label.h). */
        if ((*host.shadow_control_ptr)->move_ui_mode == 3)
            (*host.shadow_control_ptr)->move_ui_mode = 0;
    }
}

/* ============================================================================
 * Current-set snapshot (worker → SPI thread)
 *
 * shadow_poll_current_set() runs on the shim worker thread (it walks the
 * filesystem: Settings.json + per-Set getxattr — never allowed on the SPI
 * thread). Its result is published through this seqlock so the SPI path
 * keeps calling shadow_handle_set_loaded() on its own thread, preserving
 * the existing ui_flags / sampler_current_set_* threading semantics.
 * ============================================================================ */

static struct {
    volatile uint32_t seq;   /* odd while the worker is writing */
    char name[128];
    char uuid[64];
    uint32_t gen;            /* the model's document generation the read belongs to */
    int settled;             /* the read postdates Move's Settings.json rewrite */
    uint64_t read_ms;        /* when the read was taken (CLOCK_MONOTONIC) */
} set_snapshot;

static uint64_t set_pages_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static volatile uint64_t s_last_read_ms;
uint64_t shadow_set_pages_last_read_ms(void) { return s_last_read_ms; }

void shadow_set_pages_publish(const char *name, const char *uuid)
{
    uint32_t gen = move_model_sync_gen();
    int settled = move_model_sync_settled();
    /* A REPUBLISH OF THE SAME READ KEEPS ITS AGE. The worker republishes
     * every ~200 ms while misaligned; restamping read_ms each time meant a
     * read never reached the 300 ms the consume waits for, and the switch
     * only happened when the 15 s give-up forced it (measured on hardware). */
    if (set_snapshot.gen == gen && !strcmp(set_snapshot.name, name ? name : "") &&
        !strcmp(set_snapshot.uuid, uuid ? uuid : "") && !(set_snapshot.seq & 1u)) {
        set_snapshot.settled = settled;
        return;
    }
    set_snapshot.seq++;            /* odd: write in progress */
    __sync_synchronize();
    snprintf(set_snapshot.name, sizeof(set_snapshot.name), "%s", name ? name : "");
    snprintf(set_snapshot.uuid, sizeof(set_snapshot.uuid), "%s", uuid ? uuid : "");
    set_snapshot.gen = gen;
    set_snapshot.settled = settled;
    set_snapshot.read_ms = set_pages_now_ms();
    s_last_read_ms = set_snapshot.read_ms;
    __sync_synchronize();
    set_snapshot.seq++;            /* even: stable */
}

/* Called from the SPI path. Cheap: two volatile reads + memcpy; the
 * dedupe inside shadow_handle_set_loaded makes repeat delivery a no-op. */
void shadow_set_pages_consume(void)
{
    char name[128];
    char uuid[64];
    uint32_t seq1 = set_snapshot.seq;
    if (seq1 & 1u) return;                  /* write in progress */
    if (!set_snapshot.name[0]) return;      /* nothing published yet */
    memcpy(name, (const void *)set_snapshot.name, sizeof(name));
    memcpy(uuid, (const void *)set_snapshot.uuid, sizeof(uuid));
    uint32_t gen = set_snapshot.gen;
    int settled = set_snapshot.settled;
    uint64_t read_ms = set_snapshot.read_ms;
    __sync_synchronize();
    if (set_snapshot.seq != seq1) return;   /* torn read — next frame */
    name[sizeof(name) - 1] = '\0';
    uuid[sizeof(uuid) - 1] = '\0';
    shadow_set_pages_consume_read(name, uuid, gen, settled, set_pages_now_ms() - read_ms);
}

/* The consume's decision, given one read -- separate so tests/host can drive
 * it without Move's filesystem. Returns 1 if the read was acted on. */
int shadow_set_pages_consume_read(const char *name, const char *uuid, uint32_t gen,
                                  int settled, uint64_t age_ms)
{
    /* A READ IS ONLY TRUSTED ONCE THE MODEL HAS HAD TIME TO DISAGREE WITH IT.
     * Move rewrites Settings.json ~12 ms after a swap completes and the
     * model sees the swap a tick or two later, so a read can name the NEW
     * set while still carrying the OLD generation -- and a generation is
     * what proves "same document" to the pending-set migration. Wait 300 ms;
     * if the generation moved meanwhile, drop the read and let the worker's
     * republish (it polls every tick while misaligned) bring the right one. */
    if (move_model_sync_active()) {
        if (age_ms < 300) return 0;
        if (move_model_sync_gen() != gen) return 0;
    }
    s_consume_gen = gen;
    s_consume_settled = settled;
    shadow_handle_set_loaded(name, uuid);
    return 1;
}

/* shadow_ui has switched its per-set state to the set it was told about as
 * generation `gen` (the third line of `active_set`, read with the name). The
 * ack names what the UI HANDLED, not whatever was published last: a set loaded
 * while the UI was switching has a newer generation, and its SET_CHANGED --
 * which the UI's own clear may just have erased -- is raised again. */
void shadow_set_pages_ack_aligned(uint32_t gen)
{
    shadow_control_t *ctl = *host.shadow_control_ptr;
    if (!ctl) return;
    ctl->set_doc_gen = gen;
    s_acked_gen = gen;
    if (gen != s_published_gen) ctl->ui_flags |= SHADOW_UI_FLAG_SET_CHANGED;
}

/* Poll Settings.json for currentSongIndex changes, then match via xattr.
 * Runs on the shim worker thread (~every 1.4 s); publishes results via the
 * snapshot above instead of calling shadow_handle_set_loaded directly. */
/* Two callers now -- the worker's scan and the model's set-load edge -- and
 * the body keeps static state. */
static pthread_mutex_t poll_mutex = PTHREAD_MUTEX_INITIALIZER;
static void shadow_poll_current_set_locked(void);

void shadow_poll_current_set(void)
{
    pthread_mutex_lock(&poll_mutex);
    shadow_poll_current_set_locked();
    pthread_mutex_unlock(&poll_mutex);
}

static void shadow_poll_current_set_locked(void)
{
    static const char settings_path[] = "/data/UserData/settings/Settings.json";

    /* Read currentSongIndex from Settings.json */
    FILE *f = fopen(settings_path, "r");
    if (!f) return;

    int song_index = -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = strstr(line, "\"currentSongIndex\":");
        if (p) {
            p += 19;  /* skip past "currentSongIndex": */
            while (*p == ' ') p++;
            song_index = atoi(p);
            break;
        }
    }
    fclose(f);

    if (song_index < 0) return;

    /* Normal path: react when index changes.
     * Pending path: keep retrying the same unresolved index until a UUID appears. */
    /* ...and, with the live model, while a document it saw is not aligned
     * yet: a boot, or Move reloading the SAME set, changes no index, and the
     * republish is what lets the consume align it as "same set". */
    if (song_index == sampler_last_song_index &&
        song_index != sampler_pending_song_index &&
        !move_model_sync_misaligned()) {
        return;
    }

    int song_index_changed = (song_index != sampler_last_song_index);
    if (song_index_changed) {
        sampler_last_song_index = song_index;
    }

    /* Scan Sets directories for matching user.song-index xattr */
    DIR *sets_dir = opendir(SAMPLER_SETS_DIR);
    if (!sets_dir) return;

    int matched = 0;
    struct dirent *entry;
    while ((entry = readdir(sets_dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;

        char uuid_path[512];
        snprintf(uuid_path, sizeof(uuid_path), "%s/%s", SAMPLER_SETS_DIR, entry->d_name);

        /* Read user.song-index xattr from UUID directory */
        char xattr_val[32] = "";
        ssize_t xlen = getxattr(uuid_path, "user.song-index", xattr_val, sizeof(xattr_val) - 1);
        if (xlen <= 0) continue;
        xattr_val[xlen] = '\0';

        int idx = atoi(xattr_val);
        if (idx != song_index) continue;

        /* Found matching UUID dir — get set name from subdirectory */
        DIR *uuid_dir = opendir(uuid_path);
        if (!uuid_dir) continue;

        int handled = 0;
        struct dirent *sub;
        while ((sub = readdir(uuid_dir)) != NULL) {
            if (sub->d_name[0] == '.') continue;
            /* This subdirectory name is the set name */
            shadow_set_pages_publish(sub->d_name, entry->d_name);
            handled = 1;
            break;
        }
        closedir(uuid_dir);
        if (handled) {
            matched = 1;
            break;
        }
    }
    closedir(sets_dir);

    if (matched) {
        sampler_pending_song_index = -1;
        return;
    }

    /* currentSongIndex changed, but the Sets/<UUID>/ folder is not materialized yet.
     * Present an immediate blank working state in a synthetic pending namespace. */
    if (song_index_changed || song_index != sampler_pending_song_index) {
        sampler_pending_set_seq++;
        if (sampler_pending_set_seq == 0) sampler_pending_set_seq = 1;
    }
    sampler_pending_song_index = song_index;

    char pending_name[128];
    char pending_uuid[64];
    snprintf(pending_name, sizeof(pending_name), "New Set %d", song_index + 1);
    /* The id must be unique ACROSS BOOTS, not just within one: the sequence
     * restarts at 1 every boot, so "__pending-26-1" named a different unsaved
     * set each session and a new one silently loaded whatever an old one had
     * left in set_state/ (eight such folders were found on one device). The
     * boot token is the wall clock at the first pending set of this process. */
    static unsigned boot_token;
    if (!boot_token) boot_token = (unsigned)time(NULL) | 1u;
    snprintf(pending_uuid, sizeof(pending_uuid), "__pending-%d-%x-%u",
             song_index, boot_token, (unsigned)sampler_pending_set_seq);
    shadow_set_pages_publish(pending_name, pending_uuid);
}

/* ============================================================================
 * Set page operations
 * ============================================================================ */

/* Save xattrs for all UUID dirs in Sets/ to stash_dir/xattrs.txt */
static void set_page_save_xattrs(const char *sets_dir, const char *stash_dir)
{
    char xattrs_path[512];
    snprintf(xattrs_path, sizeof(xattrs_path), "%s/xattrs.txt", stash_dir);

    FILE *xf = fopen(xattrs_path, "w");
    if (!xf) return;

    DIR *d = opendir(sets_dir);
    if (!d) { fclose(xf); return; }

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char uuid_path[512];
        snprintf(uuid_path, sizeof(uuid_path), "%s/%s", sets_dir, entry->d_name);

        for (int i = 0; set_page_xattr_names[i]; i++) {
            char val[256] = "";
            ssize_t xlen = getxattr(uuid_path, set_page_xattr_names[i], val, sizeof(val) - 1);
            if (xlen > 0) {
                val[xlen] = '\0';
                fprintf(xf, "%s %s %s\n", entry->d_name, set_page_xattr_names[i], val);
            }
        }
    }
    closedir(d);
    fclose(xf);
    chown_to_ableton(xattrs_path);
}

/* Restore xattrs from stash_dir/xattrs.txt to UUID dirs in sets_dir */
static void set_page_restore_xattrs(const char *sets_dir, const char *stash_dir)
{
    char xattrs_path[512];
    snprintf(xattrs_path, sizeof(xattrs_path), "%s/xattrs.txt", stash_dir);

    FILE *xf = fopen(xattrs_path, "r");
    if (!xf) return;

    char line[512];
    while (fgets(line, sizeof(line), xf)) {
        /* Parse: "UUID attr_name attr_value\n" */
        char uuid[128], attr[128], val[256];
        if (sscanf(line, "%127s %127s %255[^\n]", uuid, attr, val) == 3) {
            char uuid_path[512];
            snprintf(uuid_path, sizeof(uuid_path), "%s/%s", sets_dir, uuid);
            struct stat st;
            if (stat(uuid_path, &st) == 0) {
                setxattr(uuid_path, attr, val, strlen(val), 0);
            }
        }
    }
    fclose(xf);
}

/* Move all UUID directories from src_dir to dst_dir */
/* Count non-dot directory entries (UUID dirs) in a path */
static int count_uuid_dirs(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return 0;

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
            count++;
    }
    closedir(d);
    return count;
}

/* Write a recovery manifest listing UUID dirs in a page stash directory */
static void write_manifest(const char *stash_dir, int page_num)
{
    char manifest_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.txt", stash_dir);

    FILE *f = fopen(manifest_path, "w");
    if (!f) return;

    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    char timestamp[64];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", tm);
    fprintf(f, "# Set page manifest - page %d - %s\n", page_num, timestamp);

    DIR *d = opendir(stash_dir);
    if (d) {
        struct dirent *entry;
        while ((entry = readdir(d)) != NULL) {
            if (entry->d_name[0] == '.') continue;
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", stash_dir, entry->d_name);
            struct stat st;
            if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
                fprintf(f, "%s\n", entry->d_name);
        }
        closedir(d);
    }
    fclose(f);
    chown_to_ableton(manifest_path);
}

static int set_page_move_dirs(const char *src_dir, const char *dst_dir, int *out_skipped)
{
    DIR *d = opendir(src_dir);
    if (!d) { if (out_skipped) *out_skipped = 0; return 0; }

    int moved = 0, skipped = 0;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        /* Only move directories (UUID dirs) */
        char src_path[512], dst_path[512];
        snprintf(src_path, sizeof(src_path), "%s/%s", src_dir, entry->d_name);
        /* Skip non-directories and xattrs.txt */
        struct stat st;
        if (stat(src_path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_dir, entry->d_name);

        /* Collision check: skip if destination already exists as a directory */
        struct stat dst_st;
        if (stat(dst_path, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
            char msg[512];
            snprintf(msg, sizeof(msg), "SetPage: SKIP collision %s (already exists at dest)",
                     entry->d_name);
            sp_log(msg);
            skipped++;
            continue;
        }

        if (rename(src_path, dst_path) == 0) {
            moved++;
        } else {
            char msg[512];
            snprintf(msg, sizeof(msg), "SetPage: rename failed %s -> %s: %s",
                     src_path, dst_path, strerror(errno));
            sp_log(msg);
        }
    }
    closedir(d);
    if (out_skipped) *out_skipped = skipped;
    return moved;
}

/* Persist current page number to disk */
static void set_page_persist(int page)
{
    char dir[512], path[512];
    sp_path(dir, sizeof(dir), "schwung/set_pages");
    sp_path(path, sizeof(path), "schwung/set_pages/current_page.txt");
    shadow_ensure_dir(dir);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d\n", page);
        fclose(f);
        chown_to_ableton(path);
    }
}

/* Read current page from disk (returns 0 if not found) */
int set_page_read_persisted(void)
{
    char path[512];
    sp_path(path, sizeof(path), "schwung/set_pages/current_page.txt");
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int page = 0;
    if (fscanf(f, "%d", &page) != 1) page = 0;
    fclose(f);
    if (page < 0 || page >= SET_PAGES_TOTAL) page = 0;
    return page;
}

/* Serialize a page switch against Schwung Manager's Set Pages editor. Both
 * processes lock the same file. The manager holds it for the duration of a
 * read or save; the switch thread holds it from before it publishes the new
 * page until current_page.txt is written, closing the window in which a save
 * could still treat the target page as inactive and move its Sets away while
 * the device is restoring them. */
static int set_page_lock(int wait)
{
    char dir[512], lock_path[512];
    sp_path(dir, sizeof(dir), "schwung/set_pages");
    sp_path(lock_path, sizeof(lock_path), "schwung/.set-pages.lock");
    shadow_ensure_dir(dir);
    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    for (;;) {
        if (flock(fd, LOCK_EX | (wait ? 0 : LOCK_NB)) == 0) break;
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    }
    /* The manager runs as ableton; root creates this file on the first switch. */
    chown_to_ableton(lock_path);
    return fd;
}

static void set_page_unlock(int fd)
{
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    close(fd);
}

/* Background thread args for set page change */
typedef struct {
    int old_page;
    int new_page;
} set_page_change_args_t;

/* Fire-and-forget dbus-send (fork without waitpid) */
static void set_page_dbus_fire_and_forget(const char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        child_reset_signals();
        /* Child: redirect stderr to /dev/null, exec */
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    /* Parent: don't wait - child will be reaped by init */
}

/* Update currentSongIndex in Settings.json (simple sed-like in-place edit) */
static void set_page_update_song_index(int index)
{
    char path[512];
    sp_path(path, sizeof(path), "settings/Settings.json");
    FILE *f = fopen(path, "r");
    if (!f) return;

    /* Read entire file */
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > 8192) { fclose(f); return; }

    char *buf = malloc(len + 1);
    if (!buf) { fclose(f); return; }
    fread(buf, 1, len, f);
    buf[len] = '\0';
    fclose(f);

    /* Find and replace currentSongIndex value */
    char *p = strstr(buf, "\"currentSongIndex\":");
    if (p) {
        char *val_start = p + 19;  /* skip "currentSongIndex": */
        while (*val_start == ' ') val_start++;
        char *val_end = val_start;
        if (*val_end == '-') val_end++;  /* skip negative sign */
        while (*val_end >= '0' && *val_end <= '9') val_end++;

        /* Build new file content */
        char new_val[16];
        snprintf(new_val, sizeof(new_val), "%d", index);

        FILE *out = fopen(path, "w");
        if (out) {
            fwrite(buf, 1, val_start - buf, out);
            fputs(new_val, out);
            fputs(val_end, out);
            fclose(out);
            chown_to_ableton(path);
        }
    }
    free(buf);
}

/* ============================================================================
 * Pending switch: the swap runs at the next shim start, after Move has exited
 * ============================================================================ */

/* Phases, written to the pending file before each step that cannot be redone,
 * so a power cut mid-swap resumes where it stopped instead of mixing pages. */
#define SP_PHASE_START    0   /* nothing moved yet */
#define SP_PHASE_XATTRS   1   /* old page's xattrs saved to its stash */
#define SP_PHASE_STASHED  2   /* old page's folders moved to its stash */

static int set_page_write_pending(int old_page, int new_page, int phase)
{
    char path[512], tmp[512];
    sp_path(path, sizeof(path), "schwung/set_pages/" SET_PAGES_PENDING_NAME);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "%d %d %d\n", old_page, new_page, phase);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (rename(tmp, path) != 0) return -1;
    sync();
    return 0;
}

static int set_page_read_pending(int *old_page, int *new_page, int *phase)
{
    char path[512];
    sp_path(path, sizeof(path), "schwung/set_pages/" SET_PAGES_PENDING_NAME);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int n = fscanf(f, "%d %d %d", old_page, new_page, phase);
    fclose(f);
    if (n != 3) return -2;
    if (*old_page < 0 || *old_page >= SET_PAGES_TOTAL ||
        *new_page < 0 || *new_page >= SET_PAGES_TOTAL || *old_page == *new_page)
        return -2;
    return 0;
}

/* Move the old page's sets out of Sets/ and the new page's in. Move must not
 * be running. Returns 0 when the switch is complete. */
int set_pages_run_swap(int old_page, int new_page, int phase)
{
    char sets_dir[512], pages_dir[512], current_stash[512], target_stash[512];
    char msg[256];
    sp_path(sets_dir, sizeof(sets_dir), "UserLibrary/Sets");
    sp_path(pages_dir, sizeof(pages_dir), "schwung/set_pages");
    snprintf(current_stash, sizeof(current_stash), "%s/page_%d", pages_dir, old_page);
    snprintf(target_stash, sizeof(target_stash), "%s/page_%d", pages_dir, new_page);
    shadow_ensure_dir(current_stash);
    shadow_ensure_dir(target_stash);

    snprintf(msg, sizeof(msg), "SetPage: applying %d -> %d from phase %d, %d sets in Sets/",
             old_page + 1, new_page + 1, phase, count_uuid_dirs(sets_dir));
    sp_log(msg);

    if (phase < SP_PHASE_XATTRS) {
        set_page_save_xattrs(sets_dir, current_stash);
        if (set_page_write_pending(old_page, new_page, SP_PHASE_XATTRS) != 0) return -1;
    }
    if (phase < SP_PHASE_STASHED) {
        int skipped = 0;
        int stashed = set_page_move_dirs(sets_dir, current_stash, &skipped);
        write_manifest(current_stash, old_page);
        snprintf(msg, sizeof(msg), "SetPage: stashed %d (skipped %d), %d remaining in Sets/",
                 stashed, skipped, count_uuid_dirs(sets_dir));
        sp_log(msg);
        if (count_uuid_dirs(sets_dir) > 0)
            sp_log("SetPage: WARNING - sets still in Sets/ after stash!");
        if (set_page_write_pending(old_page, new_page, SP_PHASE_STASHED) != 0) return -1;
    }

    int skipped = 0;
    int restored = set_page_move_dirs(target_stash, sets_dir, &skipped);
    set_page_restore_xattrs(sets_dir, target_stash);
    set_page_update_song_index(0);
    set_page_persist(new_page);
    snprintf(msg, sizeof(msg), "SetPage: restored %d from page_%d (skipped %d), %d now in Sets/",
             restored, new_page, skipped, count_uuid_dirs(sets_dir));
    sp_log(msg);
    return 0;
}

/* Is this process Move itself? LD_PRELOAD is inherited, so the shim's
 * constructor also runs in every shell and dbus-send Move spawns. */
static int sp_is_move_process(void)
{
    char exe[256];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return 0;
    exe[n] = '\0';
    const char *base = strrchr(exe, '/');
    base = base ? base + 1 : exe;
    return strcmp(base, "MoveOriginal") == 0;
}

int set_pages_apply_pending(void)
{
    int old_page, new_page, phase;
    int r = set_page_read_pending(&old_page, &new_page, &phase);
    if (r == -1) return 0;            /* nothing pending */
    char path[512];
    sp_path(path, sizeof(path), "schwung/set_pages/" SET_PAGES_PENDING_NAME);
    if (r == -2) {
        sp_log("SetPage: unreadable pending switch, ignored");
        unlink(path);
        return -1;
    }
    int lock_fd = set_page_lock(1);
    int rc = set_pages_run_swap(old_page, new_page, phase);
    if (rc == 0) {
        unlink(path);
        sync();
    }
    set_page_unlock(lock_fd);
    return rc;
}

void set_pages_apply_pending_switch(void)
{
    if (!sp_is_move_process()) return;
    set_pages_apply_pending();
}

/* Background thread: does the heavy I/O for page change, then restarts Move */
static void *set_page_change_thread(void *arg)
{
    set_page_change_args_t *a = (set_page_change_args_t *)arg;
    int old_page = a->old_page;
    int new_page = a->new_page;
    free(a);

    /* Take the editor's lock BEFORE publishing the new page. Doing it here,
     * rather than in shadow_change_set_page, keeps the MIDI thread off disk
     * I/O. If the manager is saving, this waits for it to finish; the manager
     * then sees the new current_page.txt and rejects its stale draft. */
    int lock_fd = set_page_lock(1);
    if (lock_fd < 0) {
        host.log("SetPage: could not lock set_pages; switch aborted");
        set_page_change_in_flight = 0;
        return NULL;
    }

    /* Update state and show "Loading..." toast (before I/O) */
    set_page_current = new_page;
    set_page_loading = 1;
    set_page_overlay_active = 1;
    set_page_overlay_timeout = SET_PAGE_OVERLAY_FRAMES;
    host.overlay_sync();

    /* TTS announcement */
    {
        char sr_buf[128];
        snprintf(sr_buf, sizeof(sr_buf), "Page %d of %d", new_page + 1, SET_PAGES_TOTAL);
        host.announce(sr_buf);
    }

    /* 1. Save song if dirty via dbus (blocking - we're on a background thread) */
    {
        const char *argv[] = {
            "dbus-send", "--system", "--print-reply",
            "--dest=com.ableton.move",
            "/com/ableton/move/browser",
            "com.ableton.move.Browser.saveSongIfDirty",
            "string:",
            NULL
        };
        host.run_command(argv);
    }

    /* 1b. Sync + poll: wait for save to materialize on disk */
    {
        sync();
        int prev_count = count_uuid_dirs(SAMPLER_SETS_DIR);
        for (int attempt = 0; attempt < 6; attempt++) {
            usleep(500000); /* 500ms */
            sync();
            int cur = count_uuid_dirs(SAMPLER_SETS_DIR);
            if (cur == prev_count) break; /* stable */
            prev_count = cur;
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "SetPage: post-save sync: %d sets in Sets/", prev_count);
        host.log(msg);
    }

    /* 2. Record the switch. The folders are NOT moved here: Move is still
     * running, and it saves its open song on SIGTERM (and ~10 s after a
     * load) to whichever folder now sits at that song's slot. Swapping
     * first let it write the old page's song into the new page's set at
     * the same slot (#764). The swap runs when the shim next starts, before
     * Move reads Sets/ -- see set_pages_apply_pending_switch(). */
    if (set_page_write_pending(old_page, new_page, SP_PHASE_START) != 0) {
        host.log("SetPage: could not write pending switch; switch aborted");
        set_page_current = old_page;
        set_page_loading = 0;
        set_page_unlock(lock_fd);
        set_page_change_in_flight = 0;
        return NULL;
    }
    {
        char msg[128];
        snprintf(msg, sizeof(msg), "SetPage: page %d -> %d pending, restarting Move",
                 old_page + 1, new_page + 1);
        host.log(msg);
    }

    /* 8. Save shadow state before restart */
    host.save_state();

    /* The switch is recorded and Move is about to restart. The manager
     * refuses to save while the pending file exists. Release before restart
     * so a waiting request isn't left holding the lock across the kill. */
    set_page_unlock(lock_fd);

    /* 9. Trigger restart via the existing mechanism */
    host.log("SetPage: triggering restart");
    system("/data/UserData/schwung/restart-move.sh");
    /* Leave set_page_change_in_flight set: this process is about to be
     * killed, and a second press before then would start a switch from a
     * page that is not yet on disk. */

    return NULL;
}

/* Change to a new set page (non-blocking: spawns background thread for I/O) */
void shadow_change_set_page(int new_page)
{
    if (new_page < 0 || new_page >= SET_PAGES_TOTAL) return;
    if (new_page == set_page_current) return;
    if (set_page_change_in_flight) return;

    int old_page = set_page_current;

    {
        char msg[128];
        snprintf(msg, sizeof(msg), "SetPage: switching from page %d to page %d",
                 old_page + 1, new_page + 1);
        host.log(msg);
    }

    /* Spawn background thread for heavy I/O. It publishes the new page and
     * owns the editor lock, so nothing changes here until the lock is held. */
    set_page_change_in_flight = 1;
    set_page_change_args_t *args = malloc(sizeof(set_page_change_args_t));
    if (!args) {
        set_page_change_in_flight = 0;
        return;
    }
    args->old_page = old_page;
    args->new_page = new_page;

    pthread_t tid;
    if (pthread_create(&tid, NULL, set_page_change_thread, args) == 0) {
        pthread_detach(tid);
    } else {
        free(args);
        set_page_change_in_flight = 0;
        host.log("SetPage: failed to create background thread");
    }
}
