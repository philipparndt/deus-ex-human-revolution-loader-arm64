#include "thunk.h"
#include "macho.h"
#include "mainq.h"
#include "cpu.h"
#include <stdbool.h>
#include <time.h>
#include <string.h>

#include "spikes.h"
#include "stall.h"
#include "strmap.h"

#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <pthread.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

#define MAX_THUNKS 65536

static struct {
    const char *name;
    thunk_fn fn;
    thunk_fn orig; // before a DXH_METAL replacement
    gaddr_t stub;
} thunks[MAX_THUNKS];
static uint32_t nthunks;
static struct strmap symbols; // name -> guest address
static pthread_mutex_t thunk_lock = PTHREAD_MUTEX_INITIALIZER;

static void missing_called(struct guest_regs *r) {
    fatal("guest called unimplemented function %s (return address %#x)", thunks[r->thunk_id].name,
          gread32(r->esp));
}

static gaddr_t add_thunk(const char *name, thunk_fn fn) {
    pthread_mutex_lock(&thunk_lock);
    if (nthunks >= MAX_THUNKS) fatal("too many thunks");
    uint32_t id = nthunks++;
    thunks[id].name = name;
    thunks[id].fn = fn;
    thunks[id].orig = fn;
    thunks[id].stub = cpu_make_stub(id);
    gaddr_t stub = thunks[id].stub;
    pthread_mutex_unlock(&thunk_lock);
    return stub;
}

bool mgl_enabled;
static pthread_key_t main_key; // main_thread_work

// DXH_METAL: GL entry points without a Metal implementation log their first
// call and run the original (OpenGL) thunk.
static void mgl_unimplemented(struct guest_regs *r) {
    uint32_t id = r->thunk_id;
    static uint8_t warned[MAX_THUNKS];
    if (!warned[id]) {
        warned[id] = 1;
        LOGE("mgl: %s not implemented (args %#x %#x %#x), using OpenGL", thunks[id].name, gread32(r->esp + 4),
             gread32(r->esp + 8), gread32(r->esp + 12));
    }
    thunks[id].orig(r);
}

thunk_fn thunk_original(uint32_t id) { return id < nthunks ? thunks[id].orig : NULL; }

void thunks_init(void) {
    pthread_key_create(&main_key, NULL); // before any host call (main_thread_work)
    strmap_init(&symbols);
    unsigned long size = 0, msize = 0;
    const struct hostsym_def *defs =
        (const struct hostsym_def *)getsectiondata(&_mh_execute_header, "__DATA", "__dxsyms", &size);
    size_t n = defs ? size / sizeof *defs : 0;
    size_t nfn = 0, ndata = 0, nmgl = 0;
    const char *me = getenv("DXH_METAL");
    mgl_enabled = !me || atoi(me) > 0; // Metal unless DXH_METAL=0
    const struct hostsym_def *mdefs =
        mgl_enabled ? (const struct hostsym_def *)getsectiondata(&_mh_execute_header, "__DATA", "__dxmgl", &msize) : NULL;
    size_t nm = mdefs ? msize / sizeof *mdefs : 0;
    for (size_t i = 0; i < n; i++) {
        gaddr_t addr;
        if (defs[i].fn) {
            addr = add_thunk(defs[i].name, defs[i].fn);
            nfn++;
            if (mgl_enabled) {
                uint32_t id = nthunks - 1;
                bool found = false;
                for (size_t k = 0; k < nm && !found; k++)
                    if (!strcmp(mdefs[k].name, defs[i].name)) thunks[id].fn = mdefs[k].fn, found = true, nmgl++;
                if (!found && !strncmp(defs[i].name, "_gl", 3)) thunks[id].fn = mgl_unimplemented;
            }
        } else {
            addr = gheap_calloc(1, defs[i].data_size ? defs[i].data_size : 4);
            ndata++;
        }
        if (!strmap_put(&symbols, defs[i].name, addr, false)) LOGE("duplicate host symbol %s", defs[i].name);
    }
    // Data initializers run after all symbols exist (they may reference each other).
    for (size_t i = 0; i < n; i++) {
        if (defs[i].fn || !defs[i].data_init) continue;
        uint64_t addr;
        strmap_get(&symbols, defs[i].name, &addr);
        defs[i].data_init((gaddr_t)addr);
    }
    LOGI("thunks: %zu functions, %zu data symbols", nfn, ndata);
    if (mgl_enabled) LOGI("mgl: Metal renderer, %zu of %zu replacements bound", nmgl, nm);
    spikes_init();
    stall_init();
}

gaddr_t hostsym_lookup(const char *name) {
    uint64_t v;
    // .objc_class_name_* are link-time markers of the fragile ObjC ABI; their
    // values are never used at run time.
    if (strncmp(name, ".objc_class_name_", 17) == 0) {
        static gaddr_t marker;
        if (!marker) marker = gheap_calloc(1, 16);
        return marker;
    }
    return strmap_get(&symbols, name, &v) ? (gaddr_t)v : 0;
}

gaddr_t hostsym_missing_stub(const char *name) {
    uint64_t v;
    if (strmap_get(&symbols, name, &v)) return (gaddr_t)v;
    gaddr_t stub = add_thunk(strdup(name), missing_called);
    strmap_put(&symbols, name, stub, false);
    return stub;
}

gaddr_t thunk_register_dynamic(const char *name, thunk_fn fn) { return add_thunk(name, fn); }

uint32_t thunk_register_marker(const char *name, thunk_fn fn) {
    add_thunk(name, fn);
    return nthunks - 1; // only during thunks_init (single-threaded)
}

const char *thunk_name(uint32_t id) { return id < nthunks ? thunks[id].name : "?"; }

// DXH_THUNK_STATS=<seconds>: periodically log the most frequent host calls.
static _Atomic uint64_t thunk_calls[MAX_THUNKS];
static _Atomic uint64_t thunk_ticks[MAX_THUNKS]; // time inside the host function
static int thunk_stats = -1;

static uint64_t cur_delta[MAX_THUNKS];
static uint64_t calls_delta(uint32_t id) { return cur_delta[id]; }

static int cmp_calls(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a >> 16, y = *(const uint64_t *)b >> 16;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void *thunk_stats_thread(void *arg) {
    static uint64_t last[MAX_THUNKS], last_ticks[MAX_THUNKS];
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    for (;;) {
        sleep(thunk_stats);
        uint32_t n = nthunks;
        uint64_t *v = malloc(sizeof *v * n), *dt = malloc(sizeof *dt * n), total = 0, total_t = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t c = thunk_calls[i], d = c - last[i], t = thunk_ticks[i];
            dt[i] = (t - last_ticks[i]) * tb.numer / tb.denom; // ns
            cur_delta[i] = d;
            last[i] = c;
            last_ticks[i] = t;
            total += d;
            total_t += dt[i];
            v[i] = (dt[i] << 16) | i; // sort by time spent
        }
        qsort(v, n, sizeof *v, cmp_calls);
        LOGI("thunk stats: %.0f calls/s, %.1f%% of one core inside host calls", (double)total / thunk_stats,
             total_t / 1e7 / thunk_stats);
        static int top = -1; // DXH_THUNK_STATS_TOP: entries per report (default 25)
        if (top < 0) top = getenv("DXH_THUNK_STATS_TOP") ? atoi(getenv("DXH_THUNK_STATS_TOP")) : 25;
        for (uint32_t i = 0; i < n && i < (uint32_t)top && (v[i] >> 16); i++) {
            uint32_t id = v[i] & 0xffff;
            LOGI("  %6.2f%% core %9.0f calls/s %7.0f ns/call  %s", dt[id] / 1e7 / thunk_stats,
                 (double)calls_delta(id) / thunk_stats, calls_delta(id) ? (double)dt[id] / calls_delta(id) : 0,
                 thunks[id].name);
        }
        free(v);
        free(dt);
    }
    return arg;
}

// DXH_SLOW_MS=<ms>: log every host call that takes longer (frame spikes), except
// calls whose job is to wait.
static uint64_t slow_ns;
bool thunk_is_waiting_call(const char *n) {
    static const char *const waits[] = {"wait", "sleep", "Sleep", "ReceiveNextEvent", "RunApplicationEventLoop",
                                        "RunAppModalLoop", "RunCurrentEventLoop", "select", "accept", "recv",
                                        "join", "mach_msg", "CFRunLoopRun", "Delay", "nanosleep", "kevent",
                                        "dispatch_sync", "TrackMouse", "WaitNextEvent", "poll"};
    for (size_t i = 0; i < sizeof waits / sizeof *waits; i++)
        if (strstr(n, waits[i])) return true;
    return false;
}

// DXH_GL_INVENTORY=1: log the first calls of each GL entry point with distinct
// first two arguments (enums, formats, modes), up to 48 per function.
static bool gl_inventory;
static void gl_inventory_note(uint32_t id, struct guest_regs *r) {
    const char *n = thunks[id].name;
    if (n[0] != '_' || n[1] != 'g' || n[2] != 'l') return;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t (*seen)[48];
    static uint8_t *nseen;
    uint64_t key = (uint64_t)gread32(r->esp + 4) << 32 | gread32(r->esp + 8);
    pthread_mutex_lock(&lock);
    if (!seen) seen = calloc(MAX_THUNKS, sizeof *seen), nseen = calloc(MAX_THUNKS, 1);
    bool add = nseen[id] < 48;
    for (int i = 0; add && i < nseen[id]; i++)
        if (seen[id][i] == key) add = false;
    if (add) seen[id][nseen[id]++] = key;
    pthread_mutex_unlock(&lock);
    if (add)
        LOGI("gl-inv: %s(%#x, %#x, %#x, %#x, %#x, %#x, %#x, %#x)", n, gread32(r->esp + 4), gread32(r->esp + 8),
             gread32(r->esp + 12), gread32(r->esp + 16), gread32(r->esp + 20), gread32(r->esp + 24),
             gread32(r->esp + 28), gread32(r->esp + 32));
}

// DXH_TRACE_THUNK=<symbol>:<n>: guest call stacks (ebp chain) of the first n calls.
static uint32_t trace_id = UINT32_MAX;
static _Atomic int trace_left;
static void trace_note(uint32_t id, struct guest_regs *r) {
    if (id != trace_id || atomic_fetch_sub(&trace_left, 1) <= 0) return;
    char line[1024], d[160];
    gaddr_t a0 = gread32(r->esp + 4);
    char str[200] = "";
    if (a0 > 0x1000 && gmem_is_mapped(a0, 1)) { // the first argument as a string, when it looks like one
        int k = 0;
        while (k < (int)sizeof str - 1 && gmem_is_mapped(a0 + k, 1) && gread8(a0 + k) >= 0x20 && gread8(a0 + k) < 0x7f)
            str[k] = (char)gread8(a0 + k), k++;
        str[k] = 0;
        if (k < 3 || gread8(a0 + k)) str[0] = 0;
    }
    int n = snprintf(line, sizeof line, "trace: %s(%#x%s%s%s, %#x) from", thunks[id].name, a0, str[0] ? " \"" : "", str,
                     str[0] ? "\"" : "", gread32(r->esp + 8));
    gaddr_t ret = gread32(r->esp), ebp = r->ebp;
    for (int i = 0; i < 12 && ret && n < (int)sizeof line - 1; i++) {
        n += snprintf(line + n, sizeof line - n, " %s", macho_describe_addr(ret, d, sizeof d));
        if (!ebp || !gmem_is_mapped(ebp, 8)) break;
        ret = gread32(ebp + 4), ebp = gread32(ebp);
    }
    LOGI("%s", line);
}

static void thunk_stats_init(void) {
    gl_inventory = getenv("DXH_GL_INVENTORY") && atoi(getenv("DXH_GL_INVENTORY")) > 0;
    const char *tr = getenv("DXH_TRACE_THUNK");
    if (tr && strchr(tr, ':')) {
        char nm[128];
        snprintf(nm, sizeof nm, "%.*s", (int)(strchr(tr, ':') - tr), tr);
        for (uint32_t i = 0; i < nthunks; i++)
            if (!strcmp(thunks[i].name, nm)) trace_id = i;
        atomic_store(&trace_left, atoi(strchr(tr, ':') + 1));
        if (trace_id == UINT32_MAX) LOGE("DXH_TRACE_THUNK: no thunk %s", nm);
    }
    const char *e = getenv("DXH_THUNK_STATS");
    int secs = e ? atoi(e) : 0;
    const char *slow = getenv("DXH_SLOW_MS");
    if (slow && atof(slow) > 0) slow_ns = (uint64_t)(atof(slow) * 1e6);
    if (secs > 0) {
        pthread_t t;
        thunk_stats = secs;
        pthread_create(&t, NULL, thunk_stats_thread, NULL);
    } else {
        thunk_stats = slow_ns || gl_inventory || trace_id != UINT32_MAX ? 1u << 30 : 0; // timing path only
    }
}

// Main-thread work on host calls: the watchdog heartbeat and synchronous main
// queue items. Whether this is the main thread is only looked up when there is
// such work (a thread-specific read on every call is measurable).
bool thunk_heartbeat_on; // set by the CPU backend when its watchdog runs
void (*thunk_enter_hook)(struct guest_regs *r);
void (*thunk_exit_hook)(struct guest_regs *r);
static inline void main_thread_work(void) {
    if (__builtin_expect(!thunk_heartbeat_on && !atomic_load_explicit(&mainq_pending, memory_order_relaxed), 1)) return;
    uintptr_t v = (uintptr_t)pthread_getspecific(main_key); // 0 unset, 1 no, 2 yes
    if (!v) {
        v = pthread_main_np() ? 2 : 1;
        pthread_setspecific(main_key, (void *)v);
    }
    if (v != 2) return;
    cpu_main_heartbeat();
    if (atomic_load_explicit(&mainq_pending, memory_order_relaxed)) mainq_drain_waiting();
}

void host_dispatch(struct guest_regs *r) {
    uint32_t id = r->thunk_id;
    if (thunk_stats) {
        if (thunk_stats < 0) {
            static pthread_once_t once = PTHREAD_ONCE_INIT;
            pthread_once(&once, thunk_stats_init);
        }
        if (id < MAX_THUNKS) {
            main_thread_work();
            atomic_fetch_add_explicit(&thunk_calls[id], 1, memory_order_relaxed);
            uint64_t t0 = mach_absolute_time();
            uint64_t n0 = slow_ns ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
            LOGT("-> %s(%#x, %#x, %#x, %#x) ret=%#x", thunks[id].name, gread32(r->esp + 4), gread32(r->esp + 8),
                 gread32(r->esp + 12), gread32(r->esp + 16), gread32(r->esp));
            if (gl_inventory) gl_inventory_note(id, r);
            if (id == trace_id) trace_note(id, r);
            if (spikes_on) spikes_thunk_enter(id, r);
            if (atomic_load_explicit(&stall_capturing, memory_order_relaxed)) stall_capture_call(id, r);
            if (thunk_enter_hook) thunk_enter_hook(r);
            thunks[id].fn(r);
            if (thunk_exit_hook) thunk_exit_hook(r);
            if (spikes_on) spikes_thunk_exit();
            atomic_fetch_add_explicit(&thunk_ticks[id], mach_absolute_time() - t0, memory_order_relaxed);
            if (slow_ns) {
                uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - n0;
                if (dt > slow_ns && !thunk_is_waiting_call(thunks[id].name)) {
                    char tn[64] = "";
                    pthread_getname_np(pthread_self(), tn, sizeof tn);
                    LOGI("slow call: %s %.1f ms (%s%sargs %#x %#x %#x)", thunks[id].name, dt / 1e6, tn,
                         tn[0] ? ", " : "", gread32(r->esp + 4), gread32(r->esp + 8), gread32(r->esp + 12));
                }
            }
            return;
        }
    }
    main_thread_work();
    if (id >= nthunks) fatal("bad thunk id %u", id);
    LOGT("-> %s(%#x, %#x, %#x, %#x) ret=%#x", thunks[id].name, gread32(r->esp + 4), gread32(r->esp + 8),
         gread32(r->esp + 12), gread32(r->esp + 16), gread32(r->esp));
    if (spikes_on) spikes_thunk_enter(id, r);
    if (__builtin_expect(atomic_load_explicit(&stall_capturing, memory_order_relaxed), 0)) stall_capture_call(id, r);
    if (__builtin_expect(thunk_enter_hook != NULL, 0)) {
        thunk_enter_hook(r);
        thunks[id].fn(r);
        thunk_exit_hook(r);
    } else
        thunks[id].fn(r);
    if (spikes_on) spikes_thunk_exit();
}
