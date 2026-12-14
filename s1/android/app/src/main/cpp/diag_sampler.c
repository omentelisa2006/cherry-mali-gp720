/* diag_sampler.c: the diagnostic build only (-DNX_DIAG=1). Once a second it writes one "[diag]" line into the run log (MiB unless stated).
 * Read-only: /proc reads, plus the exported accessors nxhost_diag_counts / nxhost_diag_join / nxhost_diag_fileback_line (no state is changed).
 * No lock is held across a read, nothing is allocated in the loop, and a failed read prints n/a: the game is never stopped by this file.
 * Started by Native.start once the run log is open; stopped by host_thread before _exit. */
#define _GNU_SOURCE 1
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include "diag_sampler.h"

#define DIAG_PERIOD_MS 1000
#define DIAG_STEP_MS 100

/* exported by libnxhost (libnxhost.map exports nxhost_*): weak, so a build without them still links and runs (the fields read n/a) */
extern void nxhost_diag_counts(uint64_t *rel_live, uint64_t *rel_whole) __attribute__((weak));
extern int nxhost_diag_join(uint64_t *cap, uint64_t *avail, uint64_t *reserve, int *pressed) __attribute__((weak));
extern int nxhost_diag_fileback_line(char *b, size_t n) __attribute__((weak));

static _Atomic int g_stop;
static int g_fd = -1;
static pthread_t g_thr;
static int g_running;
static uint64_t g_t0_ms;

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* A /proc file into b, NUL-terminated. 0 when it cannot be read */
static size_t slurp(const char *path, char *b, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t r = read(fd, b, n - 1);
    close(fd);
    if (r <= 0) return 0;
    b[r] = 0;
    return (size_t)r;
}

/* The text after key where key starts a line (so "Cached:" does not match "SwapCached:"), or NULL */
static const char *line_of(const char *b, const char *key) {
    size_t k = strlen(key);
    for (const char *p = b; p && *p;) {
        if ((p == b || p[-1] == '\n') && !strncmp(p, key, k)) return p + k;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

/* The integer after key (a "Key:   123 kB" line); 0 when the key is not there */
static int field(const char *b, const char *key, long long *v) {
    const char *p = line_of(b, key);
    if (!p) return 0;
    while (*p == ' ' || *p == '\t') p++;
    char *e;
    long long x = strtoll(p, &e, 10);
    if (e == p) return 0;
    *v = x;
    return 1;
}

/* append to line (capacity cap, passed in: sizeof of a pointer is not the buffer size) without ever writing past cap */
#define APP(...) do { if (o + 1 < cap) { size_t room_ = cap - o; int k_ = snprintf(line + o, room_, __VA_ARGS__); if (k_ > 0) o += ((size_t)k_ < room_ ? (size_t)k_ : room_ - 1); } } while (0)

static void mem_fields(char *line, size_t cap, size_t *o_p) {
    static const char *keys[] = {"MemTotal:", "MemAvailable:", "Cached:", "Active(file):", "Inactive(file):", "SwapFree:"};
    static const char *names[] = {"MemTotalMiB", "MemAvailMiB", "CachedMiB", "ActiveFileMiB", "InactiveFileMiB", "SwapFreeMiB"};
    size_t o = *o_p;
    char b[4096];   /* a full /proc/meminfo is about 1.5 KB; 2 KB could cut off the last keys */
    if (!slurp("/proc/meminfo", b, sizeof b)) { APP(" meminfo=n/a"); *o_p = o; return; }
    for (int i = 0; i < 6; i++) {
        long long v;
        if (field(b, keys[i], &v)) APP(" %s=%lld", names[i], v / 1024); else APP(" %s=n/a", names[i]);
    }
    *o_p = o;
}

static void psi_avg(const char *b, const char *kind, double *out) {
    const char *p = line_of(b, kind);
    if (!p) return;
    p = strstr(p, "avg10=");
    if (!p) return;
    char *e;
    double v = strtod(p + 6, &e);
    if (e != p + 6) *out = v;
}

static void rss_fields(char *line, size_t cap, size_t *o_p) {
    size_t o = *o_p;
    char b[4096];
    long long a = -1, s = -1;
    if (!slurp("/proc/self/status", b, sizeof b)) { APP(" rss=n/a"); *o_p = o; return; }
    if (field(b, "RssAnon:", &a)) APP(" RssAnonMiB=%lld", a / 1024); else APP(" RssAnonMiB=n/a");
    if (field(b, "RssShmem:", &s)) APP(" RssShmemMiB=%lld", s / 1024); else APP(" RssShmemMiB=n/a");
    *o_p = o;
}

static void sample(void) {
    char line[1024];
    size_t o = 0;
    size_t cap = sizeof line;   /* the capacity APP checks against: line is an array here, so sizeof is its size */
    uint64_t now = mono_ms() - g_t0_ms;
    APP("[diag] t=%llu.%03llu", (unsigned long long)(now / 1000), (unsigned long long)(now % 1000));

    mem_fields(line, cap, &o);

    char b[256];
    if (slurp("/proc/pressure/memory", b, sizeof b)) {
        double s10 = -1, f10 = -1;
        psi_avg(b, "some ", &s10);
        psi_avg(b, "full ", &f10);
        APP(" psi_some10=%.2f psi_full10=%.2f", s10, f10);
    } else {
        APP(" psi=n/a");
    }

    rss_fields(line, cap, &o);

    if (nxhost_diag_counts) {
        uint64_t live = 0, whole = 0;
        nxhost_diag_counts(&live, &whole);
        APP(" giveback_live=%llu giveback_whole=%llu", (unsigned long long)live, (unsigned long long)whole);
    } else {
        APP(" giveback=n/a");
    }

    if (nxhost_diag_join) {
        uint64_t jcap = 0, av = 0, rs = 0;   /* not "cap": that name is the buffer capacity */
        int pr = 0;
        if (nxhost_diag_join(&jcap, &av, &rs, &pr))
            APP(" join_cap_MiB=%llu join_avail_MiB=%llu join_reserve_MiB=%llu join_pressed=%d",
                (unsigned long long)(jcap >> 20), (unsigned long long)(av >> 20), (unsigned long long)(rs >> 20), pr);
        else
            APP(" join=not_yet");
    } else {
        APP(" join=n/a");
    }

    if (nxhost_diag_fileback_line) {
        char fb[420];
        if (nxhost_diag_fileback_line(fb, sizeof fb)) APP(" fileback[%s]", fb);
        else APP(" fileback=none");
    } else {
        APP(" fileback=n/a");
    }

    if (o < cap - 1) line[o++] = '\n';
    if (g_fd >= 0) { ssize_t w = write(g_fd, line, o); (void)w; }
}

static void *loop(void *p) {
    (void)p;
    prctl(PR_SET_NAME, "nxdiag");
    while (!atomic_load(&g_stop)) {
        sample();
        for (int i = 0; i < DIAG_PERIOD_MS / DIAG_STEP_MS && !atomic_load(&g_stop); i++) {
            struct timespec ts = {0, DIAG_STEP_MS * 1000000L};
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

int diag_start(int log_fd) {
    if (g_running || log_fd < 0) return 0;
    g_fd = log_fd;
    g_t0_ms = mono_ms();
    atomic_store(&g_stop, 0);
    const char *hdr = "[diag] DIAGNOSTIC BUILD of Cherry Native 1.1.3-349: 1 Hz memory sampler on (not the normal build)\n";
    { ssize_t w = write(g_fd, hdr, strlen(hdr)); (void)w; }
    if (pthread_create(&g_thr, NULL, loop, NULL)) {
        const char *e = "[diag] sampler not started: the game runs without it\n";
        ssize_t w = write(g_fd, e, strlen(e)); (void)w;
        return -1;
    }
    g_running = 1;
    return 0;
}

void diag_stop(void) {
    if (!g_running) return;
    atomic_store(&g_stop, 1);
    pthread_join(g_thr, NULL);
    g_running = 0;
}
