/*
 * test_host_version.c - the C half of the min_host_version check (#643).
 *
 *   1. schwung_version_cmp over the shared table host_version_cases.txt,
 *      which tests/host/test_host_version.mjs runs through the JS copy;
 *   2. schwung_min_host_from_json reads ONLY a top-level key;
 *   3. schwung_module_needs_newer_host_at against real files: refuses a
 *      module needing a newer host, allows equal / older / absent, and is
 *      permissive when the host version is unknown.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "host_version.h"

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int sign(int v) { return v > 0 ? 1 : (v < 0 ? -1 : 0); }

static void test_table(const char *path)
{
    FILE *f = fopen(path, "r");
    CHECK(f != NULL, "cannot open %s", path);
    if (!f) return;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        char a[64], b[64];
        int want;
        if (line[0] == '#' || line[0] == '\n') continue;
        if (sscanf(line, "%63s %63s %d", a, b, &want) != 3) continue;
        const char *pa = strcmp(a, "-") == 0 ? "" : a;
        const char *pb = strcmp(b, "-") == 0 ? "" : b;
        int got = sign(schwung_version_cmp(pa, pb));
        CHECK(got == want, "cmp(\"%s\", \"%s\") = %d, want %d", pa, pb, got, want);
        n++;
    }
    fclose(f);
    CHECK(n >= 15, "table too short: %d cases", n);
}

static void test_json(void)
{
    char out[32];
    CHECK(schwung_min_host_from_json("{\"id\":\"x\",\"min_host_version\":\"1.9.0\"}", out, sizeof out)
          && strcmp(out, "1.9.0") == 0, "top-level key not read: '%s'", out);
    CHECK(schwung_min_host_from_json("{ \"min_host_version\" :  \"v2.0.1\" , \"a\":1}", out, sizeof out)
          && strcmp(out, "v2.0.1") == 0, "spaced key not read: '%s'", out);
    /* nested only: not the module's requirement */
    CHECK(!schwung_min_host_from_json(
              "{\"id\":\"x\",\"boot_target\":{\"min_host_version\":\"9.0.0\"}}", out, sizeof out),
          "nested key was read as top-level");
    /* nested first, top-level after */
    CHECK(schwung_min_host_from_json(
              "{\"example\":[{\"min_host_version\":\"9.0.0\"}],\"min_host_version\":\"1.2.3\"}",
              out, sizeof out) && strcmp(out, "1.2.3") == 0, "wrong key chosen: '%s'", out);
    /* the key text inside a string value does not count */
    CHECK(!schwung_min_host_from_json(
              "{\"description\":\"set \\\"min_host_version\\\": \\\"9.0.0\\\"\"}", out, sizeof out),
          "key inside a string value was read");
    CHECK(!schwung_min_host_from_json("{\"id\":\"x\"}", out, sizeof out), "absent key read");
    CHECK(!schwung_min_host_from_json("{\"min_host_version\":\"\"}", out, sizeof out), "empty value read");
    CHECK(!schwung_min_host_from_json("{\"min_host_version\":2}", out, sizeof out), "number value read");
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs(text, f);
    fclose(f);
}

static void test_files(void)
{
    char root[] = "/tmp/test_host_version_XXXXXX";
    const char *tmp = getenv("TMPDIR");
    char rootbuf[512];
    if (tmp && tmp[0]) {
        snprintf(rootbuf, sizeof rootbuf, "%s/test_host_version_XXXXXX", tmp);
    } else {
        snprintf(rootbuf, sizeof rootbuf, "%s", root);
    }
    if (!mkdtemp(rootbuf)) { perror("mkdtemp"); exit(1); }

    char ver[600], mod[600], mj[700], need[32], have[32];
    snprintf(ver, sizeof ver, "%s/version.txt", rootbuf);
    snprintf(mod, sizeof mod, "%s/mod", rootbuf);
    snprintf(mj, sizeof mj, "%s/module.json", mod);
    mkdir(mod, 0755);

    write_file(ver, "1.9.4\n");

    write_file(mj, "{\"id\":\"m\",\"min_host_version\":\"1.10.0\"}");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, need, sizeof need, have, sizeof have) == 1,
          "1.10.0 on 1.9.4 was not refused");
    CHECK(strcmp(need, "1.10.0") == 0 && strcmp(have, "1.9.4") == 0,
          "reported need='%s' have='%s'", need, have);

    write_file(mj, "{\"id\":\"m\",\"min_host_version\":\"1.9.4\"}");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, need, sizeof need, have, sizeof have) == 0,
          "equal version refused");
    write_file(mj, "{\"id\":\"m\",\"min_host_version\":\"1.2.0\"}");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, NULL, 0, NULL, 0) == 0, "older version refused");
    write_file(mj, "{\"id\":\"m\"}");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, NULL, 0, NULL, 0) == 0, "no field refused");

    /* unknown host: permissive */
    write_file(mj, "{\"id\":\"m\",\"min_host_version\":\"99.0.0\"}");
    write_file(ver, "unknown\n");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, NULL, 0, NULL, 0) == 0, "unknown host refused");
    write_file(ver, "");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, NULL, 0, NULL, 0) == 0, "empty host refused");
    unlink(ver);
    CHECK(schwung_module_needs_newer_host_at(mod, ver, NULL, 0, NULL, 0) == 0, "missing version.txt refused");

    /* no module.json: not this check's business */
    unlink(mj);
    write_file(ver, "1.0.0\n");
    CHECK(schwung_module_needs_newer_host_at(mod, ver, NULL, 0, NULL, 0) == 0, "missing module.json refused");

    unlink(ver);
    rmdir(mod);
    rmdir(rootbuf);
}

int main(int argc, char **argv)
{
    test_table(argc > 1 ? argv[1] : "host_version_cases.txt");
    test_json();
    test_files();
    if (failures) {
        fprintf(stderr, "test_host_version: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_host_version: OK\n");
    return 0;
}
