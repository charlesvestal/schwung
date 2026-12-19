/*
 * host_version.h - compare a module's min_host_version with the running host.
 *
 * A module may declare "min_host_version": "1.9.0" at the top level of its own
 * module.json. Every native load path asks schwung_module_needs_newer_host()
 * before it dlopens, and refuses a module that needs a newer Schwung. The
 * catalog's min_host_version only guards a catalog install; this one travels
 * with the module, so it also covers custom installs, side-loads and a host
 * downgrade that leaves newer modules on disk (#643).
 *
 * This is the ONE C version comparison. The JS twin is
 * src/shared/host_compat.mjs and the manager's is isNewerSemver in
 * schwung-manager/main.go; tests/host/test_host_version.sh runs the same
 * table through the C and JS copies.
 *
 * Header-only (static inline) so every binary that loads modules -- the chain
 * DSP, the shim and the standalone host -- gets it without a build change.
 *
 * Unknown host version (file missing, empty, "unknown") ALLOWS the load, as
 * the manager's checkHostCompat does: refusing then would strand a broken
 * install with nothing loadable.
 *
 * File I/O: reads module.json and host/version.txt. Call it only where the
 * caller already does file I/O (the module load stage), never from render.
 */
#ifndef SCHWUNG_HOST_VERSION_H
#define SCHWUNG_HOST_VERSION_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SCHWUNG_HOST_VERSION_FILE
#define SCHWUNG_HOST_VERSION_FILE "/data/UserData/schwung/host/version.txt"
#endif

#define SCHWUNG_VERSION_STR_LEN 32

/* Compare dotted versions. Returns >0 if a is newer than b, <0 if older, 0 if
 * equal. A leading 'v' is ignored, each part is its leading digits ("0-beta"
 * reads as 0) and a missing part is 0, so "1.2" == "1.2.0". Same rules as
 * compareVersions in src/shared/host_compat.mjs. */
static inline int schwung_version_cmp(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    if (*a == 'v' || *a == 'V') a++;
    if (*b == 'v' || *b == 'V') b++;
    while (*a || *b) {
        long na = 0, nb = 0;
        while (*a >= '0' && *a <= '9') { na = na * 10 + (*a - '0'); a++; }
        while (*b >= '0' && *b <= '9') { nb = nb * 10 + (*b - '0'); b++; }
        if (na != nb) return na > nb ? 1 : -1;
        while (*a && *a != '.') a++;
        while (*b && *b != '.') b++;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}

/* Copy the top-level "min_host_version" string out of module.json text.
 * Returns 1 and fills out when present and non-empty, 0 otherwise.
 *
 * Only a key at object depth 1 counts: a nested block (a boot_target, a
 * catalog-shaped example) must not be read as the module's own requirement. */
static inline int schwung_min_host_from_json(const char *json, char *out, size_t out_len)
{
    static const char key[] = "\"min_host_version\"";
    const size_t klen = sizeof(key) - 1;
    int depth = 0, in_str = 0;
    if (!json || !out || out_len == 0) return 0;
    out[0] = '\0';
    for (const char *p = json; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) { p++; continue; }
            if (*p == '"') in_str = 0;
            continue;
        }
        if (*p == '{' || *p == '[') { depth++; continue; }
        if (*p == '}' || *p == ']') { depth--; continue; }
        if (*p != '"') continue;
        if (depth == 1 && strncmp(p, key, klen) == 0) {
            const char *q = p + klen;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q != ':') { in_str = 1; continue; }
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q != '"') return 0;   /* not a string: ignore it */
            q++;
            size_t n = 0;
            while (q[n] && q[n] != '"' && n + 1 < out_len) { out[n] = q[n]; n++; }
            out[n] = '\0';
            return n > 0;
        }
        in_str = 1;   /* any other string: skip to its end */
    }
    return 0;
}

/* Read the running host's version into out. Returns 1 if it is known. */
static inline int schwung_host_version_read(const char *path, char *out, size_t out_len)
{
    if (!out || out_len == 0) return 0;
    out[0] = '\0';
    FILE *f = fopen(path ? path : SCHWUNG_HOST_VERSION_FILE, "r");
    if (!f) return 0;
    if (!fgets(out, (int)out_len, f)) out[0] = '\0';
    fclose(f);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = '\0';
    return out[0] != '\0' && strcmp(out, "unknown") != 0;
}

/* The decision, with no file I/O: 1 when min_version is set, the host version
 * is known, and min_version is newer than it. */
static inline int schwung_host_too_old(const char *min_version, const char *host_version)
{
    if (!min_version || !min_version[0]) return 0;
    if (!host_version || !host_version[0] || strcmp(host_version, "unknown") == 0) return 0;
    return schwung_version_cmp(min_version, host_version) > 0;
}

/* Does the module in module_dir need a newer host than version_file names?
 * Returns 1 when it must be refused, with the required version in need and
 * the running one in have (either may be NULL). A missing or unreadable
 * module.json is not this check's business: 0. */
static inline int schwung_module_needs_newer_host_at(const char *module_dir,
                                                     const char *version_file,
                                                     char *need, size_t need_len,
                                                     char *have, size_t have_len)
{
    char path[1024];
    char min_v[SCHWUNG_VERSION_STR_LEN];
    char host_v[SCHWUNG_VERSION_STR_LEN];
    int refuse = 0;

    if (need && need_len) need[0] = '\0';
    if (have && have_len) have[0] = '\0';
    if (!module_dir || !module_dir[0]) return 0;

    snprintf(path, sizeof(path), "%s/module.json", module_dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *json = (size > 0 && size < (1L << 20)) ? (char *)malloc((size_t)size + 1) : NULL;
    if (json) {
        size_t nr = fread(json, 1, (size_t)size, f);
        json[nr] = '\0';
    }
    fclose(f);
    if (!json) return 0;

    if (schwung_min_host_from_json(json, min_v, sizeof(min_v)) &&
        schwung_host_version_read(version_file, host_v, sizeof(host_v)) &&
        schwung_host_too_old(min_v, host_v)) {
        refuse = 1;
        if (need && need_len) snprintf(need, need_len, "%s", min_v);
        if (have && have_len) snprintf(have, have_len, "%s", host_v);
    }
    free(json);
    return refuse;
}

static inline int schwung_module_needs_newer_host(const char *module_dir,
                                                  char *need, size_t need_len,
                                                  char *have, size_t have_len)
{
    return schwung_module_needs_newer_host_at(module_dir, NULL, need, need_len,
                                              have, have_len);
}

/* The same, for a caller that holds a path to the module's .so rather than its
 * directory (Master FX, send FX, overtake DSP). */
static inline int schwung_dsp_needs_newer_host(const char *dsp_path,
                                               char *need, size_t need_len,
                                               char *have, size_t have_len)
{
    char dir[1024];
    if (!dsp_path) return 0;
    snprintf(dir, sizeof(dir), "%s", dsp_path);
    char *slash = strrchr(dir, '/');
    if (!slash) return 0;
    *slash = '\0';
    return schwung_module_needs_newer_host(dir, need, need_len, have, have_len);
}

#endif /* SCHWUNG_HOST_VERSION_H */
