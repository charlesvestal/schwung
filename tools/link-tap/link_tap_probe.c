/*
 * link_tap_probe -- can Schwung read Move's tracks straight from memory?
 *
 * Move publishes each track over Link Audio. Inside MoveOriginal, the audio
 * thread first COMMITS each block to an in-process queue (Ableton's public
 * Link library: link_audio/Sink.hpp, Queue.hpp) and a network thread sends it
 * later. This probe answers the two questions that decide whether Schwung can
 * read those queues instead of taking the 11-20 ms trip through the network:
 *
 *   1. LAYOUT  Do the queues exist in this firmware in the public shape?
 *   2. TIMING  When Move has written a block of its mix to the mailbox, has it
 *              already committed the SAME block of every track?
 *
 * READ ONLY. It runs as its own process and only ever calls
 * process_vm_readv() on MoveOriginal: no injection, no ptrace stop, no write,
 * nothing installed. It runs SCHED_OTHER, niced, off core 3.
 *
 *   link_tap_probe [--seconds N] [--pid P] [--out DIR] [--mailbox ADDR]
 *
 * Play a busy set with nothing loaded in Schwung's slots and Move->Schwung
 * OFF, so the mailbox holds Move's own mix. Files go to DIR (never /tmp).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <math.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define FRAMES      128
#define BLOCK       (FRAMES * 2)          /* int16 samples in a stereo block */
#define AUDIO_OUT   256                   /* mailbox offset, docs/SPI_PROTOCOL.md */
#define MAX_Q       16
#define MAX_SLOTS   1026
#define MAX_RANGE   512
#define LAG_MIN     (-1024)               /* frames; mailbox older than newest commit */
#define LAG_MAX     (512)                 /* mailbox AHEAD of newest commit */

static pid_t pid;
static FILE *rep;

static void say(const char *f, ...)
{
    va_list a;
    va_start(a, f); vprintf(f, a); va_end(a); fflush(stdout);
    if (rep) { va_start(a, f); vfprintf(rep, f, a); va_end(a); fflush(rep); }
}

static int rd(uint64_t addr, void *buf, size_t n)
{
    struct iovec l = { buf, n }, r = { (void *)(uintptr_t)addr, n };
    return process_vm_readv(pid, &l, 1, &r, 1, 0) == (ssize_t)n ? 0 : -1;
}

/* ---- finding the process and its memory -------------------------------- */

typedef struct { uint64_t lo, hi; } range_t;
static range_t R[MAX_RANGE];
static int nR;
static uint64_t shim_base;
static char shim_path[512];

static pid_t find_move(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    pid_t best = 0;
    while (d && (e = readdir(d))) {
        pid_t p = atoi(e->d_name);
        char path[64], line[512];
        if (p <= 0 || p == getpid()) continue;
        snprintf(path, sizeof path, "/proc/%d/maps", p);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int hit = 0;
        while (!hit && fgets(line, sizeof line, f)) hit = strstr(line, "/MoveOriginal") != NULL;
        fclose(f);
        /* A fork-parallel module's children map it too; the parent is oldest. */
        if (hit && (!best || p < best)) best = p;
    }
    if (d) closedir(d);
    return best;
}

static int read_maps(void)
{
    char path[64], line[700];
    snprintf(path, sizeof path, "/proc/%d/maps", pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    nR = 0; shim_base = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b; char perm[8], name[512] = "";
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %511s", &a, &b, perm, name) < 3) continue;
        if (!shim_base && strstr(name, "schwung-shim.so")) {
            shim_base = a; snprintf(shim_path, sizeof shim_path, "%s", name);
        }
        if (perm[0] != 'r' || perm[1] != 'w' || perm[3] == 's') continue;
        if (name[0] && strcmp(name, "[heap]")) continue;   /* anonymous + heap */
        if (nR < MAX_RANGE) { R[nR].lo = a; R[nR].hi = b; nR++; }
    }
    fclose(f);
    return nR ? 0 : -1;
}

static int in_heap(uint64_t a, size_t n)
{
    for (int i = 0; i < nR; i++) if (a >= R[i].lo && a + n <= R[i].hi) return 1;
    return 0;
}

/* The shim exports `global_mmap_addr`, the buffer Move writes its mix into. */
static uint64_t find_mailbox(void)
{
    if (!shim_base) return 0;
    char p[600];
    snprintf(p, sizeof p, "/proc/%d/root%s", pid, shim_path);
    FILE *f = fopen(p, "r");
    if (!f) f = fopen(shim_path, "r");
    if (!f) return 0;
    uint64_t val = 0;
    Elf64_Ehdr eh; Elf64_Shdr *sh = NULL; Elf64_Sym *sy = NULL; char *st = NULL;
    if (fread(&eh, sizeof eh, 1, f) != 1 || memcmp(eh.e_ident, ELFMAG, SELFMAG)) goto out;
    sh = calloc(eh.e_shnum, sizeof *sh);
    fseek(f, (long)eh.e_shoff, SEEK_SET);
    if (!sh || fread(sh, sizeof *sh, eh.e_shnum, f) != eh.e_shnum) goto out;
    for (int i = 0; i < eh.e_shnum && !val; i++) {
        if (sh[i].sh_type != SHT_DYNSYM) continue;
        Elf64_Shdr *s = &sh[sh[i].sh_link];
        sy = malloc(sh[i].sh_size); st = malloc(s->sh_size);
        if (!sy || !st) goto out;
        fseek(f, (long)sh[i].sh_offset, SEEK_SET);
        if (fread(sy, 1, sh[i].sh_size, f) != sh[i].sh_size) goto out;
        fseek(f, (long)s->sh_offset, SEEK_SET);
        if (fread(st, 1, s->sh_size, f) != s->sh_size) goto out;
        for (size_t k = 0; k < sh[i].sh_size / sizeof *sy; k++)
            if (sy[k].st_name < s->sh_size && !strcmp(st + sy[k].st_name, "global_mmap_addr")) {
                val = shim_base + sy[k].st_value; break;
            }
    }
out:
    free(sh); free(sy); free(st); fclose(f);
    uint64_t mb = 0;
    return val && !rd(val, &mb, 8) ? mb : 0;
}

/* ---- finding the queues by shape --------------------------------------- */

/* Buffer<int16_t>: u32 rate, channels, frames; vector<int16_t> at +16;
 * beats at +40. Queue::Impl: vector<unique_ptr<Buffer>>, then four indices
 * (writer begin/end, reader begin/end). Both are the public headers' order. */
typedef struct {
    uint64_t impl, slots[MAX_SLOTS];
    uint32_t n;
    char     name[64];
    uint64_t last;       /* writer-begin index last seen */
    uint64_t total;      /* blocks committed since capture began */
    int16_t *pcm;        /* blocks in commit order */
    uint32_t cap, rate, ch, frames, odd, gap;
    int64_t  beat;
} q_t;
static q_t Q[MAX_Q];
static int nQ;

typedef struct { uint32_t rate, ch, frames, pad; uint64_t b, e, c; int64_t beat; } buf_hdr;

static int is_buf(uint64_t p)
{
    buf_hdr h;
    if ((p & 7) || !in_heap(p, sizeof h) || rd(p, &h, sizeof h)) return 0;
    uint64_t n = h.e - h.b;
    return h.e > h.b && h.e <= h.c && !(n & 1) && n >= 256 && n <= 65536 && in_heap(h.b, n);
}

static void find_name(q_t *q);

static void scan(void)
{
    const size_t CH = 1u << 20, OV = 64;
    uint8_t *m = malloc(CH + OV);
    uint64_t bytes = 0, candidates = 0;
    if (!m) return;
    for (int r = 0; r < nR; r++)
        for (uint64_t a = R[r].lo; a < R[r].hi; a += CH) {
            size_t n = R[r].hi - a > CH + OV ? CH + OV : (size_t)(R[r].hi - a);
            if (n < 56 || rd(a, m, n)) continue;
            bytes += n;
            uint64_t *w = (uint64_t *)m;
            size_t stop = n > CH ? CH / 8 : (n - 56) / 8 + 1;
            for (size_t i = 0; i < stop; i++) {
                uint64_t b = w[i], e = w[i + 1], c = w[i + 2];
                if (e <= b || c < e || (b & 7) || (e - b) % 8) continue;
                uint64_t cnt = (e - b) / 8;
                if (cnt < 10 || cnt > MAX_SLOTS) continue;
                if (w[i + 3] >= cnt || w[i + 4] >= cnt || w[i + 5] >= cnt || w[i + 6] >= cnt) continue;
                if (!in_heap(b, cnt * 8)) continue;
                uint64_t s[MAX_SLOTS];
                if (rd(b, s, cnt * 8) || !is_buf(s[0]) || !is_buf(s[cnt - 1])) continue;
                candidates++;
                int ok = 1;
                for (uint64_t k = 1; ok && k + 1 < cnt; k++) ok = is_buf(s[k]);
                if (!ok || nQ >= MAX_Q) continue;
                q_t *q = &Q[nQ++];
                q->impl = a + i * 8; q->n = (uint32_t)cnt; memcpy(q->slots, s, cnt * 8);
            }
        }
    free(m);
    say("scanned %.1f MB of Move's memory: %llu candidate(s), %d queue(s)\n",
        bytes / 1048576.0, (unsigned long long)candidates, nQ);
    for (int i = 0; i < nQ; i++) find_name(&Q[i]);
}

/* A Sink holds {string name; mutex; ...; shared_ptr<Impl>}. Find a pointer to
 * the Impl and look back for a short printable std::string (either library's
 * layout: a pointer+length, or characters stored in place). */
static void find_name(q_t *q)
{
    const size_t CH = 1u << 20;
    uint8_t *m = malloc(CH);
    snprintf(q->name, sizeof q->name, "?");
    for (int r = 0; m && r < nR; r++)
        for (uint64_t a = R[r].lo; a < R[r].hi; a += CH) {
            size_t n = R[r].hi - a > CH ? CH : (size_t)(R[r].hi - a);
            if (rd(a, m, n)) continue;
            for (size_t i = 0; i + 8 <= n; i += 8) {
                if (*(uint64_t *)(m + i) != q->impl) continue;
                uint8_t back[192];
                uint64_t from = a + i - sizeof back;
                if (rd(from, back, sizeof back)) continue;
                for (int k = 0; k + 8 <= (int)sizeof back; k += 1) {
                    int L = 0;
                    while (k + L < (int)sizeof back && L < 60 && back[k + L] >= 32 && back[k + L] < 127) L++;
                    if (L >= 4 && L < 60 && (!strncmp((char *)back + k, "Main", 4) ||
                                    (back[k] >= '0' && back[k] <= '9' && memchr(back + k, '-', L)))) {
                        memcpy(q->name, back + k, L); q->name[L] = 0; free(m); return;
                    }
                }
            }
        }
    free(m);
}

/* ---- capture ------------------------------------------------------------ */

static double now(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

/* Take every block committed since the last look. The queue keeps ~128 of
 * them (about 370 ms), so a late poll loses nothing. */
static void drain(q_t *q)
{
    uint64_t w;
    if (rd(q->impl + 24, &w, 8) || w >= q->n) return;
    while (q->last != w) {
        /* writer-begin is the slot being filled next, so `last` has just been
         * released: it holds a finished block. */
        buf_hdr h; int16_t s[BLOCK] = {0};
        if (!rd(q->slots[q->last], &h, sizeof h)) {
            q->rate = h.rate; q->ch = h.ch; q->frames = h.frames;
            if (h.frames != FRAMES || h.ch < 1 || h.ch > 2) q->odd++;
            else if (h.ch == 2) { if (rd(h.b, s, sizeof s)) q->odd++; }
            else {
                int16_t mono[FRAMES];
                if (rd(h.b, mono, sizeof mono)) q->odd++;
                else for (int i = 0; i < FRAMES; i++) s[2 * i] = s[2 * i + 1] = mono[i];
            }
            if (q->total && h.beat < q->beat) q->gap++;
            q->beat = h.beat;
        }
        if (q->total < q->cap) memcpy(q->pcm + q->total * BLOCK, s, sizeof s);
        q->total++;
        q->last = (q->last + 1) % q->n;
    }
}

typedef struct { int16_t s[BLOCK]; uint32_t at[MAX_Q]; } shot_t;

static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* For each mailbox block: where in the tracks' sum does it sit, relative to
 * the newest block committed when we saw it? 0 = the very same block. */
static void timing(shot_t *S, uint32_t nS, uint32_t cap)
{
    uint32_t blocks = cap;
    for (int i = 0; i < nQ; i++)
        if (strncmp(Q[i].name, "Main", 4) && Q[i].total && Q[i].total < blocks) blocks = (uint32_t)Q[i].total;
    int *lag = malloc(nS * sizeof *lag);
    double *res = malloc(nS * sizeof *res);
    float *sum = calloc((size_t)blocks * FRAMES, sizeof *sum);
    uint32_t used = 0, quiet = 0, weak = 0;
    if (!lag || !res || !sum) return;
    /* Tracks start on the same frame only if they are read together, so index
     * each by its own count at the moment of the shot: `at` handles it. */
    int ref = -1;
    for (int i = 0; i < nQ; i++) if (strncmp(Q[i].name, "Main", 4) && Q[i].total) { ref = i; break; }
    if (ref < 0) return;
    for (int i = 0; i < nQ; i++) {
        if (!strncmp(Q[i].name, "Main", 4) || !Q[i].total) continue;
        long off = 0;                           /* constant start offset vs ref */
        for (uint32_t k = 0; k < nS; k++) off += (long)S[k].at[i] - (long)S[k].at[ref];
        off = lround((double)off / nS);
        for (long f = 0; f < (long)blocks * FRAMES; f++) {
            long g = f + off * FRAMES;
            if (g >= 0 && g < (long)blocks * FRAMES)
                sum[f] += 0.5f * (Q[i].pcm[2 * g] + Q[i].pcm[2 * g + 1]);
        }
    }
    for (uint32_t k = 0; k < nS; k += (nS > 600 ? nS / 600 : 1)) {
        float x[FRAMES]; double xx = 0;
        for (int i = 0; i < FRAMES; i++) { x[i] = 0.5f * (S[k].s[2 * i] + S[k].s[2 * i + 1]); xx += x[i] * x[i]; }
        if (sqrt(xx / FRAMES) < 30) { quiet++; continue; }
        long base = ((long)S[k].at[ref] - 1) * FRAMES;
        double best = -2; int bl = 0;
        for (int L = LAG_MIN; L <= LAG_MAX; L++) {
            long p = base + L;
            if (p < 0 || p + FRAMES > (long)blocks * FRAMES) continue;
            double xy = 0, yy = 1e-9;
            for (int i = 0; i < FRAMES; i++) { xy += x[i] * sum[p + i]; yy += (double)sum[p + i] * sum[p + i]; }
            double c = xy / sqrt(xx * yy);
            if (c > best) { best = c; bl = L; }
        }
        if (best < 0.9) { weak++; continue; }
        lag[used] = bl; res[used] = best; used++;
    }
    say("\nTIMING\n  mailbox blocks compared: %u (skipped %u quiet, %u that matched no track mix)\n", used, quiet, weak);
    if (used < 20) {
        say("  VERDICT: UNKNOWN. Play something louder and busier, with empty Schwung slots and Move->Schwung off.\n");
        return;
    }
    int *sorted = malloc(used * sizeof *sorted);
    memcpy(sorted, lag, used * sizeof *lag);
    qsort(sorted, used, sizeof *sorted, cmp_int);
    int med = sorted[used / 2]; uint32_t same = 0; double c = 0;
    for (uint32_t i = 0; i < used; i++) { same += lag[i] == med; c += res[i]; }
    say("  offset: %d frames (%.2f ms) in %.1f%% of blocks; range %d..%d; mean match %.4f\n",
        med, med / 44.1, 100.0 * same / used, sorted[0], sorted[used - 1], c / used);
    if (sorted[used * 95 / 100] > 0)
        say("  VERDICT: LATE. Some track blocks are committed after Move writes its mix.\n");
    else if (med == 0)
        say("  VERDICT: SAME BLOCK. The tracks are ready when Move's mix is: no added delay.\n");
    else
        say("  VERDICT: EARLY. The tracks are ready %d frames before Move's mix plays them;\n"
            "           holding them that long lines them up exactly.\n", -med);
    free(sorted); free(lag); free(res); free(sum);
}

static void save(const char *dir, const char *name, const void *d, size_t n)
{
    char p[700];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    if (!f) { say("could not write %s: %s\n", p, strerror(errno)); return; }
    if (fwrite(d, 1, n, f) != n) say("short write: %s\n", p);
    fclose(f);
}

int main(int argc, char **argv)
{
    int seconds = 10;
    const char *dir = "/data/UserData/schwung/link-tap";
    uint64_t mailbox = 0;
    for (int i = 1; i < argc; i++) {
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(argv[i], "--seconds")) { seconds = atoi(v); i++; }
        else if (!strcmp(argv[i], "--pid")) { pid = atoi(v); i++; }
        else if (!strcmp(argv[i], "--out")) { dir = v; i++; }
        else if (!strcmp(argv[i], "--mailbox")) { mailbox = strtoull(v, NULL, 0); i++; }
        else { fprintf(stderr, "usage: %s [--seconds N] [--pid P] [--out DIR] [--mailbox ADDR]\n", argv[0]); return 2; }
    }
    if (seconds < 1 || seconds > 60) seconds = 10;
    cpu_set_t cs; CPU_ZERO(&cs);
    for (int i = 0; i < 3; i++) CPU_SET(i, &cs);
    sched_setaffinity(0, sizeof cs, &cs);              /* core 3 is the SPI thread's */
    setpriority(PRIO_PROCESS, 0, 5);
    mkdir(dir, 0755);
    char p[700]; snprintf(p, sizeof p, "%s/report.txt", dir);
    rep = fopen(p, "w");

    if (!pid) pid = find_move();
    if (!pid) { say("Move is not running (no MoveOriginal process found).\n"); return 1; }
    if (read_maps()) { say("cannot read Move's memory map (pid %d): %s\n", pid, strerror(errno)); return 1; }
    uint64_t t;
    if (rd(R[0].lo, &t, 8)) {
        say("cannot read Move's memory (pid %d): %s. Run this as root.\n", pid, strerror(errno));
        return 1;
    }
    say("link_tap_probe: MoveOriginal pid %d, %d memory ranges\n", pid, nR);
    double t0 = now();
    scan();
    say("scan took %.1f s\n\nLAYOUT\n", now() - t0);
    if (!nQ) {
        say("  VERDICT: NOT FOUND. This firmware does not keep its Link Audio queues in the public shape,\n"
            "           or Link Audio is off. Nothing was changed.\n");
        return 3;
    }
    if (!mailbox) mailbox = find_mailbox();
    uint32_t cap = (uint32_t)(seconds * 345 + 200);
    for (int i = 0; i < nQ; i++) {
        Q[i].cap = cap; Q[i].pcm = calloc(cap, BLOCK * 2);
        if (!Q[i].pcm || rd(Q[i].impl + 24, &Q[i].last, 8)) { say("out of memory\n"); return 1; }
    }
    shot_t *S = calloc(cap, sizeof *S);
    uint32_t nS = 0;
    int16_t cur[BLOCK], prev[BLOCK] = {0}, taken[BLOCK] = {0};
    if (!S) return 1;
    t0 = now();
    double tick = t0, worst = 0;
    while (now() - t0 < seconds) {
        /* mailbox FIRST, then the queues, then the mailbox again: a shot counts
         * only if it held still across the look, so `at` is what was committed
         * no later than ~the instant the mix was seen. */
        int got = mailbox && !rd(mailbox + AUDIO_OUT, cur, sizeof cur) && !memcmp(cur, prev, sizeof cur) &&
                  memcmp(cur, taken, sizeof cur);
        for (int i = 0; i < nQ; i++) drain(&Q[i]);
        if (got && nS < cap) {
            memcpy(S[nS].s, cur, sizeof cur);
            for (int i = 0; i < nQ; i++) S[nS].at[i] = (uint32_t)Q[i].total;
            nS++; memcpy(taken, cur, sizeof cur);
        }
        memcpy(prev, cur, sizeof cur);
        double n = now(); if (n - tick > worst) worst = n - tick; tick = n;
        struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL);
    }
    double dur = now() - t0;
    int live = 0;
    for (int i = 0; i < nQ; i++) {
        q_t *q = &Q[i];
        double e = 0; uint64_t n = q->total < q->cap ? q->total : q->cap;
        for (uint64_t k = 0; k < n * BLOCK; k++) e += (double)q->pcm[k] * q->pcm[k];
        say("  %-12s %3u slots  %6.1f blocks/s  %u Hz, %u ch, %u frames  level %6.1f dB  odd %u  backwards %u\n",
            q->name, q->n - 2, q->total / dur, q->rate, q->ch, q->frames,
            n ? 10 * log10(e / (n * BLOCK) / 1073741824.0 + 1e-12) : -120.0, q->odd, q->gap);
        live += q->total > 0;
        char nm[96]; snprintf(nm, sizeof nm, "queue%d_%s.pcm", i, q->name);
        for (char *c = nm; *c; c++) if (*c == '/' || *c == ' ' || *c == '?') *c = '_';
        save(dir, nm, q->pcm, n * BLOCK * 2);
    }
    if (!live)
        say("  VERDICT: FOUND BUT IDLE. The queues exist and nothing is being committed. Is Schwung's\n"
            "           Link Audio on? A queue fills only while something is subscribed.\n");
    else
        say("  VERDICT: FOUND. %d of %d queues are being filled.\n", live, nQ);
    say("  longest gap between looks: %.1f ms\n", worst * 1000);
    if (!mailbox) say("\nTIMING\n  VERDICT: UNKNOWN. Schwung's shim was not found, so Move's own mix could not be read.\n");
    else if (live) {
        int16_t *mb = malloc((size_t)nS * BLOCK * 2 + 1);
        for (uint32_t k = 0; mb && k < nS; k++) memcpy(mb + (size_t)k * BLOCK, S[k].s, BLOCK * 2);
        if (mb) save(dir, "mailbox.pcm", mb, (size_t)nS * BLOCK * 2);
        free(mb);
        if (nS) timing(S, nS, cap); else say("\nTIMING\n  VERDICT: UNKNOWN. Move's mix never changed: is it playing?\n");
    }
    say("\nreport and audio (s16le, stereo, 44100) are in %s\n", dir);
    if (rep) fclose(rep);
    return 0;
}
