// Handles, waitable objects (events, mutexes, semaphores, threads), critical
// sections, waits and the Interlocked functions.
//
// All waitable objects share one lock and condition variable: every state
// change broadcasts, waiters re-check their objects. Simple, and the games
// wait rarely.
#include "win.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// --- handle table ----------------------------------------------------------------------------------
#define MAX_HANDLES 16384
static struct win_object *htab[MAX_HANDLES];
static pthread_mutex_t hlock = PTHREAD_MUTEX_INITIALIZER;

// Handles are multiples of 4 starting at 0x100 (Windows handles are too).
static uint32_t idx_to_h(uint32_t i) { return 0x100 + 4 * i; }
static int h_to_idx(uint32_t h) {
    if (h < 0x100 || (h & 3)) return -1;
    uint32_t i = (h - 0x100) / 4;
    return i < MAX_HANDLES ? (int)i : -1;
}

uint32_t win_handle_new(struct win_object *obj) {
    pthread_mutex_lock(&hlock);
    for (uint32_t i = 0; i < MAX_HANDLES; i++)
        if (!htab[i]) {
            htab[i] = obj;
            if (!obj->refs) obj->refs = 1;
            pthread_mutex_unlock(&hlock);
            return idx_to_h(i);
        }
    pthread_mutex_unlock(&hlock);
    fatal("win: out of handles");
}

struct win_object *win_handle_get(uint32_t h, enum win_htype type) {
    int i = h_to_idx(h);
    if (i < 0) return NULL;
    struct win_object *o = htab[i];
    if (!o || (type != WH_NONE && o->type != type)) return NULL;
    return o;
}

static void obj_unref(struct win_object *o) {
    if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (o->destroy) o->destroy(o);
        else free(o);
    }
}

bool win_handle_close(uint32_t h) {
    int i = h_to_idx(h);
    if (i < 0) return false;
    pthread_mutex_lock(&hlock);
    struct win_object *o = htab[i];
    htab[i] = NULL;
    pthread_mutex_unlock(&hlock);
    if (!o) return false;
    obj_unref(o);
    return true;
}

WAPI(kernel32, CloseHandle, 1) {
    if (ARG(0) == 0xfffffffe || ARG(0) == 0xffffffff) RET(1); // pseudo handles
    if (!win_handle_close(ARG(0))) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
    }
    RET(1);
}

// DuplicateHandle(srcproc, src, dstproc, *dst, access, inherit, options)
WAPI(kernel32, DuplicateHandle, 7) {
    uint32_t src = ARG(1);
    gaddr_t out = ARG(3);
    struct win_object *o = win_handle_get(src, WH_NONE);
    if (!o && src == 0xfffffffe) {
        // GetCurrentThread() pseudo handle: a real handle to the current thread
        extern uint32_t win_current_thread_handle(void);
        if (out) gwrite32(out, win_current_thread_handle());
        RET(1);
    }
    if (!o) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
    }
    __atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
    uint32_t h = win_handle_new(o);
    if (out) gwrite32(out, h);
    if (ARG(6) & 1) win_handle_close(src); // DUPLICATE_CLOSE_SOURCE
    RET(1);
}

// --- waitable objects --------------------------------------------------------------------------------
static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wcond = PTHREAD_COND_INITIALIZER;

struct waitable {
    struct win_object base;
    bool signaled;   // event, thread (finished)
    bool manual;     // event: manual reset
    int32_t count, max; // semaphore
    uint32_t owner;  // mutex: owning thread id (0 = free)
    uint32_t recursion;
    uint32_t exit_code; // thread
    char *name;
};

static struct waitable *named[256];
static int nnamed;

static struct waitable *new_waitable(enum win_htype type, const char *name, bool *existed) {
    *existed = false;
    if (name) {
        pthread_mutex_lock(&wlock);
        for (int i = 0; i < nnamed; i++)
            if (named[i] && named[i]->base.type == type && !strcmp(named[i]->name, name)) {
                __atomic_add_fetch(&named[i]->base.refs, 1, __ATOMIC_ACQ_REL);
                *existed = true;
                pthread_mutex_unlock(&wlock);
                return named[i];
            }
        pthread_mutex_unlock(&wlock);
    }
    struct waitable *w = calloc(1, sizeof *w);
    w->base.type = type;
    if (name) {
        w->name = strdup(name);
        pthread_mutex_lock(&wlock);
        if (nnamed < 256) named[nnamed++] = w;
        pthread_mutex_unlock(&wlock);
    }
    return w;
}

// Is the object signalled for this thread? Consumes the signal (auto-reset
// events, semaphores, mutex ownership) when take is set. wlock held.
static bool check(struct waitable *w, uint32_t tid, bool take) {
    switch (w->base.type) {
    case WH_EVENT:
        if (!w->signaled) return false;
        if (take && !w->manual) w->signaled = false;
        return true;
    case WH_SEMAPHORE:
        if (w->count <= 0) return false;
        if (take) w->count--;
        return true;
    case WH_MUTEX:
        if (w->owner && w->owner != tid) return false;
        if (take) w->owner = tid, w->recursion++;
        return true;
    case WH_THREAD:
    case WH_PROCESS: return w->signaled;
    default: return true; // files etc.: always signalled
    }
}

static void deadline_after(struct timespec *ts, uint32_t ms) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t ns = (uint64_t)tv.tv_usec * 1000 + (uint64_t)ms * 1000000;
    ts->tv_sec = tv.tv_sec + (time_t)(ns / 1000000000);
    ts->tv_nsec = (long)(ns % 1000000000);
}

// Wait for n objects (all or any). Returns WAIT_OBJECT_0 + i, WAIT_TIMEOUT or WAIT_FAILED.
static uint32_t wait_objects(const uint32_t *hs, uint32_t n, bool all, uint32_t ms) {
    struct waitable *w[64];
    if (n == 0 || n > 64) return 0xffffffff;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t h = hs[i];
        if (h == 0xffffffff) return 0x102; // current process: never signalled while we run
        w[i] = (struct waitable *)win_handle_get(h, WH_NONE);
        if (!w[i]) {
            win_set_last_error(ERROR_INVALID_HANDLE);
            return 0xffffffff;
        }
    }
    uint32_t tid = win_thread_id();
    struct timespec dl;
    if (ms != 0xffffffff) deadline_after(&dl, ms);
    pthread_mutex_lock(&wlock);
    for (;;) {
        if (all) {
            bool ok = true;
            for (uint32_t i = 0; i < n && ok; i++) ok = check(w[i], tid, false);
            if (ok) {
                for (uint32_t i = 0; i < n; i++) check(w[i], tid, true);
                pthread_mutex_unlock(&wlock);
                return 0;
            }
        } else
            for (uint32_t i = 0; i < n; i++)
                if (check(w[i], tid, true)) {
                    pthread_mutex_unlock(&wlock);
                    return i;
                }
        if (ms == 0) break;
        if (ms == 0xffffffff) pthread_cond_wait(&wcond, &wlock);
        else if (pthread_cond_timedwait(&wcond, &wlock, &dl) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&wlock);
    return 0x102;
}

uint32_t win_wait(uint32_t h, uint32_t ms) { return wait_objects(&h, 1, false, ms); }

WAPI(kernel32, WaitForSingleObject, 2) { RET(win_wait(ARG(0), ARG(1))); }
WAPI(kernel32, WaitForSingleObjectEx, 3) { RET(win_wait(ARG(0), ARG(1))); }

WAPI(kernel32, WaitForMultipleObjects, 4) {
    uint32_t n = ARG(0), hs[64];
    if (n > 64) RET(0xffffffff);
    for (uint32_t i = 0; i < n; i++) hs[i] = gread32(ARG(1) + 4 * i);
    RET(wait_objects(hs, n, ARG(2) != 0, ARG(3)));
}
// (alertable waits: there are no APCs)
WAPI(kernel32, WaitForMultipleObjectsEx, 5) {
    uint32_t n = ARG(0), hs[64];
    if (n > 64) RET(0xffffffff);
    for (uint32_t i = 0; i < n; i++) hs[i] = gread32(ARG(1) + 4 * i);
    RET(wait_objects(hs, n, ARG(2) != 0, ARG(3)));
}

static void signal_change(void) { pthread_cond_broadcast(&wcond); }

// CreateEventA/W(attr, manual, initial, name)
static uint32_t create_event(bool manual, bool initial, char *name) {
    bool existed;
    struct waitable *w = new_waitable(WH_EVENT, name, &existed);
    if (!existed) w->manual = manual, w->signaled = initial;
    free(name);
    win_set_last_error(existed ? ERROR_ALREADY_EXISTS : 0);
    return win_handle_new(&w->base);
}
WAPI(kernel32, CreateEventA, 4) { RET(create_event(ARG(1), ARG(2), win_astr(ARG(3)))); }
WAPI(kernel32, CreateEventW, 4) { RET(create_event(ARG(1), ARG(2), win_wstr(ARG(3)))); }

static uint32_t set_event(uint32_t h, int op) {
    struct waitable *w = (struct waitable *)win_handle_get(h, WH_EVENT);
    if (!w) return 0;
    pthread_mutex_lock(&wlock);
    if (op == 0) w->signaled = false;
    else {
        w->signaled = true;
        signal_change();
    }
    pthread_mutex_unlock(&wlock);
    if (op == 2) { // PulseEvent: release waiters, then reset
        usleep(100);
        pthread_mutex_lock(&wlock);
        w->signaled = false;
        pthread_mutex_unlock(&wlock);
    }
    return 1;
}
void win_signal_event(uint32_t h) { set_event(h, 1); }
WAPI(kernel32, SetEvent, 1) { RET(set_event(ARG(0), 1)); }
WAPI(kernel32, ResetEvent, 1) { RET(set_event(ARG(0), 0)); }
WAPI(kernel32, PulseEvent, 1) { RET(set_event(ARG(0), 2)); }

// CreateMutexA/W(attr, initialOwner, name)
static uint32_t create_mutex(bool own, char *name) {
    bool existed;
    struct waitable *w = new_waitable(WH_MUTEX, name, &existed);
    if (!existed && own) w->owner = win_thread_id(), w->recursion = 1;
    free(name);
    win_set_last_error(existed ? ERROR_ALREADY_EXISTS : 0);
    return win_handle_new(&w->base);
}
WAPI(kernel32, CreateMutexA, 3) { RET(create_mutex(ARG(1), win_astr(ARG(2)))); }
WAPI(kernel32, CreateMutexW, 3) { RET(create_mutex(ARG(1), win_wstr(ARG(2)))); }

WAPI(kernel32, ReleaseMutex, 1) {
    struct waitable *w = (struct waitable *)win_handle_get(ARG(0), WH_MUTEX);
    if (!w) RET(0);
    pthread_mutex_lock(&wlock);
    bool ok = w->owner == win_thread_id();
    if (ok && --w->recursion == 0) w->owner = 0, signal_change();
    pthread_mutex_unlock(&wlock);
    RET(ok);
}

// CreateSemaphoreA/W(attr, initial, max, name)
static uint32_t create_sem(int32_t initial, int32_t max, char *name) {
    bool existed;
    struct waitable *w = new_waitable(WH_SEMAPHORE, name, &existed);
    if (!existed) w->count = initial, w->max = max;
    free(name);
    return win_handle_new(&w->base);
}
WAPI(kernel32, CreateSemaphoreA, 4) { RET(create_sem(ARGI(1), ARGI(2), win_astr(ARG(3)))); }
WAPI(kernel32, CreateSemaphoreW, 4) { RET(create_sem(ARGI(1), ARGI(2), win_wstr(ARG(3)))); }

WAPI(kernel32, ReleaseSemaphore, 3) {
    struct waitable *w = (struct waitable *)win_handle_get(ARG(0), WH_SEMAPHORE);
    if (!w) RET(0);
    pthread_mutex_lock(&wlock);
    if (ARG(2)) gwrite32(ARG(2), (uint32_t)w->count);
    w->count += ARGI(1);
    if (w->max && w->count > w->max) w->count = w->max;
    signal_change();
    pthread_mutex_unlock(&wlock);
    RET(1);
}

// Thread objects (process.c creates them through these).
struct win_object *win_thread_object_new(void) {
    bool existed;
    struct waitable *w = new_waitable(WH_THREAD, NULL, &existed);
    w->exit_code = 0x103; // STILL_ACTIVE
    return &w->base;
}

void win_thread_finished(struct win_object *o, uint32_t code) {
    struct waitable *w = (struct waitable *)o;
    pthread_mutex_lock(&wlock);
    w->signaled = true;
    w->exit_code = code;
    signal_change();
    pthread_mutex_unlock(&wlock);
}

WAPI(kernel32, GetExitCodeThread, 2) {
    struct waitable *w = (struct waitable *)win_handle_get(ARG(0), WH_THREAD);
    if (!w) RET(0);
    gwrite32(ARG(1), w->exit_code);
    RET(1);
}

WAPI(kernel32, GetExitCodeProcess, 2) {
    struct waitable *w = (struct waitable *)win_handle_get(ARG(0), WH_PROCESS);
    if (ARG(1)) gwrite32(ARG(1), w ? w->exit_code : 0x103);
    RET(1);
}

// --- critical sections ----------------------------------------------------------------------------------
// CRITICAL_SECTION (24 bytes): the host mutex index is kept in LockSemaphore
// (offset 16), 1-based.
#define MAX_CS 65536
static pthread_mutex_t *cs_tab[MAX_CS];
static uint32_t ncs;
static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t *cs_get(gaddr_t cs) {
    uint32_t i = gread32(cs + 16);
    if (i && i <= ncs) return cs_tab[i - 1];
    // not initialised (or zeroed): create on first use
    pthread_mutex_lock(&cs_lock);
    i = gread32(cs + 16);
    if (!i || i > ncs) {
        if (ncs >= MAX_CS) fatal("win: too many critical sections");
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_t *m = malloc(sizeof *m);
        pthread_mutex_init(m, &a);
        cs_tab[ncs++] = m;
        i = ncs;
        gwrite32(cs + 16, i);
    }
    pthread_mutex_unlock(&cs_lock);
    return cs_tab[i - 1];
}

static void cs_init(gaddr_t cs) {
    memset(g2h(cs), 0, 24);
    gwrite32(cs + 4, 0xffffffff); // LockCount
    cs_get(cs);
}

WAPI(kernel32, InitializeCriticalSection, 1) { cs_init(ARG(0)); }
WAPI(kernel32, InitializeCriticalSectionAndSpinCount, 2) {
    cs_init(ARG(0));
    RET(1);
}
WAPI(kernel32, DeleteCriticalSection, 1) {} // mutexes are kept (the memory may be reused for a new one)

WAPI(kernel32, EnterCriticalSection, 1) {
    gaddr_t cs = ARG(0);
    pthread_mutex_lock(cs_get(cs));
    gwrite32(cs + 12, win_thread_id()); // OwningThread
    gwrite32(cs + 8, gread32(cs + 8) + 1); // RecursionCount
}

WAPI(kernel32, TryEnterCriticalSection, 1) {
    gaddr_t cs = ARG(0);
    if (pthread_mutex_trylock(cs_get(cs))) RET(0);
    gwrite32(cs + 12, win_thread_id());
    gwrite32(cs + 8, gread32(cs + 8) + 1);
    RET(1);
}

WAPI(kernel32, LeaveCriticalSection, 1) {
    gaddr_t cs = ARG(0);
    uint32_t rc = gread32(cs + 8);
    if (rc) gwrite32(cs + 8, --rc);
    if (!rc) gwrite32(cs + 12, 0);
    pthread_mutex_unlock(cs_get(cs));
}

// --- Interlocked ------------------------------------------------------------------------------------------------
// The guest may use them on unaligned addresses (Mono patches call
// displacements in its generated code with InterlockedExchange), which ARM's
// atomics fault on: those go through a compare-and-swap on the enclosing
// aligned 8 bytes, or a lock if the value straddles them.
enum { IL_ADD, IL_XCHG, IL_CMPXCHG };
static pthread_mutex_t il_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t interlocked(gaddr_t a, int op, uint32_t v, uint32_t cmp) {
    if (!(a & 3)) {
        uint32_t *p = g2h(a);
        switch (op) {
        case IL_ADD: return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
        case IL_XCHG: return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
        default: __atomic_compare_exchange_n(p, &cmp, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return cmp;
        }
    }
    uint32_t sh = (a & 7) * 8;
    if ((a & 7) <= 4) {
        uint64_t *p = g2h(a & ~7u), old = __atomic_load_n(p, __ATOMIC_SEQ_CST), nw;
        for (;;) {
            uint32_t cur = (uint32_t)(old >> sh), val = op == IL_ADD ? cur + v : op == IL_XCHG ? v : cur == cmp ? v : cur;
            nw = (old & ~((uint64_t)0xffffffffu << sh)) | (uint64_t)val << sh;
            if (__atomic_compare_exchange_n(p, &old, nw, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return cur;
        }
    }
    pthread_mutex_lock(&il_lock);
    uint32_t cur;
    memcpy(&cur, g2h(a), 4);
    uint32_t val = op == IL_ADD ? cur + v : op == IL_XCHG ? v : cur == cmp ? v : cur;
    memcpy(g2h(a), &val, 4);
    pthread_mutex_unlock(&il_lock);
    return cur;
}
WAPI(kernel32, InterlockedIncrement, 1) { RET(interlocked(ARG(0), IL_ADD, 1, 0) + 1); }
WAPI(kernel32, InterlockedDecrement, 1) { RET(interlocked(ARG(0), IL_ADD, (uint32_t)-1, 0) - 1); }
WAPI(kernel32, InterlockedExchange, 2) { RET(interlocked(ARG(0), IL_XCHG, ARG(1), 0)); }
WAPI(kernel32, InterlockedExchangeAdd, 2) { RET(interlocked(ARG(0), IL_ADD, ARG(1), 0)); }
WAPI(kernel32, InterlockedCompareExchange, 3) { RET(interlocked(ARG(0), IL_CMPXCHG, ARG(1), ARG(2))); }

// --- sleeping -------------------------------------------------------------------------------------------------------
WAPI(kernel32, Sleep, 1) {
    uint32_t ms = ARG(0);
    if (ms == 0) sched_yield();
    else usleep(ms == 0xffffffff ? 0x7fffffff : ms * 1000);
}
WAPI(kernel32, SleepEx, 2) {
    uint32_t ms = ARG(0);
    if (ms == 0) sched_yield();
    else usleep(ms * 1000);
    RET(0);
}
