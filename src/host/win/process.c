// Windows process: start-up (win_main), TEB/PEB, modules (LoadLibrary,
// GetProcAddress, ...), threads, TLS, exceptions and process information.
//
// Guest threads run on host threads; each has a TEB in guest memory that fs
// points at (cpu_set_thread_fs).
#include "win.h"

#include "../hobj.h"
#include "../pe.h"

#include <ctype.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAIN_STACK_SIZE (16u << 20)
#define THREAD_STACK_SIZE (2u << 20)
#define TEB_SIZE 0x1000u
#define TEB_TLS_SLOTS 0xe10u
#define TLS_MINIMUM 64

static char game_root[PATH_MAX]; // host directory of drive C:
static char exe_dir[PATH_MAX];   // host directory of the executable
static gaddr_t peb;
static gaddr_t cmdline_a, cmdline_w;
static struct pe_image *exe_img;

const char *win_game_root(void) { return game_root; }
gaddr_t win_exe_module(void) { return exe_img->base; }

// --- threads / TEB -----------------------------------------------------------------------------------------
struct wthread {
    gaddr_t teb;
    uint32_t tid;
    struct win_object *obj; // waitable thread object
    gaddr_t start, param;
    bool suspended; // created suspended, not started yet
    pthread_mutex_t m;
    pthread_cond_t c;
    // SuspendThread: the thread stops when it returns from its current or next
    // host call; while it is in one (parked), regs are its registers.
    int suspend_count;
    _Atomic(bool) parked;
    struct guest_regs *regs;
};
static _Thread_local struct wthread *self;
static uint32_t next_tid = 0x1000;
static pthread_mutex_t thr_lock = PTHREAD_MUTEX_INITIALIZER;

gaddr_t win_teb(void) { return self ? self->teb : 0; }
uint32_t win_thread_id(void) { return self ? self->tid : 0; }
void win_set_last_error(uint32_t e) {
    if (self) gwrite32(self->teb + 0x34, e);
}
uint32_t win_get_last_error(void) { return self ? gread32(self->teb + 0x34) : 0; }

static struct wthread *thread_new(void) {
    struct wthread *t = calloc(1, sizeof *t);
    pthread_mutex_init(&t->m, NULL);
    pthread_cond_init(&t->c, NULL);
    pthread_mutex_lock(&thr_lock);
    t->tid = next_tid += 4;
    pthread_mutex_unlock(&thr_lock);
    t->teb = gheap_memalign(0x1000, TEB_SIZE);
    memset(g2h(t->teb), 0, TEB_SIZE);
    gwrite32(t->teb + 0x00, 0xffffffff); // ExceptionList: end of chain
    gwrite32(t->teb + 0x18, t->teb);     // Self
    gwrite32(t->teb + 0x20, (uint32_t)getpid());
    gwrite32(t->teb + 0x24, t->tid);
    gwrite32(t->teb + 0x30, peb);
    extern struct win_object *win_thread_object_new(void);
    t->obj = win_thread_object_new();
    return t;
}

// Make t the current thread's Windows identity (TEB, stack bounds).
// Static TLS (__declspec(thread)): each image with a TLS directory gets an
// index; every thread has an array of blocks (TEB+0x2c), each a copy of the
// image's template. Only images present at start-up, as on Windows XP.
static struct pe_image *tls_imgs[16];
static int ntls;

static void tls_register(struct pe_image *img) {
    if (!img->tls_rva || ntls >= 16) return;
    gaddr_t index_addr = gread32(img->base + img->tls_rva + 8);
    if (index_addr) gwrite32(index_addr, (uint32_t)ntls);
    tls_imgs[ntls++] = img;
}

static void tls_setup_thread(struct wthread *t) {
    if (!ntls || gread32(t->teb + 0x2c)) return;
    gaddr_t arr = gheap_calloc(16, 4);
    for (int i = 0; i < ntls; i++) {
        gaddr_t d = tls_imgs[i]->base + tls_imgs[i]->tls_rva;
        uint32_t start = gread32(d), end = gread32(d + 4), zero = gread32(d + 16);
        uint32_t n = end > start ? end - start : 0;
        gaddr_t blk = gheap_calloc(1, n + zero + 16);
        if (n) memcpy(g2h(blk), g2h(start), n);
        gwrite32(arr + 4 * (uint32_t)i, blk);
    }
    gwrite32(t->teb + 0x2c, arr); // ThreadLocalStoragePointer
}

static void thread_enter(struct wthread *t, gaddr_t stack_lo, gaddr_t stack_hi) {
    self = t;
    cpu_set_thread_fs(t->teb);
    gwrite32(t->teb + 0x04, stack_hi); // StackBase
    gwrite32(t->teb + 0x08, stack_lo); // StackLimit
    tls_setup_thread(t);
}

void win_thread_register_handle(uint32_t h, void *t);
uint32_t win_current_thread_handle(void) {
    __atomic_add_fetch(&self->obj->refs, 1, __ATOMIC_ACQ_REL);
    uint32_t h = win_handle_new(self->obj);
    win_thread_register_handle(h, self);
    return h;
}

static void call_dll_mains(uint32_t reason);

static void *thread_main(void *arg) {
    struct wthread *t = arg;
    cpu_thread_attach();
    gaddr_t lo, hi;
    cpu_get_thread_stack(&lo, &hi);
    thread_enter(t, lo, hi);
    pthread_mutex_lock(&t->m);
    while (t->suspended) pthread_cond_wait(&t->c, &t->m);
    pthread_mutex_unlock(&t->m);
    call_dll_mains(2); // DLL_THREAD_ATTACH
    uint32_t code = (uint32_t)cpu_call(t->start, 1, &t->param);
    win_thread_finished(t->obj, code);
    return NULL;
}

// CreateThread(attr, stacksize, start, param, flags, *tid)
WAPI(kernel32, CreateThread, 6) {
    struct wthread *t = thread_new();
    t->start = ARG(2);
    t->param = ARG(3);
    t->suspended = (ARG(4) & 4) != 0; // CREATE_SUSPENDED
    __atomic_add_fetch(&t->obj->refs, 1, __ATOMIC_ACQ_REL); // the thread's own reference
    uint32_t h = win_handle_new(t->obj);
    // handle -> thread for ResumeThread
    extern void win_thread_register_handle(uint32_t h, void *t);
    win_thread_register_handle(h, t);
    if (ARG(5)) gwrite32(ARG(5), t->tid);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 8u << 20);
    pthread_t pt;
    if (pthread_create(&pt, &a, thread_main, t)) RET(0);
    pthread_detach(pt);
    LOGI("win: thread %#x created (start %#x)", t->tid, t->start);
    RET(h);
}

static struct {
    uint32_t h;
    struct wthread *t;
} thandles[1024];
static int nthandles;
void win_thread_register_handle(uint32_t h, void *t) {
    pthread_mutex_lock(&thr_lock);
    // Handle values are reused after CloseHandle: the new owner replaces the old.
    int i = 0;
    while (i < nthandles && thandles[i].h != h) i++;
    if (i < 1024) {
        thandles[i].h = h, thandles[i].t = t;
        if (i == nthandles) nthandles++;
    }
    pthread_mutex_unlock(&thr_lock);
}
static struct wthread *thread_by_handle(uint32_t h) {
    for (int i = 0; i < nthandles; i++)
        if (thandles[i].h == h) return thandles[i].t;
    return NULL;
}

static struct wthread *thread_of_handle(uint32_t h) { return h == 0xfffffffe ? self : thread_by_handle(h); }

WAPI(kernel32, ResumeThread, 1) {
    struct wthread *t = thread_of_handle(ARG(0));
    if (!t) RET(0xffffffff);
    pthread_mutex_lock(&t->m);
    uint32_t was;
    if (t->suspended) was = 1, t->suspended = false;
    else if ((was = (uint32_t)t->suspend_count) > 0) t->suspend_count--;
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    RET(was);
}

// Suspension happens at host-call boundaries (the CPU cannot stop a thread in
// the middle of translated code): a running thread stops when it returns from
// its next host call; one that is in a host call (waiting, usually) stays
// parked there. GetThreadContext waits until the thread is parked and returns
// the registers of that call (the return address as eip). Boehm GC in Mono
// stops the world this way.
static void suspend_enter_hook(struct guest_regs *r) {
    struct wthread *t = self;
    if (!t) return;
    t->regs = r;
    atomic_store_explicit(&t->parked, true, memory_order_release);
    if (__atomic_load_n(&t->suspend_count, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&t->m);
        pthread_cond_broadcast(&t->c);
        pthread_mutex_unlock(&t->m);
    }
}
static void suspend_exit_hook(struct guest_regs *r) {
    struct wthread *t = self;
    if (!t) return;
    if (__atomic_load_n(&t->suspend_count, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&t->m);
        while (t->suspend_count > 0) {
            t->regs = r;
            atomic_store_explicit(&t->parked, true, memory_order_release);
            pthread_cond_broadcast(&t->c);
            pthread_cond_wait(&t->c, &t->m);
        }
        pthread_mutex_unlock(&t->m);
    }
    atomic_store_explicit(&t->parked, false, memory_order_release);
}

WAPI(kernel32, SuspendThread, 1) {
    struct wthread *t = thread_of_handle(ARG(0));
    if (!t) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0xffffffff);
    }
    pthread_mutex_lock(&t->m);
    uint32_t was = (uint32_t)t->suspend_count++;
    pthread_mutex_unlock(&t->m);
    LOGD("win: SuspendThread(%#x) by %#x", t->tid, win_thread_id());
    RET(was);
}

// CONTEXT (x86): ContextFlags 0, Edi 0x9c, Esi 0xa0, Ebx 0xa4, Edx 0xa8, Ecx 0xac, Eax 0xb0,
// Ebp 0xb4, Eip 0xb8, SegCs 0xbc, EFlags 0xc0, Esp 0xc4, SegSs 0xc8
WAPI(kernel32, GetThreadContext, 2) {
    struct wthread *t = thread_of_handle(ARG(0));
    gaddr_t ctx = ARG(1);
    if (!t) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
    }
    if (t != self) {
        pthread_mutex_lock(&t->m);
        int waited = 0;
        while (!atomic_load_explicit(&t->parked, memory_order_acquire) && waited < 5000) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10000000;
            if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
            pthread_cond_timedwait(&t->c, &t->m, &ts);
            waited += 10;
        }
        pthread_mutex_unlock(&t->m);
        if (waited >= 5000) LOGE("win: GetThreadContext: thread %#x did not reach a host call in 5 s", t->tid);
    }
    struct guest_regs *g = t == self ? r : t->regs;
    if (!g) RET(0);
    LOGD("win: GetThreadContext(%#x): esp %#x eip %#x", t->tid, g->esp, gread32(g->esp));
    gwrite32(ctx + 0x9c, g->edi);
    gwrite32(ctx + 0xa0, g->esi);
    gwrite32(ctx + 0xa4, g->ebx);
    gwrite32(ctx + 0xa8, g->edx);
    gwrite32(ctx + 0xac, g->ecx);
    gwrite32(ctx + 0xb0, g->eax);
    gwrite32(ctx + 0xb4, g->ebp);
    gwrite32(ctx + 0xb8, gread32(g->esp));
    gwrite32(ctx + 0xbc, 0x1b);
    gwrite32(ctx + 0xc0, 0x202);
    gwrite32(ctx + 0xc4, g->esp);
    gwrite32(ctx + 0xc8, 0x23);
    RET(1);
}
WAPI(kernel32, SetThreadContext, 2) {
    LOGE("win: SetThreadContext is not supported");
    RET(0);
}

// OpenThread(access, inherit, tid)
WAPI(kernel32, OpenThread, 3) {
    pthread_mutex_lock(&thr_lock);
    struct wthread *t = NULL;
    for (int i = 0; i < nthandles && !t; i++)
        if (thandles[i].t && thandles[i].t->tid == ARG(2)) t = thandles[i].t;
    pthread_mutex_unlock(&thr_lock);
    if (!t) {
        win_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
    }
    __atomic_add_fetch(&t->obj->refs, 1, __ATOMIC_ACQ_REL);
    uint32_t h = win_handle_new(t->obj);
    win_thread_register_handle(h, t);
    RET(h);
}

WAPI(kernel32, ExitThread, 1) {
    win_thread_finished(self->obj, ARG(0));
    pthread_exit(NULL);
}

WAPI(kernel32, GetCurrentThread, 0) { RET(0xfffffffe); }
WAPI(kernel32, GetCurrentThreadId, 0) { RET(self->tid); }
WAPI(kernel32, GetCurrentProcess, 0) { RET(0xffffffff); }
WAPI(kernel32, GetCurrentProcessId, 0) { RET(getpid()); }
WAPI(kernel32, SetThreadPriority, 2) { RET(1); }
WAPI(kernel32, GetThreadPriority, 1) { RET(0); }
WAPI(kernel32, SetPriorityClass, 2) { RET(1); }
WAPI(kernel32, GetPriorityClass, 1) { RET(0x20); }
WAPI(kernel32, SetThreadAffinityMask, 2) { RET(1); }
WAPI(kernel32, GetLastError, 0) { RET(win_get_last_error()); }
WAPI(kernel32, SetLastError, 1) { win_set_last_error(ARG(0)); }

// --- guest calls from host threads (audio, multimedia timers) ----------------------------------------------
// One guest-attached worker runs them in order, so callbacks never run
// concurrently with each other (the callers expect a single callback thread).
struct gjob {
    gaddr_t fn;
    int n;
    uint32_t args[6];
};
static struct gjob jobs[256];
static uint32_t jhead, jtail;
static pthread_mutex_t jlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jcond = PTHREAD_COND_INITIALIZER;
static bool worker_started;

static void *job_worker(void *arg) {
    struct wthread *t = arg;
    cpu_thread_attach();
    gaddr_t lo, hi;
    cpu_get_thread_stack(&lo, &hi);
    thread_enter(t, lo, hi);
    for (;;) {
        pthread_mutex_lock(&jlock);
        while (jhead == jtail) pthread_cond_wait(&jcond, &jlock);
        struct gjob j = jobs[jhead++ % 256];
        pthread_mutex_unlock(&jlock);
        cpu_call(j.fn, j.n, j.args);
    }
    return NULL;
}

void win_call_guest_async(gaddr_t fn, int n, const uint32_t *args) {
    pthread_mutex_lock(&jlock);
    if (!worker_started) {
        worker_started = true;
        pthread_t pt;
        pthread_create(&pt, NULL, job_worker, thread_new());
        pthread_detach(pt);
    }
    if (jtail - jhead < 256) {
        struct gjob *j = &jobs[jtail++ % 256];
        j->fn = fn, j->n = n > 6 ? 6 : n;
        memcpy(j->args, args, sizeof(uint32_t) * (size_t)j->n);
        pthread_cond_signal(&jcond);
    }
    pthread_mutex_unlock(&jlock);
}

// --- TLS --------------------------------------------------------------------------------------------------------
static uint64_t tls_used;
WAPI(kernel32, TlsAlloc, 0) {
    pthread_mutex_lock(&thr_lock);
    for (uint32_t i = 0; i < TLS_MINIMUM; i++)
        if (!(tls_used & (1ull << i))) {
            tls_used |= 1ull << i;
            pthread_mutex_unlock(&thr_lock);
            RET(i);
        }
    pthread_mutex_unlock(&thr_lock);
    RET(0xffffffff);
}
WAPI(kernel32, TlsFree, 1) {
    pthread_mutex_lock(&thr_lock);
    tls_used &= ~(1ull << (ARG(0) & 63));
    pthread_mutex_unlock(&thr_lock);
    RET(1);
}
WAPI(kernel32, TlsGetValue, 1) {
    if (ARG(0) >= TLS_MINIMUM) RET(0);
    win_set_last_error(0);
    RET(gread32(self->teb + TEB_TLS_SLOTS + 4 * ARG(0)));
}
WAPI(kernel32, TlsSetValue, 2) {
    if (ARG(0) >= TLS_MINIMUM) RET(0);
    gwrite32(self->teb + TEB_TLS_SLOTS + 4 * ARG(0), ARG(1));
    RET(1);
}
// Fiber-local storage = thread-local storage (no fibers); the destructor
// callback is not run.
WAPI(kernel32, FlsAlloc, 1) {
    pthread_mutex_lock(&thr_lock);
    for (uint32_t i = 0; i < TLS_MINIMUM; i++)
        if (!(tls_used & (1ull << i))) {
            tls_used |= 1ull << i;
            pthread_mutex_unlock(&thr_lock);
            RET(i);
        }
    pthread_mutex_unlock(&thr_lock);
    RET(0xffffffff);
}
WAPI(kernel32, FlsFree, 1) {
    pthread_mutex_lock(&thr_lock);
    tls_used &= ~(1ull << (ARG(0) & 63));
    pthread_mutex_unlock(&thr_lock);
    RET(1);
}
WAPI(kernel32, FlsGetValue, 1) {
    if (ARG(0) >= TLS_MINIMUM) RET(0);
    RET(gread32(self->teb + TEB_TLS_SLOTS + 4 * ARG(0)));
}
WAPI(kernel32, FlsSetValue, 2) {
    if (ARG(0) >= TLS_MINIMUM) RET(0);
    gwrite32(self->teb + TEB_TLS_SLOTS + 4 * ARG(0), ARG(1));
    RET(1);
}
// No pointer encoding (the values only have to round-trip).
WAPI(kernel32, EncodePointer, 1) { RET(ARG(0)); }
WAPI(kernel32, DecodePointer, 1) { RET(ARG(0)); }
WAPI(kernel32, EncodeSystemPointer, 1) { RET(ARG(0)); }
WAPI(kernel32, DecodeSystemPointer, 1) { RET(ARG(0)); }

// --- modules -----------------------------------------------------------------------------------------------------
// Host-implemented system DLLs get a small fake image (headers only) so that
// HMODULE values are distinct and code that peeks at the headers finds them.
static const char *const host_dlls[] = {"kernel32.dll", "user32.dll",   "gdi32.dll",    "advapi32.dll", "winmm.dll",
                                        "ole32.dll",    "oleaut32.dll", "shell32.dll",  "comctl32.dll", "comdlg32.dll",
                                        "wsock32.dll",  "ws2_32.dll",   "opengl32.dll", "ntdll.dll",    "version.dll",
                                        "imm32.dll",    "glu32.dll",    "shlwapi.dll",  "psapi.dll",    "hid.dll",
                                        "iphlpapi.dll", "dnsapi.dll",   "winhttp.dll",  "msacm32.dll",  "mswsock.dll",
                                        "xinput1_3.dll", "msvcr90.dll", "msvcr100.dll", "steam.dll",
                                        "dinput8.dll",  "d3d8.dll",     "d3d9.dll",     "dsound.dll"};
#define NHOST (sizeof host_dlls / sizeof *host_dlls)
static gaddr_t host_mod[NHOST];

struct module {
    struct pe_image *img;
    int order; // initialisation order
};
static struct pe_image *mods[128];
static int nmods;
static pthread_mutex_t mod_lock = PTHREAD_MUTEX_INITIALIZER;

static void lower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

// "C:\path\Core" -> "core.dll"
static void module_basename(const char *name, char *out, size_t len) {
    const char *b = name;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/') b = p + 1;
    strlcpy(out, b, len);
    lower(out);
    if (!strchr(out, '.')) strlcat(out, ".dll", len);
    size_t n = strlen(out);
    if (n && out[n - 1] == '.') out[n - 1] = 0; // "name." = no extension
}

static int host_dll_index(const char *base) {
    for (size_t i = 0; i < NHOST; i++)
        if (!strcmp(base, host_dlls[i])) return (int)i;
    return -1;
}

static gaddr_t host_module(int i) {
    if (!host_mod[i]) {
        gaddr_t m = gmem_map_anywhere(GPAGE_SIZE, GPROT_RW, 0x10000);
        gwrite16(m, 0x5a4d);
        gwrite32(m + 0x3c, 0x40);
        memcpy(g2h(m + 0x40), "PE\0\0", 4);
        gwrite16(m + 0x44, 0x14c);
        gwrite16(m + 0x54, 0xe0); // SizeOfOptionalHeader
        gwrite16(m + 0x56, 0x2102);
        gwrite16(m + 0x58, 0x10b);
        gwrite32(m + 0x74, m); // ImageBase
        gwrite32(m + 0x90, GPAGE_SIZE); // SizeOfImage
        host_mod[i] = m;
    }
    return host_mod[i];
}

static struct pe_image *find_loaded(const char *base) {
    for (int i = 0; i < nmods; i++)
        if (!strcmp(mods[i]->name, base)) return mods[i];
    return NULL;
}

static gaddr_t resolve_import(const char *dll, const char *name, uint32_t ordinal);
static struct pe_image *load_pe_tree(const char *path);

// Find a DLL file: as given (relative to cwd), then next to the executable.
static char *find_dll_file(const char *name) {
    char *hp = win_host_path(name);
    struct stat st;
    if (hp && stat(hp, &st) == 0 && S_ISREG(st.st_mode)) return hp;
    free(hp);
    char base[256], path[PATH_MAX];
    module_basename(name, base, sizeof base);
    snprintf(path, sizeof path, "%s/%s", exe_dir, base);
    if (stat(path, &st) == 0) return strdup(path);
    // case-insensitive file systems make this rarely necessary; try as written
    const char *b = name;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/') b = p + 1;
    snprintf(path, sizeof path, "%s/%s", exe_dir, b);
    if (stat(path, &st) == 0) return strdup(path);
    return NULL;
}

static struct pe_image *init_order[128];
static int ninit;

// Load an image and (recursively) its imports; bind them. DllMains are not run.
static struct pe_image *load_pe_tree(const char *path) {
    struct pe_image *img = pe_load(path);
    if (!img) return NULL;
    pe_register(img);
    mods[nmods++] = img;
    tls_register(img);
    const char *deps[64];
    int nd = pe_import_dlls(img, deps, 64);
    for (int i = 0; i < nd; i++) {
        char base[256];
        module_basename(deps[i], base, sizeof base);
        if (find_loaded(base)) continue;
        char *file = host_dll_index(base) >= 0 ? NULL : find_dll_file(deps[i]);
        if (file) {
            load_pe_tree(file);
            free(file);
        } else if (host_dll_index(base) < 0)
            LOGE("win: %s imports %s, which is neither a game DLL nor implemented", img->name, deps[i]);
    }
    pe_bind_imports(img, resolve_import);
    if (img->is_dll) init_order[ninit++] = img; // dependencies first (post-order)
    return img;
}

static void run_dll_main(struct pe_image *img, uint32_t reason) {
    if (!img->entry || !img->is_dll) return;
    uint32_t args[3] = {img->base, reason, reason == 1 ? 1 : 0};
    LOGI("win: DllMain %s (%u)", img->name, reason);
    uint32_t ok = (uint32_t)cpu_call(img->entry, 3, args);
    if (reason == 1 && !ok) LOGE("win: DllMain of %s failed", img->name);
}

static void init_pending(void) {
    // (single-threaded loader; games load DLLs from the main thread)
    for (int i = 0; i < ninit; i++) {
        struct pe_image *img = init_order[i];
        if (img->initialized) continue;
        img->initialized = true;
        run_dll_main(img, 1);
    }
}

static void call_dll_mains(uint32_t reason) {
    for (int i = 0; i < ninit; i++)
        if (init_order[i]->initialized) run_dll_main(init_order[i], reason);
}

gaddr_t win_load_library(const char *name) {
    char base[256];
    module_basename(name, base, sizeof base);
    pthread_mutex_lock(&mod_lock);
    struct pe_image *img = find_loaded(base);
    if (img) {
        img->refcount++;
        pthread_mutex_unlock(&mod_lock);
        return img->base;
    }
    int hi = host_dll_index(base);
    char *file = hi >= 0 ? NULL : find_dll_file(name);
    if (!file) {
        pthread_mutex_unlock(&mod_lock);
        if (hi >= 0) return host_module(hi);
        LOGI("win: LoadLibrary(%s): not found", name);
        win_set_last_error(ERROR_MOD_NOT_FOUND);
        return 0;
    }
    img = load_pe_tree(file);
    free(file);
    if (img) img->refcount = 1;
    pthread_mutex_unlock(&mod_lock);
    if (!img) {
        win_set_last_error(ERROR_MOD_NOT_FOUND);
        return 0;
    }
    init_pending();
    return img->base;
}

struct pe_image *win_module_image(gaddr_t hmod) {
    for (int i = 0; i < nmods; i++)
        if (mods[i]->base == hmod) return mods[i];
    return NULL;
}

static int host_index_of(gaddr_t hmod) {
    for (size_t i = 0; i < NHOST; i++)
        if (host_mod[i] && host_mod[i] == hmod) return (int)i;
    return -1;
}

static gaddr_t host_proc(const char *dll, const char *name, uint32_t ordinal) {
    char full[512];
    if (name) snprintf(full, sizeof full, "%s!%s", dll, name);
    else snprintf(full, sizeof full, "%s!#%u", dll, ordinal);
    extern gaddr_t win_crt_snippet(const char *full);
    gaddr_t a = win_crt_snippet(full);
    if (!a) a = hostsym_lookup(full);
    // GL drivers look up the pixel format functions (gdi32) in their GL library
    if (!a && name && !strcmp(dll, "opengl32.dll")) {
        snprintf(full, sizeof full, "gdi32.dll!%s", name);
        a = hostsym_lookup(full);
    }
    return a;
}

static gaddr_t resolve_import(const char *dll, const char *name, uint32_t ordinal) {
    char base[256];
    module_basename(dll, base, sizeof base);
    struct pe_image *img = find_loaded(base);
    if (img) {
        const char *fwd;
        gaddr_t a = pe_export(img, name, ordinal, &fwd);
        if (!a && fwd) {
            char fdll[256];
            const char *dot = strrchr(fwd, '.');
            snprintf(fdll, sizeof fdll, "%.*s.dll", (int)(dot - fwd), fwd);
            return resolve_import(fdll, dot + 1, 0);
        }
        return a;
    }
    return host_proc(base, name, ordinal);
}

gaddr_t win_get_proc_address(gaddr_t hmod, const char *name, uint32_t ordinal) {
    struct pe_image *img = win_module_image(hmod);
    if (img) {
        const char *fwd;
        gaddr_t a = pe_export(img, name, ordinal, &fwd);
        if (!a && fwd) {
            char fdll[256];
            const char *dot = strrchr(fwd, '.');
            snprintf(fdll, sizeof fdll, "%.*s.dll", (int)(dot - fwd), fwd);
            return resolve_import(fdll, dot + 1, 0);
        }
        return a;
    }
    int hi = host_index_of(hmod);
    if (hi < 0) return 0;
    gaddr_t a = host_proc(host_dlls[hi], name, ordinal);
    if (!a) {
        // Not implemented: a stub that reports the name when called. Packers
        // resolve all imports this way and give up on NULL.
        char full[512];
        if (name) snprintf(full, sizeof full, "%s!%s", host_dlls[hi], name);
        else snprintf(full, sizeof full, "%s!#%u", host_dlls[hi], ordinal);
        LOGI("win: GetProcAddress(%s): not implemented, returning a stub", full);
        a = hostsym_missing_stub(full);
    }
    return a;
}

const char *win_module_path(gaddr_t hmod, char *buf, size_t len) {
    struct pe_image *img = hmod ? win_module_image(hmod) : exe_img;
    if (img) return win_win_path(img->path, buf, len);
    int hi = host_index_of(hmod);
    snprintf(buf, len, "C:\\WINDOWS\\SYSTEM32\\%s", hi >= 0 ? host_dlls[hi] : "unknown.dll");
    return buf;
}

static uint32_t load_library(char *name) {
    gaddr_t m = name ? win_load_library(name) : 0;
    free(name);
    return m;
}
WAPI(kernel32, LoadLibraryA, 1) { RET(load_library(win_astr(ARG(0)))); }
WAPI(kernel32, LoadLibraryW, 1) { RET(load_library(win_wstr(ARG(0)))); }
WAPI(kernel32, LoadLibraryExA, 3) { RET(load_library(win_astr(ARG(0)))); }
WAPI(kernel32, LoadLibraryExW, 3) { RET(load_library(win_wstr(ARG(0)))); }
WAPI(kernel32, FreeLibrary, 1) { RET(1); } // images stay loaded

WAPI(kernel32, GetProcAddress, 2) {
    uint32_t n = ARG(1);
    gaddr_t a = n < 0x10000 ? win_get_proc_address(ARG(0), NULL, n) : win_get_proc_address(ARG(0), ARGS(1), 0);
    if (!a) {
        LOGI("win: GetProcAddress(%#x, %s): not found", ARG(0), n < 0x10000 ? "#ordinal" : ARGS(1));
        win_set_last_error(ERROR_PROC_NOT_FOUND);
    }
    RET(a);
}

static gaddr_t get_module_handle(char *name) {
    if (!name) return exe_img->base;
    char base[256];
    module_basename(name, base, sizeof base);
    free(name);
    struct pe_image *img = find_loaded(base);
    if (img) return img->base;
    int hi = host_dll_index(base);
    if (hi >= 0) return host_module(hi);
    win_set_last_error(ERROR_MOD_NOT_FOUND);
    return 0;
}
WAPI(kernel32, GetModuleHandleA, 1) { RET(get_module_handle(win_astr(ARG(0)))); }
WAPI(kernel32, GetModuleHandleW, 1) { RET(get_module_handle(win_wstr(ARG(0)))); }

WAPI(kernel32, GetModuleFileNameA, 3) {
    char buf[PATH_MAX];
    win_module_path(ARG(0), buf, sizeof buf);
    RET(win_put_astr(ARG(1), ARG(2), buf));
}
WAPI(kernel32, GetModuleFileNameW, 3) {
    char buf[PATH_MAX];
    win_module_path(ARG(0), buf, sizeof buf);
    RET(win_put_wstr(ARG(1), ARG(2), buf));
}

WAPI(kernel32, DisableThreadLibraryCalls, 1) { RET(1); }

// --- exceptions ----------------------------------------------------------------------------------------------------
static gaddr_t unhandled_filter;
WAPI(kernel32, SetUnhandledExceptionFilter, 1) {
    gaddr_t old = unhandled_filter;
    unhandled_filter = ARG(0);
    RET(old);
}
WAPI(kernel32, UnhandledExceptionFilter, 1) { RET(0); } // EXCEPTION_CONTINUE_SEARCH
WAPI(kernel32, SetErrorMode, 1) { RET(0); }

_Noreturn void win_fatal_exception(uint32_t code, const char *what) { fatal("win: exception %#x: %s", code, what); }

// RaiseException(code, flags, nargs, args). Structured exception dispatch is
// not implemented yet: report what was thrown and stop.
WAPI(kernel32, RaiseException, 4) {
    uint32_t code = ARG(0), n = ARG(2);
    gaddr_t args = ARG(3);
    // Debugger notifications that only a debugger catches; without one the
    // raiser's own __except swallows them: MSVC's SetThreadName (0x406d1388),
    // OutputDebugString (DBG_PRINTEXCEPTION_C).
    if (code == 0x406d1388) {
        // THREADNAME_INFO: type 0x1000, name, thread id (-1: the caller)
        if (n >= 3 && gread32(args) == 0x1000 && gread32(args + 4))
            LOGI("win: thread %#x is called \"%s\"", gread32(args + 8) == 0xffffffff ? win_thread_id() : gread32(args + 8),
                 (const char *)g2h(gread32(args + 4)));
        return;
    }
    if (code == 0x40010006) return;
    char what[1024] = "";
    char where[256];
    pe_describe_addr(gread32(r->esp), where, sizeof where);
    if (code == 0xe06d7363 && n >= 3) { // MSVC C++ exception: args = magic, object, ThrowInfo
        gaddr_t obj = gread32(args + 4), ti = gread32(args + 8);
        const char *type = "?";
        if (ti) {
            gaddr_t cta = gread32(ti + 12);
            if (cta && gread32(cta)) {
                gaddr_t ct = gread32(cta + 4);
                gaddr_t td = gread32(ct + 4);
                if (td) type = g2h(td + 8);
            }
        }
        // Unreal throws const TCHAR* (wide) messages
        gaddr_t p = obj ? gread32(obj) : 0;
        char *msg = NULL;
        if (p && gmem_is_mapped(p, 2)) msg = strstr(type, "_W") || strstr(type, "PBG") || strstr(type, "PG") ? win_wstr(p) : win_astr(p);
        snprintf(what, sizeof what, "C++ exception of type %s from %s: %s", type, where, msg ? msg : "");
        free(msg);
    } else
        snprintf(what, sizeof what, "raised from %s", where);
    LOGE("win: RaiseException %#x: %s", code, what);
    // Unreal engine games: the error message is in Core's GErrorHist
    struct pe_image *core = NULL;
    for (int i = 0; i < nmods; i++)
        if (!strcmp(mods[i]->name, "core.dll")) core = mods[i];
    gaddr_t hist = core ? pe_export(core, "?GErrorHist@@3PAGA", 0, NULL) : 0;
    if (hist && gread16(hist)) {
        char *msg = win_wstr(hist);
        LOGE("win: Unreal error: %s", msg);
        free(msg);
    }
    win_fatal_exception(code, what);
}

WAPI(kernel32, RtlUnwind, 4) { fatal("win: RtlUnwind called (structured exceptions not implemented)"); }

// --- process information --------------------------------------------------------------------------------------------
WAPI(kernel32, GetCommandLineA, 0) { RET(cmdline_a); }
WAPI(kernel32, GetCommandLineW, 0) { RET(cmdline_w); }

// GetStartupInfoA/W(STARTUPINFO*): 68 bytes
static void startup_info(gaddr_t p) {
    memset(g2h(p), 0, 68);
    gwrite32(p, 68);
}
WAPI(kernel32, GetStartupInfoA, 1) { startup_info(ARG(0)); }
WAPI(kernel32, GetStartupInfoW, 1) { startup_info(ARG(0)); }

WAPI(kernel32, ExitProcess, 1) {
    LOGI("win: ExitProcess(%u)", ARG(0));
    fflush(NULL);
    _exit((int)ARG(0));
}
WAPI(kernel32, TerminateProcess, 2) {
    if (ARG(0) == 0xffffffff) {
        LOGI("win: TerminateProcess(self, %u) from %#x", ARG(1), gread32(r->esp));
        fflush(NULL);
        _exit((int)ARG(1));
    }
    RET(0);
}

// Windows XP SP3
WAPI(kernel32, GetVersion, 0) { RET(0x0a280105); } // build 2600, 5.1
static uint32_t version_ex(gaddr_t p, bool wide) {
    uint32_t size = gread32(p);
    gwrite32(p + 4, 5);
    gwrite32(p + 8, 1);
    gwrite32(p + 12, 2600);
    gwrite32(p + 16, 2); // VER_PLATFORM_WIN32_NT
    if (wide) win_put_wstr(p + 20, 128, "Service Pack 3");
    else win_put_astr(p + 20, 128, "Service Pack 3");
    uint32_t ext = wide ? 20 + 256 : 20 + 128;
    if (size > ext) { // OSVERSIONINFOEX
        gwrite16(p + ext, 3);
        gwrite16(p + ext + 2, 0);
        gwrite16(p + ext + 4, 0x100);
        gwrite8(p + ext + 6, 1); // VER_NT_WORKSTATION
    }
    return 1;
}
WAPI(kernel32, GetVersionExA, 1) { RET(version_ex(ARG(0), false)); }
WAPI(kernel32, GetVersionExW, 1) { RET(version_ex(ARG(0), true)); }

// GetSystemInfo(SYSTEM_INFO*)
WAPI(kernel32, GetSystemInfo, 1) {
    gaddr_t p = ARG(0);
    memset(g2h(p), 0, 36);
    gwrite32(p + 4, 0x1000);        // dwPageSize
    gwrite32(p + 8, 0x10000);       // lpMinimumApplicationAddress
    gwrite32(p + 12, 0x7ffeffff);   // lpMaximumApplicationAddress
    gwrite32(p + 16, 1);            // active processor mask
    gwrite32(p + 20, 1);            // number of processors
    gwrite32(p + 24, 586);          // PROCESSOR_INTEL_PENTIUM
    gwrite32(p + 28, 0x10000);      // allocation granularity
    gwrite16(p + 32, 6);            // processor level
    gwrite16(p + 34, 0x0801);
}

WAPI(kernel32, IsProcessorFeaturePresent, 1) {
    switch (ARG(0)) {
    case 2:  // PF_COMPARE_EXCHANGE_DOUBLE
    case 3:  // PF_MMX_INSTRUCTIONS_AVAILABLE
    case 6:  // PF_XMMI_INSTRUCTIONS_AVAILABLE (SSE)
    case 10: // PF_XMMI64_INSTRUCTIONS_AVAILABLE (SSE2)
    case 8:  // PF_RDTSC_INSTRUCTION_AVAILABLE
        RET(1);
    default: RET(0);
    }
}

WAPI(kernel32, IsDebuggerPresent, 0) { RET(0); }
WAPI(kernel32, OutputDebugStringA, 1) { LOGI("win: debug: %s", ARGS(0)); }
WAPI(kernel32, OutputDebugStringW, 1) {
    char *s = win_wstr(ARG(0));
    LOGI("win: debug: %s", s);
    free(s);
}

// --- start-up -------------------------------------------------------------------------------------------------------
static gaddr_t make_cmdline(int argc, char **argv) {
    char exe_win[PATH_MAX];
    win_win_path(exe_img->path, exe_win, sizeof exe_win);
    size_t cap = strlen(exe_win) + 3;
    for (int i = 1; i < argc; i++) cap += strlen(argv[i]) + 3;
    char *s = malloc(cap + 1);
    snprintf(s, cap + 1, "\"%s\"", exe_win);
    for (int i = 1; i < argc; i++) {
        strlcat(s, " ", cap + 1);
        bool q = strchr(argv[i], ' ') != NULL;
        if (q) strlcat(s, "\"", cap + 1);
        strlcat(s, argv[i], cap + 1);
        if (q) strlcat(s, "\"", cap + 1);
    }
    // parameters handed over by a starter program (ShellExecuteEx), as written
    const char *tail = getenv("DXH_WIN_CMDLINE_TAIL");
    if (tail && *tail) {
        s = realloc(s, cap + strlen(tail) + 2);
        strcat(s, " ");
        strcat(s, tail);
    }
    uint32_t wl = win_wlen_utf8(s) + 1;
    cmdline_w = gheap_alloc(wl * 2);
    win_put_wstr(cmdline_w, wl, s);
    cmdline_a = gheap_alloc((uint32_t)strlen(s) + 1);
    win_put_astr(cmdline_a, (uint32_t)strlen(s) + 1, s);
    LOGI("win: command line %s", s);
    free(s);
    return cmdline_a;
}

int win_main(int argc, char **argv) {
    char *exe = realpath(argv[0], NULL);
    if (!exe) fatal("cannot find %s", argv[0]);
    strlcpy(exe_dir, exe, sizeof exe_dir);
    strlcpy(exe_dir, dirname(exe_dir), sizeof exe_dir);
    // Drive C: is the game's root folder: the parent of a "System" (Unreal) or
    // "bin" folder holding the executable, else the executable's folder.
    const char *root = getenv("DXH_WIN_ROOT");
    if (root) strlcpy(game_root, root, sizeof game_root);
    else {
        strlcpy(game_root, exe_dir, sizeof game_root);
        const char *last = strrchr(exe_dir, '/');
        if (last && (!strcasecmp(last + 1, "system") || !strcasecmp(last + 1, "bin")))
            game_root[last - exe_dir] = 0;
    }
    if (chdir(exe_dir)) LOGE("win: cannot change to %s", exe_dir);
    LOGI("win: executable %s, drive C: = %s", exe, game_root);

    gmem_init(false, false);
    // The executable first: it is usually not relocatable and wants its base.
    exe_img = pe_load(exe);
    if (!exe_img) fatal("cannot load %s", exe);
    if (exe_img->is_dll) fatal("%s is a DLL", exe);
    cpu_init();
    cpu_windows_guest();
    thunk_enter_hook = suspend_enter_hook;
    thunk_exit_hook = suspend_exit_hook;
    hobj_init();
    thunks_init();

    peb = gheap_memalign(0x1000, 0x1000);
    memset(g2h(peb), 0, 0x1000);
    gwrite32(peb + 0x08, exe_img->base); // ImageBaseAddress
    gwrite32(peb + 0x18, gheap_alloc(16)); // ProcessHeap (see heap.c)
    gwrite32(peb + 0xa4, 5);             // OSMajorVersion
    gwrite32(peb + 0xa8, 1);             // OSMinorVersion
    gwrite16(peb + 0xac, 2600);          // OSBuildNumber
    gwrite32(peb + 0xb0, 2);             // OSPlatformId

    // main thread
    gaddr_t stack_lo = gmem_map_anywhere(MAIN_STACK_SIZE, GPROT_RW, 0);
    if (!stack_lo) fatal("no memory for the main stack");
    cpu_set_thread_stack(stack_lo, stack_lo + MAIN_STACK_SIZE);
    struct wthread *t = thread_new();
    thread_enter(t, stack_lo, stack_lo + MAIN_STACK_SIZE);
    make_cmdline(argc, argv);
    win_user_init(); // after the main thread's identity exists

    pe_register(exe_img);
    mods[nmods++] = exe_img;
    exe_img->refcount = 1;
    const char *deps[64];
    int nd = pe_import_dlls(exe_img, deps, 64);
    for (int i = 0; i < nd; i++) {
        char base[256];
        module_basename(deps[i], base, sizeof base);
        if (find_loaded(base) || host_dll_index(base) >= 0) continue;
        char *file = find_dll_file(deps[i]);
        if (file) {
            load_pe_tree(file);
            free(file);
        } else
            LOGE("win: %s imports %s, which is neither a game DLL nor implemented", exe_img->name, deps[i]);
    }
    pe_bind_imports(exe_img, resolve_import);
    tls_register(exe_img);
    tls_setup_thread(self);
    init_pending();

    LOGI("win: starting %s at %#x", exe_img->name, exe_img->entry);
    uint32_t rc = (uint32_t)cpu_call(exe_img->entry, 0, NULL);
    LOGI("win: entry point returned %u", rc);
    fflush(NULL);
    _exit((int)rc);
}
