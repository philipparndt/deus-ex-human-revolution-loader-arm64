// Stall watchdog (DXH_STALL=<seconds>, default 5 with the Metal renderer).
//
// A "frozen picture" freeze: the render threads keep presenting, but the image
// stays the same because the game's simulation waits for something. Nothing
// blocks, so the CPU watchdog (DXH_WATCHDOG) never fires. The Metal renderer
// samples a thumbnail of the presented image a few times per second and calls
// stall_picture(); when the picture has not changed for the threshold, this
// logs once per episode (prefix "stall:"):
//   - the renderer's state (mgl_diag_log: open command buffers, serials,
//     command buffers in flight, pipelines being built, last per-second stats);
//   - every guest thread's current host call and guest frames
//     (cpu_dump_guest_threads), which shows the threads blocked in a wait;
//   - for 2 s every host call of every guest thread with its guest call stack
//     (return address + ebp chain), aggregated: what WinMain polls in its
//     loop, and around which calls (usleep, pthread_cond_wait, ...) it waits.
// kill -INFO <pid> (Ctrl-T in the terminal running the game) logs the same at
// any time, also without the Metal renderer.
#include "stall.h"

#include "gmem.h"
#include "log.h"
#include "macho.h"
#include "thunk.h"

#include <dispatch/dispatch.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void mgl_diag_log(void); // mgl_draw.m

_Atomic bool stall_capturing;

static double threshold_s;
static _Atomic uint64_t last_change_ns, last_sample_ns;
static _Atomic uint32_t samples_since_change;
static _Atomic bool reporting;

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

bool stall_enabled(void) { return threshold_s > 0; }

void stall_picture(bool changed) {
    uint64_t now = now_ns();
    atomic_store(&last_sample_ns, now);
    if (changed || !atomic_load(&last_change_ns)) {
        atomic_store(&last_change_ns, now);
        atomic_store(&samples_since_change, 0);
    } else {
        atomic_fetch_add(&samples_since_change, 1);
    }
}

// --- host call capture ------------------------------------------------------------------------
#define CAP_FRAMES 10
#define CAP_SLOTS 4096
struct cap_entry {
    uint64_t key;
    uint32_t count, id;
    char thread[24];
    int nframes;
    gaddr_t frames[CAP_FRAMES];
};
static struct cap_entry *cap;
static uint32_t cap_used, cap_dropped;
static pthread_mutex_t cap_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

void stall_capture_call(uint32_t id, const struct guest_regs *r) {
    struct cap_entry e;
    memset(&e, 0, sizeof e);
    pthread_getname_np(pthread_self(), e.thread, sizeof e.thread);
    if (!e.thread[0]) {
        uint64_t tid;
        pthread_threadid_np(NULL, &tid);
        snprintf(e.thread, sizeof e.thread, "tid %llu", (unsigned long long)tid);
    }
    e.id = id;
    // the host call's return address, then the ebp chain (frames of other
    // threads' stacks are only read while mapped; a frame pointer that is not
    // a frame ends the walk)
    gaddr_t esp = r->esp, ebp = r->ebp;
    if (gmem_is_mapped(esp, 4)) e.frames[e.nframes++] = gread32(esp);
    while (e.nframes < CAP_FRAMES && ebp >= esp && ebp - esp < (1u << 24) && gmem_is_mapped(ebp, 8)) {
        gaddr_t ra = gread32(ebp + 4), next = gread32(ebp);
        if (!ra) break;
        e.frames[e.nframes++] = ra;
        if (next <= ebp) break;
        ebp = next;
    }
    e.key = fnv(fnv(fnv(1469598103934665603ull, e.thread, sizeof e.thread), &id, sizeof id), e.frames,
                sizeof e.frames[0] * (size_t)e.nframes);
    pthread_mutex_lock(&cap_lock);
    if (cap) {
        uint32_t i = (uint32_t)e.key & (CAP_SLOTS - 1);
        for (uint32_t probe = 0; probe < CAP_SLOTS; probe++, i = (i + 1) & (CAP_SLOTS - 1)) {
            if (cap[i].key == e.key) {
                cap[i].count++;
                break;
            }
            if (!cap[i].key) {
                if (cap_used >= CAP_SLOTS * 3 / 4) {
                    cap_dropped++;
                    break;
                }
                cap[i] = e;
                cap[i].count = 1;
                cap_used++;
                break;
            }
        }
    }
    pthread_mutex_unlock(&cap_lock);
}

struct thread_sum {
    char name[24];
    uint32_t calls;
};

static int cmp_entry(const void *a, const void *b) {
    const struct cap_entry *x = a, *y = b;
    int t = strcmp(x->thread, y->thread);
    if (t) return t;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static int cmp_sum(const void *a, const void *b) {
    const struct thread_sum *x = a, *y = b;
    int wx = !strcmp(x->name, "WinMain"), wy = !strcmp(y->name, "WinMain"); // the game's main thread first
    if (wx != wy) return wy - wx;
    return x->calls < y->calls ? 1 : x->calls > y->calls ? -1 : 0;
}

static void capture_and_log(double secs) {
    struct cap_entry *tab = calloc(CAP_SLOTS, sizeof *tab);
    pthread_mutex_lock(&cap_lock);
    cap = tab, cap_used = cap_dropped = 0;
    pthread_mutex_unlock(&cap_lock);
    atomic_store(&stall_capturing, true);
    usleep((useconds_t)(secs * 1e6));
    atomic_store(&stall_capturing, false);
    pthread_mutex_lock(&cap_lock);
    cap = NULL;
    uint32_t n = 0, dropped = cap_dropped;
    for (uint32_t i = 0; i < CAP_SLOTS; i++)
        if (tab[i].key) tab[n++] = tab[i];
    pthread_mutex_unlock(&cap_lock);
    qsort(tab, n, sizeof *tab, cmp_entry);

    struct thread_sum sums[256];
    int nsums = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!nsums || strcmp(sums[nsums - 1].name, tab[i].thread)) {
            if (nsums == 256) break;
            strlcpy(sums[nsums].name, tab[i].thread, sizeof sums[nsums].name);
            sums[nsums++].calls = 0;
        }
        sums[nsums - 1].calls += tab[i].count;
    }
    qsort(sums, (size_t)nsums, sizeof *sums, cmp_sum);
    LOGE("stall: host calls of guest threads in %.1f s, by call stack (%u distinct%s):", secs, n,
         dropped ? ", table full" : "");
    for (int s = 0; s < nsums && s < 24; s++) {
        bool main = !strcmp(sums[s].name, "WinMain");
        LOGE("stall:   %s: %u calls", sums[s].name, sums[s].calls);
        int shown = 0;
        for (uint32_t i = 0; i < n && shown < (main ? 16 : 3); i++) {
            if (strcmp(tab[i].thread, sums[s].name)) continue;
            char line[1600], d[160];
            int k = snprintf(line, sizeof line, "stall:     %5u x %s", tab[i].count, thunk_name(tab[i].id));
            for (int f = 0; f < tab[i].nframes && k < (int)sizeof line - 1; f++)
                k += snprintf(line + k, sizeof line - (size_t)k, " < %s", macho_describe_addr(tab[i].frames[f], d, sizeof d));
            LOGE("%s", line);
            shown++;
        }
    }
    free(tab);
}

// --- report ---------------------------------------------------------------------------------
struct report_req {
    char why[160];
};

static void *report_thread(void *arg) {
    struct report_req *q = arg;
    pthread_setname_np("dxh stall report");
    LOGE("stall: %s", q->why);
    if (mgl_enabled) mgl_diag_log();
    LOGE("stall: guest threads now:");
    cpu_dump_guest_threads();
    capture_and_log(2.0);
    LOGE("stall: end of report");
    free(q);
    atomic_store(&reporting, false);
    return NULL;
}

void stall_report(const char *why) {
    bool no = false;
    if (!atomic_compare_exchange_strong(&reporting, &no, true)) return; // one at a time
    struct report_req *q = calloc(1, sizeof *q);
    strlcpy(q->why, why, sizeof q->why);
    pthread_t t;
    if (pthread_create(&t, NULL, report_thread, q)) {
        free(q);
        atomic_store(&reporting, false);
        return;
    }
    pthread_detach(t);
}

static void *watch_thread(void *arg) {
    pthread_setname_np("dxh stall watchdog");
    bool reported = false;
    for (;;) {
        usleep(250000);
        uint64_t now = now_ns(), sample = atomic_load(&last_sample_ns), change = atomic_load(&last_change_ns);
        if (!sample || !change) continue;
        if (now - sample > 2000000000ull) continue; // not presenting (loading, minimized): not a frozen picture
        double still = (double)(now - change) / 1e9;
        if (still < threshold_s) {
            if (reported) LOGE("stall: the picture changes again");
            reported = false;
            continue;
        }
        if (reported) continue;
        reported = true;
        char why[160];
        snprintf(why, sizeof why, "the picture has not changed for %.1f s (%u samples) while frames are presented", still,
                 atomic_load(&samples_since_change));
        stall_report(why);
    }
    return arg;
}

bool stall_init(void) {
    // SIGINFO (kill -INFO, Ctrl-T): report on demand; ignored by default, so
    // a dispatch source sees it without a signal handler
    static dispatch_source_t src;
    signal(SIGINFO, SIG_IGN);
    src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINFO, 0,
                                 dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_event_handler(src, ^{
      stall_report("report requested (SIGINFO)");
    });
    dispatch_resume(src);

    const char *e = getenv("DXH_STALL");
    threshold_s = e ? atof(e) : mgl_enabled ? 5 : 0;
    if (threshold_s <= 0 || !mgl_enabled) return false; // the picture samples come from the Metal renderer
    pthread_t t;
    pthread_create(&t, NULL, watch_thread, NULL);
    pthread_detach(t);
    LOGI("stall: logging a report when the picture stays the same for %.1f s (DXH_STALL)", threshold_s);
    return true;
}
