// DX64_WAITTRACE=1 (with DX64_SPIKES): records the game's blocking calls and wakeups
// (dispatch/mach semaphores, condition variables, sleeps) in a ring buffer. For every
// spike frame the events in its time window are appended to the spike file:
//   W <ms> <thread> <kind> <obj> <wait_us> <guest return addresses>   wait that ended
//   S <ms> <thread> <kind> <obj> <guest return addresses>             signal / broadcast
// so the chain of who waits for whom during a long frame can be reconstructed offline.
#include "x64.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WT_RING (1u << 20)
#define WT_THR 256
enum { K_DSEM, K_MSEM, K_COND, K_SLEEP, K_YIELD, K_GROUP, K_MUTEX };
static const char *k_names[] = {"dsem", "msem", "cond", "sleep", "yield", "group", "mutex"};

struct wt_ev {
    uint64_t t, obj, dur, g[3];
    uint16_t th;
    uint8_t kind, sig;
};
static struct wt_ev *g_ring;
static _Atomic uint64_t g_n;
static char g_tn[WT_THR][48];
static _Atomic int g_nt;
static __thread int t_id = -1;

static inline uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int tid(void) {
    if (t_id < 0) {
        int i = atomic_fetch_add(&g_nt, 1);
        if (i >= WT_THR)
            i = WT_THR - 1;
        char n[32] = "";
        pthread_getname_np(pthread_self(), n, sizeof n);
        uint64_t id;
        pthread_threadid_np(NULL, &id);
        snprintf(g_tn[i], sizeof g_tn[i], "%s#%llu", n[0] ? n : "t", (unsigned long long)id);
        t_id = i;
    }
    return t_id;
}

static void chain(struct x64_state *st, uint64_t g[3]) {
    uint64_t sp = st->gpr[RSP], bp = st->gpr[RBP];
    g[0] = *(uint64_t *)sp;
    g[1] = g[2] = 0;
    for (int k = 1; k < 3 && bp > sp && bp < sp + (1u << 20) && !(bp & 7); k++) {
        g[k] = ((uint64_t *)bp)[1];
        uint64_t nb = ((uint64_t *)bp)[0];
        if (nb <= bp)
            break;
        bp = nb;
    }
}

static void rec(int kind, bool sig, uint64_t obj, uint64_t t0, uint64_t t1, const uint64_t g[3]) {
    struct wt_ev *e = &g_ring[atomic_fetch_add_explicit(&g_n, 1, memory_order_relaxed) & (WT_RING - 1)];
    e->t = t1;
    e->dur = t1 - t0;
    e->obj = obj;
    e->kind = (uint8_t)kind;
    e->sig = sig;
    e->th = (uint16_t)tid();
    memcpy(e->g, g, sizeof e->g);
}

#define WAIT(kind, obj, call)                                                                                          \
    do {                                                                                                                \
        uint64_t g_[3];                                                                                                 \
        chain(st, g_);                                                                                                  \
        uint64_t t0_ = now_ns();                                                                                        \
        call;                                                                                                           \
        rec(kind, false, (uint64_t)(obj), t0_, now_ns(), g_);                                                           \
    } while (0)
#define SIGNAL(kind, obj, call)                                                                                        \
    do {                                                                                                                \
        uint64_t g_[3];                                                                                                 \
        chain(st, g_);                                                                                                  \
        uint64_t t0_ = now_ns();                                                                                        \
        call;                                                                                                           \
        rec(kind, true, (uint64_t)(obj), t0_, now_ns(), g_);                                                            \
    } while (0)

static void w_dsem_wait(struct x64_state *st) {
    dispatch_semaphore_t s = (dispatch_semaphore_t)st->gpr[RDI];
    WAIT(K_DSEM, s, st->gpr[RAX] = (uint64_t)dispatch_semaphore_wait(s, (dispatch_time_t)st->gpr[RSI]));
}
static void w_dsem_signal(struct x64_state *st) {
    dispatch_semaphore_t s = (dispatch_semaphore_t)st->gpr[RDI];
    SIGNAL(K_DSEM, s, st->gpr[RAX] = (uint64_t)dispatch_semaphore_signal(s));
}
static void w_msem_wait(struct x64_state *st) {
    semaphore_t s = (semaphore_t)st->gpr[RDI];
    WAIT(K_MSEM, s, st->gpr[RAX] = (uint32_t)semaphore_wait(s));
}
static void w_msem_signal(struct x64_state *st) {
    semaphore_t s = (semaphore_t)st->gpr[RDI];
    SIGNAL(K_MSEM, s, st->gpr[RAX] = (uint32_t)semaphore_signal(s));
}
static void w_cond_wait(struct x64_state *st) {
    pthread_cond_t *c = (pthread_cond_t *)st->gpr[RDI];
    WAIT(K_COND, c, st->gpr[RAX] = (uint32_t)pthread_cond_wait(c, (pthread_mutex_t *)st->gpr[RSI]));
}
static void w_cond_timedwait(struct x64_state *st) {
    pthread_cond_t *c = (pthread_cond_t *)st->gpr[RDI];
    WAIT(K_COND, c,
         st->gpr[RAX] = (uint32_t)pthread_cond_timedwait(c, (pthread_mutex_t *)st->gpr[RSI],
                                                         (const struct timespec *)st->gpr[RDX]));
}
static void w_cond_signal(struct x64_state *st) {
    pthread_cond_t *c = (pthread_cond_t *)st->gpr[RDI];
    SIGNAL(K_COND, c, st->gpr[RAX] = (uint32_t)pthread_cond_signal(c));
}
static void w_cond_broadcast(struct x64_state *st) {
    pthread_cond_t *c = (pthread_cond_t *)st->gpr[RDI];
    SIGNAL(K_COND, c, st->gpr[RAX] = (uint32_t)pthread_cond_broadcast(c));
}
static void w_mutex_lock(struct x64_state *st) {
    pthread_mutex_t *m = (pthread_mutex_t *)st->gpr[RDI];
    int r = pthread_mutex_trylock(m);
    if (r == EBUSY)
        WAIT(K_MUTEX, m, r = pthread_mutex_lock(m));
    st->gpr[RAX] = (uint32_t)r;
}
static void w_usleep(struct x64_state *st) {
    uint32_t us = (uint32_t)st->gpr[RDI];
    WAIT(K_SLEEP, us, st->gpr[RAX] = (uint32_t)usleep(us));
}
static void w_nanosleep(struct x64_state *st) {
    const struct timespec *ts = (const struct timespec *)st->gpr[RDI];
    WAIT(K_SLEEP, ts ? ts->tv_sec * 1000000 + ts->tv_nsec / 1000 : 0,
         st->gpr[RAX] = (uint32_t)nanosleep(ts, (struct timespec *)st->gpr[RSI]));
}
static void w_yield(struct x64_state *st) { WAIT(K_YIELD, 0, st->gpr[RAX] = (uint32_t)sched_yield()); }
static void w_group_wait(struct x64_state *st) {
    dispatch_group_t g = (dispatch_group_t)st->gpr[RDI];
    WAIT(K_GROUP, g, st->gpr[RAX] = (uint64_t)dispatch_group_wait(g, (dispatch_time_t)st->gpr[RSI]));
}

static void put_chain(FILE *f, const uint64_t g[3], uint64_t slide) {
    for (int k = 0; k < 3; k++)
        fprintf(f, "%s%llx", k ? "," : " ", (unsigned long long)(g[k] && g[k] > slide ? g[k] - slide : 0));
}

static uint64_t g_slide;

// Called by the spike recorder with a frame's window.
void waittrace_dump(FILE *f, uint64_t lo, uint64_t hi) {
    if (!g_ring)
        return;
    uint64_t n = atomic_load(&g_n), first = n > WT_RING ? n - WT_RING : 0;
    for (uint64_t i = first; i < n; i++) {
        struct wt_ev e = g_ring[i & (WT_RING - 1)];
        // waits that overlap the window, signals inside it
        if (e.t < lo || e.t - (e.sig ? 0 : e.dur) > hi)
            continue;
        if (!e.sig && e.dur < 50000 && strncmp(g_tn[e.th], "WinMain", 7) && strncmp(g_tn[e.th], "CTaskQueue_0", 12))
            continue;
        if (e.sig)
            fprintf(f, "  S %.3f %s %s %llx", (e.t - lo) / 1e6, g_tn[e.th], k_names[e.kind], (unsigned long long)e.obj);
        else
            fprintf(f, "  W %.3f %s %s %llx %.0f", (e.t - lo) / 1e6, g_tn[e.th], k_names[e.kind], (unsigned long long)e.obj,
                    e.dur / 1e3);
        put_chain(f, e.g, g_slide);
        fputc('\n', f);
    }
}

void waittrace_init(void) {
    if (!getenv("DX64_WAITTRACE"))
        return;
    g_ring = calloc(WT_RING, sizeof *g_ring);
    bridge_special("dispatch_semaphore_wait", w_dsem_wait);
    bridge_special("dispatch_semaphore_signal", w_dsem_signal);
    bridge_special("semaphore_wait", w_msem_wait);
    bridge_special("semaphore_signal", w_msem_signal);
    bridge_special("pthread_cond_wait", w_cond_wait);
    bridge_special("pthread_cond_timedwait", w_cond_timedwait);
    bridge_special("pthread_cond_signal", w_cond_signal);
    bridge_special("pthread_cond_broadcast", w_cond_broadcast);
    bridge_special("pthread_mutex_lock", w_mutex_lock);
    bridge_special("usleep", w_usleep);
    bridge_special("nanosleep", w_nanosleep);
    bridge_special("sched_yield", w_yield);
    bridge_special("dispatch_group_wait", w_group_wait);
}
