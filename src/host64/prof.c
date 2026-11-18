// DX64_PROF=<seconds>: counts host calls and Objective-C sends by name and
// prints the busiest ones of each interval to the log.
#include "x64.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PROF_SLOTS 8192
struct pent {
    _Atomic(const char *) name;
    _Atomic uint64_t n, last;
};
static struct pent tab[PROF_SLOTS];
int g_prof;

// Frame pacing: the call named by DX64_PROF_FRAME (default _CGLFlushDrawable,
// the swap thread's present) marks frame boundaries.
static const char *g_frame_name = "_CGLFlushDrawable";
static _Atomic(const char *) g_frame_ptr;
static _Atomic uint64_t f_last, f_n, f_sum, f_max, f_33, f_50, f_100;

_Atomic uint64_t g_frames_total; // frames presented since start (input.c paces playback by it)

void frame_mark(void) {
    atomic_fetch_add(&g_frames_total, 1);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t prev = atomic_exchange(&f_last, now);
    if (!prev)
        return;
    uint64_t d = now - prev;
    if (d > 2000000000ull)
        return; // paused
    extern void spikes_frame(uint64_t, uint64_t);
    spikes_frame(prev, now);
    extern void input_frame(uint64_t);
    input_frame(d);
    atomic_fetch_add(&f_n, 1);
    atomic_fetch_add(&f_sum, d);
    uint64_t m = atomic_load(&f_max);
    while (d > m && !atomic_compare_exchange_weak(&f_max, &m, d))
        ;
    if (d > 33000000)
        atomic_fetch_add(&f_33, 1);
    if (d > 50000000)
        atomic_fetch_add(&f_50, 1);
    if (d > 100000000)
        atomic_fetch_add(&f_100, 1);
}

void prof_count(const char *name) {
    const char *fp = atomic_load_explicit(&g_frame_ptr, memory_order_relaxed);
    if (name == fp)
        frame_mark();
    else if (!fp && !strcmp(name, g_frame_name)) {
        atomic_store(&g_frame_ptr, name);
        frame_mark();
    }
    uint64_t h = (uint64_t)name * 0x9e3779b97f4a7c15ull;
    for (int i = 0; i < 64; i++) {
        struct pent *e = &tab[(h >> 51) + i & (PROF_SLOTS - 1)];
        const char *cur = atomic_load_explicit(&e->name, memory_order_acquire);
        if (!cur) {
            const char *exp = NULL;
            if (!atomic_compare_exchange_strong(&e->name, &exp, name) && exp != name)
                continue;
            cur = name;
        }
        if (cur == name) {
            atomic_fetch_add_explicit(&e->n, 1, memory_order_relaxed);
            return;
        }
    }
}

static int cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a >> 13, y = *(const uint64_t *)b >> 13;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void *prof_thread(void *arg) {
    (void)arg;
    static uint64_t d[PROF_SLOTS];
    for (int tick = 1;; tick++) {
        sleep(g_prof);
        int k = 0;
        for (int i = 0; i < PROF_SLOTS; i++) {
            if (!atomic_load(&tab[i].name))
                continue;
            uint64_t n = atomic_load(&tab[i].n), delta = n - tab[i].last;
            tab[i].last = n;
            if (delta)
                d[k++] = delta << 13 | i;
        }
        qsort(d, k, sizeof *d, cmp);
        dlog("[prof] t=%ds, %d distinct\n", tick * g_prof, k);
        uint64_t fn = atomic_exchange(&f_n, 0), fs = atomic_exchange(&f_sum, 0), fm = atomic_exchange(&f_max, 0);
        uint64_t a = atomic_exchange(&f_33, 0), b = atomic_exchange(&f_50, 0), c = atomic_exchange(&f_100, 0);
        {
            extern void dx64_jit_stats(uint64_t *);
            static uint64_t prev[3];
            uint64_t js[4];
            dx64_jit_stats(js);
            dlog("[jit] %llu blocks, translating %.1f ms (max %.2f ms), lock wait %.1f ms\n",
                 (unsigned long long)(js[0] - prev[0]), (js[1] - prev[1]) / 1e6, js[3] / 1e6, (js[2] - prev[2]) / 1e6);
            memcpy(prev, js, sizeof prev);
        }
        if (fn)
            dlog("[frames] %llu frames, %.1f fps, avg %.1f ms, max %.1f ms, >33ms %llu, >50ms %llu, >100ms %llu\n",
                 (unsigned long long)fn, fn / (double)g_prof, fs / 1e6 / fn, fm / 1e6, (unsigned long long)a,
                 (unsigned long long)b, (unsigned long long)c);
        // DX64_JITDUMP=<file>: touch <file>.req to get the block map written
        const char *jd = getenv("DX64_JITDUMP");
        if (jd) {
            char req[1100];
            snprintf(req, sizeof req, "%s.req", jd);
            if (!access(req, F_OK)) {
                extern int dx64_jit_dump(const char *);
                unlink(req);
                dlog("[prof] jit map: %d blocks -> %s\n", dx64_jit_dump(jd), jd);
            }
        }
        int top = getenv("DX64_PROF_ALL") ? k : 40;
        for (int i = 0; i < k && i < top; i++)
            dlog("[prof]   %8llu %s\n", (unsigned long long)(d[i] >> 13),
                 atomic_load(&tab[d[i] & (PROF_SLOTS - 1)].name));
    }
    return NULL;
}

void prof_init(void) {
    g_prof = getenv("DX64_PROF") ? atoi(getenv("DX64_PROF")) : 0;
    if (g_prof <= 0)
        return;
    extern void spikes_init(void);
    spikes_init();
    if (getenv("DX64_PROF_FRAME"))
        g_frame_name = getenv("DX64_PROF_FRAME");
    pthread_t t;
    pthread_create(&t, NULL, prof_thread, NULL);
}
