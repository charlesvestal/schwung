/* A Set Page switch moves folders only after Move has exited (#764).
 *
 * The switch thread used to move the target page's folders into Sets/ while
 * Move was still running. Move saves its open song on SIGTERM (and ~10 s after
 * loading one) to whichever folder sits at that song's slot, so the old page's
 * song landed in the new page's set at the same slot. Reproduced on hardware
 * 2026-12-19: Test764 A's Song.abl came back byte-identical to Test764 B's.
 *
 * The thread now only records the switch; set_pages_apply_pending() does the
 * swap at the next shim start. This drives the real swap against a scratch
 * tree: a clean switch, resuming after a power cut at each phase, and a bad
 * pending file. Linux only (getxattr/setxattr signatures).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#include "shadow_set_pages.h"

/* Stubs for the one module shadow_set_pages.c calls that the swap never uses. */
int move_model_sync_active(void) { return 0; }
uint32_t move_model_sync_gen(void) { return 0; }
int move_model_sync_settled(void) { return 0; }
int move_model_sync_misaligned(void) { return 0; }

static int failures = 0;
static int checks = 0;
static char root[256];
static int have_xattrs = 0;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void path(char *out, size_t n, const char *rel) { snprintf(out, n, "%s/%s", root, rel); }

static void mkdirs(const char *rel)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s/%s'", root, rel);
    if (system(cmd) != 0) { perror("mkdir"); exit(2); }
}

static void put(const char *rel, const char *text)
{
    char p[512];
    path(p, sizeof(p), rel);
    FILE *f = fopen(p, "w");
    if (!f) { perror(p); exit(2); }
    fputs(text, f);
    fclose(f);
}

static int get(const char *rel, char *buf, size_t n)
{
    char p[512];
    path(p, sizeof(p), rel);
    FILE *f = fopen(p, "r");
    if (!f) { buf[0] = '\0'; return -1; }
    size_t r = fread(buf, 1, n - 1, f);
    buf[r] = '\0';
    fclose(f);
    return 0;
}

static int exists(const char *rel)
{
    char p[512];
    struct stat st;
    path(p, sizeof(p), rel);
    return stat(p, &st) == 0;
}

/* A set: Sets-style folder <uuid>/<name>/Song.abl whose content names it. */
static void make_set(const char *dir, const char *uuid, const char *name, int slot)
{
    char rel[512], song[512];
    snprintf(rel, sizeof(rel), "%s/%s/%s", dir, uuid, name);
    mkdirs(rel);
    snprintf(song, sizeof(song), "%s/Song.abl", rel);
    char body[128];
    snprintf(body, sizeof(body), "song of %s\n", name);
    put(song, body);
    if (have_xattrs && slot >= 0) {
        char p[512], v[16];
        snprintf(rel, sizeof(rel), "%s/%s", dir, uuid);
        path(p, sizeof(p), rel);
        snprintf(v, sizeof(v), "%d", slot);
        setxattr(p, "user.song-index", v, strlen(v), 0);
    }
}

static int slot_of(const char *rel)
{
    char p[512], v[16];
    path(p, sizeof(p), rel);
    ssize_t n = getxattr(p, "user.song-index", v, sizeof(v) - 1);
    if (n <= 0) return -1;
    v[n] = '\0';
    return atoi(v);
}

static void reset_tree(void)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", root, root);
    if (system(cmd) != 0) exit(2);
    mkdirs("UserLibrary/Sets");
    mkdirs("settings");
    mkdirs("schwung/set_pages/page_0");
    mkdirs("schwung/set_pages/page_1");
    put("settings/Settings.json", "{\"a\": 1, \"currentSongIndex\": 5, \"b\": 2}\n");
    put("schwung/set_pages/current_page.txt", "0\n");
}

/* Page 0 is active: A1 (slot 0) and A2 (slot 3) in Sets/. Page 1 is stashed:
 * B1 at slot 0 -- the slot that collides with A1, which is the #764 case. */
static void standard_pages(void)
{
    make_set("UserLibrary/Sets", "aaaa0001", "A1", 0);
    make_set("UserLibrary/Sets", "aaaa0002", "A2", 3);
    make_set("schwung/set_pages/page_1", "bbbb0001", "B1", -1);
    put("schwung/set_pages/page_1/xattrs.txt", "bbbb0001 user.song-index 0\n");
}

static void expect_switched(const char *label)
{
    char buf[256];
    CHECK(exists("UserLibrary/Sets/bbbb0001/B1/Song.abl"), "%s: B1 not in Sets/", label);
    CHECK(!exists("UserLibrary/Sets/aaaa0001"), "%s: A1 still in Sets/", label);
    CHECK(!exists("UserLibrary/Sets/aaaa0002"), "%s: A2 still in Sets/", label);
    CHECK(exists("schwung/set_pages/page_0/aaaa0001/A1/Song.abl"), "%s: A1 not stashed", label);
    CHECK(exists("schwung/set_pages/page_0/aaaa0002/A2/Song.abl"), "%s: A2 not stashed", label);

    /* The defect was content, not placement: every song must still be its own. */
    get("UserLibrary/Sets/bbbb0001/B1/Song.abl", buf, sizeof(buf));
    CHECK(strcmp(buf, "song of B1\n") == 0, "%s: B1 holds '%s'", label, buf);
    get("schwung/set_pages/page_0/aaaa0001/A1/Song.abl", buf, sizeof(buf));
    CHECK(strcmp(buf, "song of A1\n") == 0, "%s: A1 holds '%s'", label, buf);

    get("schwung/set_pages/page_0/xattrs.txt", buf, sizeof(buf));
    if (have_xattrs) {
        CHECK(strstr(buf, "aaaa0001 user.song-index 0") != NULL, "%s: A1 slot not saved: [%s]", label, buf);
        CHECK(strstr(buf, "aaaa0002 user.song-index 3") != NULL, "%s: A2 slot not saved: [%s]", label, buf);
        CHECK(slot_of("UserLibrary/Sets/bbbb0001") == 0, "%s: B1 slot not restored", label);
    }

    get("settings/Settings.json", buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"a\": 1, \"currentSongIndex\": 0, \"b\": 2}\n") == 0,
          "%s: Settings.json = %s", label, buf);
    get("schwung/set_pages/current_page.txt", buf, sizeof(buf));
    CHECK(strcmp(buf, "1\n") == 0, "%s: current_page = %s", label, buf);
    CHECK(!exists("schwung/set_pages/" SET_PAGES_PENDING_NAME), "%s: pending file left behind", label);
}

int main(void)
{
    snprintf(root, sizeof(root), "/tmp/test_set_page_pending_%d", (int)getpid());
    set_pages_set_root_for_test(root);

    /* Does this filesystem take user xattrs? CI's ext4 does; some container
     * overlays do not. The folder moves are checked either way. */
    reset_tree();
    {
        char p[512];
        path(p, sizeof(p), "UserLibrary/Sets");
        have_xattrs = setxattr(p, "user.probe", "1", 1, 0) == 0;
        if (!have_xattrs) printf("note: no user xattrs here; slot checks skipped\n");
    }

    /* 1. Nothing pending: nothing happens. */
    reset_tree();
    standard_pages();
    CHECK(set_pages_apply_pending() == 0, "no-pending returned non-zero");
    CHECK(exists("UserLibrary/Sets/aaaa0001"), "no-pending moved A1");

    /* 2. A clean switch 0 -> 1. */
    reset_tree();
    standard_pages();
    put("schwung/set_pages/" SET_PAGES_PENDING_NAME, "0 1 0\n");
    CHECK(set_pages_apply_pending() == 0, "clean switch failed");
    expect_switched("clean");

    /* 3. Power cut after the old page's xattrs were saved and A1 was already
     *    stashed, A2 not yet (phase 1). Resuming must NOT re-save xattrs from
     *    the half-empty Sets/, which would drop A1's slot. */
    reset_tree();
    standard_pages();
    {
        char from[512], to[512];
        path(from, sizeof(from), "UserLibrary/Sets/aaaa0001");
        path(to, sizeof(to), "schwung/set_pages/page_0/aaaa0001");
        if (rename(from, to) != 0) { perror("rename"); return 2; }
    }
    put("schwung/set_pages/page_0/xattrs.txt",
        "aaaa0001 user.song-index 0\naaaa0002 user.song-index 3\n");
    put("schwung/set_pages/" SET_PAGES_PENDING_NAME, "0 1 1\n");
    CHECK(set_pages_apply_pending() == 0, "resume from phase 1 failed");
    expect_switched("resume-1");

    /* 4. Power cut after the whole old page was stashed (phase 2). */
    reset_tree();
    standard_pages();
    {
        char cmd[800];
        snprintf(cmd, sizeof(cmd), "mv '%s/UserLibrary/Sets/'* '%s/schwung/set_pages/page_0/'", root, root);
        if (system(cmd) != 0) return 2;
    }
    put("schwung/set_pages/page_0/xattrs.txt",
        "aaaa0001 user.song-index 0\naaaa0002 user.song-index 3\n");
    put("schwung/set_pages/" SET_PAGES_PENDING_NAME, "0 1 2\n");
    CHECK(set_pages_apply_pending() == 0, "resume from phase 2 failed");
    expect_switched("resume-2");

    /* 5. An unreadable pending file is dropped and moves nothing. */
    reset_tree();
    standard_pages();
    put("schwung/set_pages/" SET_PAGES_PENDING_NAME, "garbage\n");
    CHECK(set_pages_apply_pending() == -1, "garbage pending accepted");
    CHECK(exists("UserLibrary/Sets/aaaa0001"), "garbage pending moved A1");
    CHECK(!exists("schwung/set_pages/" SET_PAGES_PENDING_NAME), "garbage pending not removed");

    /* 6. Same page twice is not a switch. */
    reset_tree();
    standard_pages();
    put("schwung/set_pages/" SET_PAGES_PENDING_NAME, "1 1 0\n");
    CHECK(set_pages_apply_pending() == -1, "same-page pending accepted");
    CHECK(exists("UserLibrary/Sets/aaaa0001"), "same-page pending moved A1");

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (system(cmd) != 0) { /* best effort */ }

    if (failures) {
        printf("FAIL: %d of %d checks -- set page pending switch\n", failures, checks);
        return 1;
    }
    printf("PASS: %d checks -- set page switch moves folders only after Move exits\n", checks);
    return 0;
}
