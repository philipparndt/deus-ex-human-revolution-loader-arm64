// Guest <-> host calls for x86_64 guests.
//
// Guest -> host: the core leaves with X64_STUB when rip is outside the guest
// images. Generic calls map SysV registers to AAPCS64 one to one (rdi, rsi,
// rdx, rcx, r8, r9 -> x0-x5, two stack words -> x6, x7, xmm0-7 -> q0-7), which
// is exact for scalar arguments. Functions where that is wrong (variadics,
// struct arguments, setjmp, dyld, TLV, ObjC dispatch) are "specials": they are
// bound to addresses in a reserved PROT_NONE range and dispatched by index.
//
// Host -> guest: guest text is mapped without execute permission. A host call
// into it faults; the signal handler redirects the thread to dx64_guest_entry
// (asm.S), which runs the guest with the reverse register mapping.
#include "x64.h"
#include <pthread/qos.h>

#include <CoreVideo/CoreVideo.h>
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <IOSurface/IOSurface.h>
#include <math.h>

#include <dlfcn.h>
#include <stdatomic.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int g_trace;

void dlog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

// --- per-thread guest context -------------------------------------------------------------------

#define STOP_ADDR 0xdead0000ull
#define GUEST_STACK (16u << 20)

struct gctx {
    struct x64_state st;
    struct x64_engine *eng;
    uint8_t *stack_lo, *stack_hi;
    int depth;
    pthread_t thread;
    uint64_t last_host; // target of the latest host call (DX64_DUMP_AT)
};

// All guest thread contexts (DX64_DUMP_AT diagnostics).
#define MAX_CTX 1024
static struct gctx *g_ctxs[MAX_CTX];
static pthread_mutex_t g_ctx_lock = PTHREAD_MUTEX_INITIALIZER;

static __thread struct gctx *t_ctx;
static pthread_key_t ctx_key;

static void ctx_free(void *p) {
    struct gctx *c = p;
    pthread_mutex_lock(&g_ctx_lock);
    for (int i = 0; i < MAX_CTX; i++)
        if (g_ctxs[i] == c)
            g_ctxs[i] = NULL;
    pthread_mutex_unlock(&g_ctx_lock);
    dxcpu64_engine_free(c->eng);
    munmap(c->stack_lo, c->stack_hi - c->stack_lo);
    free(c);
}

static struct gctx *ctx_get(void) {
    if (t_ctx)
        return t_ctx;
    struct gctx *c;
    if (posix_memalign((void **)&c, 64, sizeof *c))
        abort();
    memset(c, 0, sizeof *c);
    c->eng = dxcpu64_engine_new();
    size_t sz = pthread_main_np() ? 4 * GUEST_STACK : GUEST_STACK;
    c->stack_lo = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    c->stack_hi = c->stack_lo + sz;
    mprotect(c->stack_lo, 0x4000, PROT_NONE); // guard
    c->st.flags = 0x202;
    c->st.mxcsr = 0x1f80;
    c->st.x87.empty = 0xff;
    c->st.x87.cw = 0x37f;
    c->st.gpr[RSP] = (uint64_t)c->stack_hi - 0x1000; // headroom for stack-argument reads
    c->thread = pthread_self();
    // Game threads run as user-interactive (performance cores first): fewer long frames
    // in MD. DX64_QOS=off keeps the default, DX64_QOS=initiated one class lower.
    const char *qos = getenv("DX64_QOS");
    if (!pthread_main_np() && !(qos && !strcmp(qos, "off")))
        pthread_set_qos_class_self_np(qos && *qos == 'i' ? QOS_CLASS_USER_INITIATED : QOS_CLASS_USER_INTERACTIVE, 0);
    t_ctx = c;
    pthread_setspecific(ctx_key, c);
    pthread_mutex_lock(&g_ctx_lock);
    for (int i = 0; i < MAX_CTX; i++)
        if (!g_ctxs[i]) {
            g_ctxs[i] = c;
            break;
        }
    pthread_mutex_unlock(&g_ctx_lock);
    return c;
}

struct x64_state *bridge_state(void) {
    return &ctx_get()->st;
}

bool is_guest_code(uint64_t a) {
    for (int i = 0; i < g_nimgs; i++)
        if (a >= g_imgs[i]->text_lo && a < g_imgs[i]->text_hi)
            return true;
    return false;
}

// --- specials ----------------------------------------------------------------------------------

#define SPECIAL_MAX 65536
#define SPECIAL_STRIDE 16

struct special {
    const char *name;
    special_fn fn;
    void *host;            // host function (signature calls), NULL for pure specials
    const struct sig *sig; // signature for host
};

static uint8_t *special_base;
static struct special specials[SPECIAL_MAX];
static int nspecials;

struct name_ent {
    const char *name;
    uint64_t addr;
    struct name_ent *next;
};
static struct name_ent *name_tab[4096];

static unsigned hash_str(const char *s) {
    unsigned h = 5381;
    while (*s)
        h = h * 33 + (unsigned char)*s++;
    return h;
}

static uint64_t name_find(const char *name) {
    for (struct name_ent *e = name_tab[hash_str(name) % 4096]; e; e = e->next)
        if (!strcmp(e->name, name))
            return e->addr;
    return 0;
}

static void name_add(const char *name, uint64_t addr) {
    struct name_ent *e = malloc(sizeof *e);
    e->name = strdup(name);
    e->addr = addr;
    unsigned h = hash_str(name) % 4096;
    e->next = name_tab[h];
    name_tab[h] = e;
}

static uint64_t special_new(const char *name, special_fn fn, void *host, const struct sig *sig) {
    if (nspecials >= SPECIAL_MAX)
        bridge_fatal("too many specials");
    int i = nspecials++;
    specials[i].name = strdup(name);
    specials[i].fn = fn;
    specials[i].host = host;
    specials[i].sig = sig;
    return (uint64_t)(special_base + (size_t)i * SPECIAL_STRIDE);
}

// name is the C symbol without the leading underscore.
void bridge_special(const char *name, special_fn f) {
    char sym[512];
    snprintf(sym, sizeof sym, "_%s", name);
    uint64_t a = special_new(sym, f, NULL, NULL);
    name_add(sym, a);
}

uint64_t bridge_special_addr(const char *name) {
    char sym[512];
    snprintf(sym, sizeof sym, "_%s", name);
    return name_find(sym);
}

static void missing_call(struct x64_state *st);
static __thread const char *t_cur_special;

// --- calls -----------------------------------------------------------------------------------

void bridge_generic_call(void *fn, struct x64_state *st) {
    struct hostcall hc;
    const uint64_t *sp = (const uint64_t *)st->gpr[RSP];
    hc.x[0] = st->gpr[RDI];
    hc.x[1] = st->gpr[RSI];
    hc.x[2] = st->gpr[RDX];
    hc.x[3] = st->gpr[RCX];
    hc.x[4] = st->gpr[R8];
    hc.x[5] = st->gpr[R9];
    hc.x[6] = sp[1];
    hc.x[7] = sp[2];
    hc.x8 = 0;
    memcpy(hc.q, st->xmm, sizeof hc.q);
    hc.nstack = 8;
    memcpy(hc.stack, sp + 3, 8 * 8);
    dx64_call_host(fn, &hc);
    st->gpr[RAX] = hc.rx[0];
    st->gpr[RDX] = hc.rx[1];
    memcpy(st->xmm[0], hc.rq[0], 16);
    memcpy(st->xmm[1], hc.rq[1], 16);
}

static void host_call_inner(struct x64_state *st);
static __thread uint64_t t_w2_last;
static const char *host_name(uint64_t target);
static const char *g_trace_fn; // DX64_TRACE_FN=substring: log matching host calls with arguments and result
static void host_call_traced(struct x64_state *st);
static int g_glcheck; // DX64_GLCHECK=1: log GL errors after each gl* host call

static void host_call(struct x64_state *st) {
    uint64_t w2 = dxcpu64_watch2();
    uint64_t target = st->rip;
    if (w2 && t_w2_last != *(uint64_t *)w2)
        dlog("[watch2] %#llx changed in guest code before host call to %#llx: %#llx\n", (unsigned long long)w2,
             (unsigned long long)target, (unsigned long long)*(uint64_t *)w2);
    if (g_trace_fn || g_glcheck)
        host_call_traced(st);
    else
        host_call_inner(st);
    if (w2 && *(uint64_t *)w2 != (t_w2_last = *(uint64_t *)w2) + 0) {
    }
    if (w2) {
        uint64_t now = *(uint64_t *)w2;
        static __thread uint64_t prev;
        if (prev && prev != now) {
            Dl_info di;
            dlog("[watch2] around host call %s (%#llx): %#llx -> %#llx\n",
                 target >= (uint64_t)special_base && target < (uint64_t)special_base + (size_t)SPECIAL_MAX * SPECIAL_STRIDE
                     ? specials[(target - (uint64_t)special_base) / SPECIAL_STRIDE].name
                     : (dladdr((void *)target, &di) && di.dli_sname ? di.dli_sname : "?"),
                 (unsigned long long)target, (unsigned long long)prev, (unsigned long long)now);
        }
        prev = now;
        t_w2_last = now;
    }
}



static void host_call_traced(struct x64_state *st) {
    uint64_t target = st->rip;
    const char *n = host_name(target);
    if (g_glcheck) {
        uint64_t a[6] = {st->gpr[RDI], st->gpr[RSI], st->gpr[RDX], st->gpr[RCX], st->gpr[R8], st->gpr[R9]};
        host_call_inner(st);
        if (n[0] == 'g' && n[1] == 'l' && strcmp(n, "glGetError")) {
            GLenum e = glGetError();
            if (e) {
                char b[64];
                dlog("[gl error] %#x after %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx) from %s\n", e, n,
                     (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                     (unsigned long long)a[3], (unsigned long long)a[4], (unsigned long long)a[5],
                     img_describe(*(uint64_t *)(st->gpr[RSP] - 8), b, sizeof b));
            }
        }
        return;
    }
    if (!strstr(n, g_trace_fn)) {
        host_call_inner(st);
        return;
    }
    char b[64];
    uint64_t ret = *(uint64_t *)st->gpr[RSP];
    dlog("[call %.3f] %s(%#llx, %#llx, %#llx, %#llx) from %s\n", clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6, n,
         (unsigned long long)st->gpr[RDI],
         (unsigned long long)st->gpr[RSI], (unsigned long long)st->gpr[RDX], (unsigned long long)st->gpr[RCX],
         img_describe(ret, b, sizeof b));
    host_call_inner(st);
    dlog("[call] %s -> %#llx\n", n, (unsigned long long)st->gpr[RAX]);
}

static void host_call_inner(struct x64_state *st) {
    uint64_t target = st->rip;
    if (t_ctx)
        t_ctx->last_host = target;
    uint64_t ret = *(uint64_t *)st->gpr[RSP];
    if (target >= (uint64_t)special_base && target < (uint64_t)special_base + (size_t)SPECIAL_MAX * SPECIAL_STRIDE) {
        struct special *s = &specials[(target - (uint64_t)special_base) / SPECIAL_STRIDE];
        if (g_trace)
            dlog("[host] %s\n", s->name);
        if (g_prof)
            prof_count(s->name);
        st->rip = 0;
        t_cur_special = s->name;
        if (s->fn)
            s->fn(st);
        else
            sig_call_host(s->sig, s->host, st);
        if (st->rip)
            return; // the handler redirected execution (tail call into guest code)
    } else {
        if (g_trace) {
            Dl_info di;
            char b[64];
            dlog("[host] %s from %s\n", dladdr((void *)target, &di) && di.dli_sname ? di.dli_sname : "?",
                 img_describe(ret, b, sizeof b));
        }
        if (g_prof) {
            Dl_info di;
            prof_count(dladdr((void *)target, &di) && di.dli_sname ? di.dli_sname : "?");
        }
        if (target < 0x10000)
            bridge_fatal("guest called %#llx (from %s)", (unsigned long long)target,
                         img_describe(ret, (char[64]){0}, 64));
        uint64_t g = objc_closure_target(target);
        if (!g)
            g = thunk_target(target);
        if (g) {
            st->rip = g; // host-callable closure of a guest function: stay in the guest
            return;
        }
        bridge_generic_call((void *)target, st);
        // plain host function: translated code may call it directly from now on
        static int direct = -1;
        if (direct < 0)
            direct = !g_trace && !g_glcheck && !getenv("DX64_NODIRECT");
        // DX64_TRACE_FN only needs the matching functions on the slow (traced) path
        int use_direct = direct;
        if (use_direct && g_trace_fn) {
            Dl_info di;
            if (dladdr((void *)target, &di) && di.dli_sname && strstr(di.dli_sname, g_trace_fn))
                use_direct = 0;
        }
        if (use_direct)
            dxcpu64_host_direct(target);
    }
    st->rip = ret;
    st->gpr[RSP] += 8;
}

static void dump_state(struct x64_state *st) {
    char b[128], d[128];
    dlog("  rip %s", img_describe(st->rip, b, sizeof b));
    if (is_guest_code(st->rip)) {
        dxcpu64_disasm(st->rip, d, sizeof d);
        dlog("  %s", d);
    }
    dlog("\n");
    static const char *n[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    for (int i = 0; i < 16; i++)
        dlog("  %-3s %016llx%s", n[i], (unsigned long long)st->gpr[i], i % 4 == 3 ? "\n" : "");
    // DX64_PEEK=off,off,...: qwords at main-image offsets (debugging)
    const char *peek = getenv("DX64_PEEK");
    while (peek && *peek && g_nimgs) {
        uint64_t off = strtoull(peek, (char **)&peek, 16);
        uint64_t a = g_imgs[0]->base + off;
        dlog("  [%#llx] = %#llx\n", (unsigned long long)off, (unsigned long long)*(uint64_t *)a);
        if (*peek == ',')
            peek++;
        else
            break;
    }
    // Return addresses on the stack (heuristic backtrace)
    const uint64_t *sp = (const uint64_t *)st->gpr[RSP];
    int k = 0;
    for (int i = 0; i < 2048 && k < 32; i++)
        if (is_guest_code(sp[i])) {
            dlog("  [rsp+%#x] %s\n", i * 8, img_describe(sp[i], b, sizeof b));
            k++;
        }
}

void guest_run(struct x64_state *st) {
    struct gctx *c = ctx_get();
    for (;;) {
        uint32_t e = dxcpu64_run(c->eng, st, STOP_ADDR);
        if (e == X64_STOP)
            return;
        if (e == X64_STUB) {
            host_call(st);
            continue;
        }
        dlog("guest: exit %u (%s) at fault address %#llx\n", e,
             e == X64_FAULT ? "fault" : e == X64_UNIMPL ? "unimplemented" : e == X64_HALT ? "halt" : "?",
             (unsigned long long)st->fault_addr);
        dump_state(st);
        abort();
    }
}

void guest_invoke(uint64_t fn, struct gcall *g) {
    struct gctx *c = ctx_get();
    struct x64_state saved = c->st;
    struct x64_state *st = &c->st;
    c->depth++;
    uint64_t sp = ((st->gpr[RSP] - 256 - g->stack_len) & ~15ull) - 8;
    *(uint64_t *)sp = STOP_ADDR;
    if (g->stack_len)
        memcpy((void *)(sp + 8), g->stack, g->stack_len);
    st->gpr[RSP] = sp;
    st->gpr[RDI] = g->gpr[0];
    st->gpr[RSI] = g->gpr[1];
    st->gpr[RDX] = g->gpr[2];
    st->gpr[RCX] = g->gpr[3];
    st->gpr[R8] = g->gpr[4];
    st->gpr[R9] = g->gpr[5];
    st->gpr[RAX] = 8; // al: vector registers used (variadic callees)
    memcpy(st->xmm, g->xmm, sizeof g->xmm);
    st->rip = fn;
    guest_run(st);
    g->rax = st->gpr[RAX];
    g->rdx = st->gpr[RDX];
    memcpy(g->xmm0, st->xmm[0], 16);
    memcpy(g->xmm1, st->xmm[1], 16);
    if (!(st->x87.empty & (1u << st->x87.top)))
        g->st0 = st->x87.st[st->x87.top];
    uint32_t mxcsr = st->mxcsr;
    c->st = saved;
    c->st.mxcsr = mxcsr;
    c->depth--;
}

uint64_t guest_call(uint64_t fn, int nargs, const uint64_t *args) {
    struct gcall g;
    memset(&g, 0, sizeof g);
    for (int i = 0; i < nargs && i < 6; i++)
        g.gpr[i] = args[i];
    guest_invoke(fn, &g);
    return g.rax;
}

// Host called guest code (fault redirect, asm.S).
struct cbframe {
    uint64_t x[8], x8, lr;
    uint8_t q[8][16];
    uint64_t target, stackargs;
    uint64_t rx[2];
    uint8_t rq[4][16];
};

void dx64_guest_callback(struct cbframe *f) {
    struct gcall g;
    memset(&g, 0, sizeof g);
    memcpy(g.gpr, f->x, 6 * 8);
    memcpy(g.xmm, f->q, sizeof g.xmm);
    uint64_t stk[10];
    stk[0] = f->x[6];
    stk[1] = f->x[7];
    memcpy(stk + 2, (void *)f->stackargs, 8 * 8);
    g.stack = stk;
    g.stack_len = sizeof stk;
    if (g_trace > 1) {
        char b[64];
        dlog("[callback] %s\n", img_describe(f->target, b, sizeof b));
    }
    guest_invoke(f->target, &g);
    f->rx[0] = g.rax;
    f->rx[1] = g.rdx;
    memcpy(f->rq[0], g.xmm0, 16);
    memcpy(f->rq[1], g.xmm1, 16);
    memset(f->rq[2], 0, 32);
}

void dx64_guest_entry(void);

// Translated code orders guest memory with ldapr / stlr (TSO), which fault on
// accesses crossing a 16-byte boundary where x86 just works: emulate those.
static bool fix_misaligned(ucontext_t *uc, uint64_t pc) {
    if (!pc || (pc & 3))
        return false;
    uint32_t insn = *(const uint32_t *)pc;
    bool ld = (insn & 0x3FFFFC00u) == 0x38BFC000u; // ldapr{b,h,,}
    bool st = (insn & 0x3FFFFC00u) == 0x089FFC00u; // stlr{b,h,,}
    if (!ld && !st)
        return false;
    unsigned size = 1u << (insn >> 30), rn = (insn >> 5) & 31, rt = insn & 31;
    uint64_t *x = uc->uc_mcontext->__ss.__x;
    uint64_t addr = rn == 31 ? uc->uc_mcontext->__ss.__sp : x[rn];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (ld) {
        uint64_t v = 0;
        memcpy(&v, (const void *)addr, size);
        if (rt < 29)
            x[rt] = v;
        else if (rt == 29)
            uc->uc_mcontext->__ss.__fp = v;
        else if (rt == 30)
            uc->uc_mcontext->__ss.__lr = v;
    } else {
        uint64_t v = rt == 31 ? 0 : rt == 29 ? uc->uc_mcontext->__ss.__fp : rt == 30 ? uc->uc_mcontext->__ss.__lr : x[rt];
        memcpy((void *)addr, &v, size);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uc->uc_mcontext->__ss.__pc = pc + 4;
    return true;
}

// DX64_CBSTATS=<seconds>: which host callers still reach guest code through the
// fault path (candidates for host thunks), and how often misaligned accesses are emulated.
#define CBS_N 256
static _Atomic uint64_t cbs_key[CBS_N], cbs_n[CBS_N], cbs_mis;
static bool g_cbstats;
static void cbs_add(uint64_t lr) {
    for (unsigned i = (unsigned)(lr >> 2) % CBS_N, k = 0; k < CBS_N; k++, i = (i + 1) % CBS_N) {
        uint64_t e = 0;
        if (cbs_key[i] == lr || atomic_compare_exchange_strong(&cbs_key[i], &e, lr) || e == lr) {
            cbs_n[i]++;
            return;
        }
    }
}
static void *cbs_thread(void *arg) {
    int secs = (int)(intptr_t)arg;
    pthread_setname_np("dx64-cbstats");
    for (;;) {
        sleep(secs);
        char line[4096];
        int o = snprintf(line, sizeof line, "[cbstats] misaligned %llu;", (unsigned long long)atomic_exchange(&cbs_mis, 0));
        for (int i = 0; i < CBS_N; i++) {
            uint64_t n = atomic_exchange(&cbs_n[i], 0);
            if (!n || o > (int)sizeof line - 200)
                continue;
            Dl_info di;
            const char *nm = dladdr((void *)cbs_key[i], &di) && di.dli_sname ? di.dli_sname : "?";
            const char *lib = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
            o += snprintf(line + o, sizeof line - o, " %s(%s)=%llu", nm, lib ? lib + 1 : "?", (unsigned long long)n);
        }
        dlog("%s\n", line);
    }
    return NULL;
}

static void on_fault(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = ucv;
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    if ((uint64_t)si->si_addr == pc && is_guest_code(pc)) {
        if (g_cbstats)
            cbs_add(uc->uc_mcontext->__ss.__lr);
        uc->uc_mcontext->__ss.__x[16] = pc;
        uc->uc_mcontext->__ss.__pc = (uint64_t)dx64_guest_entry;
        return;
    }
    if (sig == SIGBUS && fix_misaligned(uc, pc)) {
        cbs_mis++;
        return;
    }
    char b[128];
    dlog("\n*** signal %d at host pc %#llx, address %p\n", sig, (unsigned long long)pc, si->si_addr);
    Dl_info di;
    if (dladdr((void *)pc, &di))
        dlog("    in %s (%s)\n", di.dli_sname ? di.dli_sname : "?", di.dli_fname);
    {
        mach_vm_address_t ra = (mach_vm_address_t)si->si_addr;
        mach_vm_size_t rs = 0;
        vm_region_extended_info_data_t info;
        mach_msg_type_number_t cnt = VM_REGION_EXTENDED_INFO_COUNT;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &ra, &rs, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &cnt, &obj) ==
            KERN_SUCCESS)
            dlog("    region %#llx-%#llx prot %d tag %u share %d\n", (unsigned long long)ra, (unsigned long long)(ra + rs),
                 info.protection, info.user_tag, info.share_mode);
    }
    if (t_ctx) {
        dlog("    guest state (depth %d, main thread %d, guest stack %p-%p):\n", t_ctx->depth, pthread_main_np(),
             t_ctx->stack_lo, t_ctx->stack_hi);
        dump_state(&t_ctx->st);
    }
    (void)b;
    signal(sig, SIG_DFL);
}

// --- fatal ----------------------------------------------------------------------------------

void bridge_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "dxhost64: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    if (t_ctx)
        dump_state(&t_ctx->st);
    abort();
}

static void missing_call(struct x64_state *st) {
    uint64_t ret = *(uint64_t *)st->gpr[RSP];
    char b[64];
    bridge_fatal("call of unresolved import %s (returning to %s)", t_cur_special, img_describe(ret, b, sizeof b));
}

// --- symbol resolution ---------------------------------------------------------------------------

// Host libraries named by guest load commands, opened once.
static void *host_lib(const char *path) {
    static struct {
        char *path;
        void *h;
    } libs[256];
    static int nlibs;
    for (int i = 0; i < nlibs; i++)
        if (!strcmp(libs[i].path, path))
            return libs[i].h;
    void *h = dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
    if (!h && g_trace)
        dlog("bridge: host library %s not available\n", path);
    if (nlibs < 256) {
        libs[nlibs].path = strdup(path);
        libs[nlibs].h = h;
        nlibs++;
    }
    return h;
}

uint64_t bridge_resolve(const char *name, const char *from_lib, bool weak) {
    uint64_t v = name_find(name);
    if (v)
        return v;
    // Guest builds of system libraries (libc++, libc++abi, libunwind).
    for (int i = 0; i < g_nimgs; i++)
        if (g_imgs[i]->system && (v = img_export(g_imgs[i], name)))
            return v;
    if (!strcmp(name, "___objc_personality_v0")) {
        // The ObjC personality defers to the C++ one for C++ exceptions.
        for (int i = 0; i < g_nimgs; i++)
            if (g_imgs[i]->system && (v = img_export(g_imgs[i], "___gxx_personality_v0")))
                return v;
    }
    const char *csig = sig_c_signature(name);
    char host_name[512];
    snprintf(host_name, sizeof host_name, "%s", name + (name[0] == '_'));
    void *lh = from_lib && from_lib[0] == '/' ? host_lib(from_lib) : NULL;
    void *h = lh ? dlsym(lh, host_name) : NULL;
    if (!h)
        h = dlsym(RTLD_DEFAULT, host_name);
    if (!h) {
        char *dollar = strchr(host_name, '$');
        if (dollar) {
            *dollar = 0; // $INODE64, $DARWIN_EXTSN, ...: arm64 has one variant
            h = dlsym(RTLD_DEFAULT, host_name);
        }
    }
    if (h && csig) {
        v = special_new(name, NULL, h, sig_parse(csig));
        name_add(name, v);
        return v;
    }
    if (h)
        return (uint64_t)h;
    if (!strcmp(name, "__objc_empty_vtable"))
        return 0;
    if (weak)
        return 0;
    if (g_trace || getenv("DX64_MISSING"))
        dlog("bridge: unresolved %s (%s)\n", name, from_lib);
    v = special_new(name, missing_call, NULL, NULL);
    name_add(name, v);
    return v;
}

// --- TLV (thread-local variables) -------------------------------------------------------------

struct tlv_desc {
    uint64_t thunk, key, offset;
};
struct tlv_img {
    pthread_key_t key;
    uint64_t tmpl;
    size_t init_size, size;
};

static void tlv_get_addr(struct x64_state *st) {
    struct tlv_desc *d = (struct tlv_desc *)st->gpr[RDI];
    struct tlv_img *t = (struct tlv_img *)d->key;
    uint8_t *p = pthread_getspecific(t->key);
    if (!p) {
        p = calloc(1, t->size ? t->size : 1);
        memcpy(p, (void *)t->tmpl, t->init_size);
        pthread_setspecific(t->key, p);
    }
    st->gpr[RAX] = (uint64_t)p + d->offset;
}

void bridge_setup_tlv(struct img64 *img) {
    if (!(img->flags & MH_HAS_TLV_DESCRIPTORS))
        return;
    const struct mach_header_64 *mh = (const void *)img->file;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    uint64_t lo = UINT64_MAX, hi = 0, init_hi = 0;
    struct tlv_desc *descs = NULL;
    size_t ndescs = 0;
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd != LC_SEGMENT_64)
            continue;
        const struct segment_command_64 *sc = (const void *)c;
        const struct section_64 *s = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++) {
            uint32_t type = s[k].flags & SECTION_TYPE;
            uint64_t a = s[k].addr + img->slide;
            if (type == S_THREAD_LOCAL_VARIABLES) {
                descs = (struct tlv_desc *)a;
                ndescs = s[k].size / sizeof *descs;
            } else if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
                if (a < lo)
                    lo = a;
                if (a + s[k].size > hi)
                    hi = a + s[k].size;
                if (type == S_THREAD_LOCAL_REGULAR && a + s[k].size > init_hi)
                    init_hi = a + s[k].size;
            }
        }
    }
    if (!descs)
        return;
    struct tlv_img *t = calloc(1, sizeof *t);
    pthread_key_create(&t->key, free);
    t->tmpl = lo == UINT64_MAX ? 0 : lo;
    t->size = hi > lo ? hi - lo : 0;
    t->init_size = init_hi > lo ? init_hi - lo : 0;
    uint64_t thunk = bridge_special_addr("tlv_get_addr");
    for (size_t i = 0; i < ndescs; i++) {
        descs[i].thunk = thunk;
        descs[i].key = (uint64_t)t;
    }
    img->tlv_key = t;
}

static void sp_tlv_atexit(struct x64_state *st) {
    (void)st; // thread-local destructors: not run (threads rarely end in the game)
}

// --- setjmp / longjmp on the guest state ------------------------------------------------------

// x86_64 Darwin jmp_buf layout: rbx, rbp, rsp, r12, r13, r14, r15, rip, mxcsr/fpucw, sigmask
static void sp_setjmp(struct x64_state *st) {
    uint64_t *jb = (uint64_t *)st->gpr[RDI];
    jb[0] = st->gpr[RBX];
    jb[1] = st->gpr[RBP];
    jb[2] = st->gpr[RSP] + 8; // as after the return
    jb[3] = st->gpr[R12];
    jb[4] = st->gpr[R13];
    jb[5] = st->gpr[R14];
    jb[6] = st->gpr[R15];
    jb[7] = *(uint64_t *)st->gpr[RSP];
    ((uint32_t *)jb)[16] = st->mxcsr;
    st->gpr[RAX] = 0;
}

static void sp_longjmp(struct x64_state *st) {
    uint64_t *jb = (uint64_t *)st->gpr[RDI];
    uint64_t v = (uint32_t)st->gpr[RSI];
    st->gpr[RBX] = jb[0];
    st->gpr[RBP] = jb[1];
    st->gpr[RSP] = jb[2];
    st->gpr[R12] = jb[3];
    st->gpr[R13] = jb[4];
    st->gpr[R14] = jb[5];
    st->gpr[R15] = jb[6];
    st->rip = jb[7];
    st->mxcsr = ((uint32_t *)jb)[16];
    st->gpr[RAX] = v ? v : 1;
}

// --- dyld --------------------------------------------------------------------------------------

static void sp_dyld_image_count(struct x64_state *st) {
    st->gpr[RAX] = (uint64_t)g_nimgs;
}
static void sp_dyld_get_image_header(struct x64_state *st) {
    uint32_t i = (uint32_t)st->gpr[RDI];
    st->gpr[RAX] = i < (uint32_t)g_nimgs ? g_imgs[i]->base : 0;
}
static void sp_dyld_get_image_vmaddr_slide(struct x64_state *st) {
    uint32_t i = (uint32_t)st->gpr[RDI];
    st->gpr[RAX] = i < (uint32_t)g_nimgs ? (uint64_t)g_imgs[i]->slide : 0;
}
static void sp_dyld_get_image_name(struct x64_state *st) {
    uint32_t i = (uint32_t)st->gpr[RDI];
    st->gpr[RAX] = i < (uint32_t)g_nimgs ? (uint64_t)g_imgs[i]->path : 0;
}
static void sp_dyld_register_add(struct x64_state *st) {
    uint64_t cb = st->gpr[RDI];
    // Only user: the game's crash reporter (Breakpad), which maps image memory
    // with mach_vm_map at 4 KB granularity. Not needed; off unless asked for.
    if (!getenv("DX64_DYLD_ADD_IMAGE"))
        return;
    for (int i = 0; i < g_nimgs; i++) {
        uint64_t a[2] = {g_imgs[i]->base, (uint64_t)g_imgs[i]->slide};
        guest_call(cb, 2, a);
    }
}
static void sp_nop0(struct x64_state *st) {
    st->gpr[RAX] = 0;
}

struct dyld_unwind_sections64 {
    uint64_t mh, dwarf_section, dwarf_section_length, compact_unwind_section, compact_unwind_section_length;
};
static void sp_dyld_find_unwind_sections(struct x64_state *st) {
    struct img64 *img = img_by_addr(st->gpr[RDI]);
    struct dyld_unwind_sections64 *u = (void *)st->gpr[RSI];
    if (!img) {
        st->gpr[RAX] = 0;
        return;
    }
    memset(u, 0, sizeof *u);
    u->mh = img->base;
    uint64_t a, s;
    if (img_section(img, "__TEXT", "__eh_frame", &a, &s)) {
        u->dwarf_section = a;
        u->dwarf_section_length = s;
    }
    if (img_section(img, "__TEXT", "__unwind_info", &a, &s)) {
        u->compact_unwind_section = a;
        u->compact_unwind_section_length = s;
    }
    st->gpr[RAX] = 1;
}

// Mach-O queries on the guest main executable (header and load commands are
// mapped with __TEXT; addresses in them are unslid, as the APIs return them).
static const struct load_command *find_lc(const struct mach_header_64 *mh, const char *seg, const char *sect,
                                          const struct section_64 **out_sect) {
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
        const struct load_command *c = (const void *)lc;
        if (c->cmd != LC_SEGMENT_64)
            continue;
        const struct segment_command_64 *sc = (const void *)c;
        if (strncmp(sc->segname, seg, 16))
            continue;
        if (!sect)
            return c;
        const struct section_64 *s = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++)
            if (!strncmp(s[k].sectname, sect, 16)) {
                *out_sect = &s[k];
                return c;
            }
    }
    return NULL;
}

static void sp_getsectbyname(struct x64_state *st) {
    const struct section_64 *s = NULL;
    find_lc((const void *)g_imgs[0]->base, (const char *)st->gpr[RDI], (const char *)st->gpr[RSI], &s);
    st->gpr[RAX] = (uint64_t)s;
}

static void sp_getsegbyname(struct x64_state *st) {
    st->gpr[RAX] = (uint64_t)find_lc((const void *)g_imgs[0]->base, (const char *)st->gpr[RDI], NULL, NULL);
}

static void sp_getsectbynamefromheader_64(struct x64_state *st) {
    const struct section_64 *s = NULL;
    find_lc((const void *)st->gpr[RDI], (const char *)st->gpr[RSI], (const char *)st->gpr[RDX], &s);
    st->gpr[RAX] = (uint64_t)s;
}

static void sp_getsectiondata(struct x64_state *st) {
    const struct section_64 *s = NULL;
    struct img64 *img = img_by_addr(st->gpr[RDI]);
    find_lc((const void *)st->gpr[RDI], (const char *)st->gpr[RSI], (const char *)st->gpr[RDX], &s);
    if (s && img) {
        *(uint64_t *)st->gpr[RCX] = s->size;
        st->gpr[RAX] = s->addr + img->slide;
    } else
        st->gpr[RAX] = 0;
}

static void sp_getsegmentdata(struct x64_state *st) {
    const struct segment_command_64 *sc = (const void *)find_lc((const void *)st->gpr[RDI], (const char *)st->gpr[RSI], NULL, NULL);
    struct img64 *img = img_by_addr(st->gpr[RDI]);
    if (sc && img) {
        *(uint64_t *)st->gpr[RDX] = sc->vmsize;
        st->gpr[RAX] = sc->vmaddr + img->slide;
    } else
        st->gpr[RAX] = 0;
}

static void sp_NSGetExecutablePath(struct x64_state *st) {
    char *buf = (char *)st->gpr[RDI];
    uint32_t *size = (uint32_t *)st->gpr[RSI];
    size_t n = strlen(g_exe_path) + 1;
    if (*size < n) {
        *size = (uint32_t)n;
        st->gpr[RAX] = (uint64_t)-1;
        return;
    }
    memcpy(buf, g_exe_path, n);
    st->gpr[RAX] = 0;
}

// --- dlopen / dlsym ----------------------------------------------------------------------------

static bool is_guest_handle(void *h) {
    for (int i = 0; i < g_nimgs; i++)
        if ((void *)g_imgs[i] == h)
            return true;
    return false;
}

static void sp_dlopen(struct x64_state *st) {
    const char *path = (const char *)st->gpr[RDI];
    int mode = (int)st->gpr[RSI];
    if (!path) {
        st->gpr[RAX] = (uint64_t)g_imgs[0];
        return;
    }
    void *sh;
    if (steam64_dlopen(path, &sh)) { // steamclient.dylib: steam.c
        dlog("dlopen(%s) -> steam64\n", path);
        st->gpr[RAX] = (uint64_t)sh;
        return;
    }
    struct img64 *img = img_open_guest(path);
    if (!img && path[0] != '/' && path[0] != '@') {
        char p[2048];
        snprintf(p, sizeof p, "@executable_path/../Frameworks/%s", path);
        img = img_open_guest(p);
    }
    if (img) {
        img_weak_bind_all();
        img_run_initializers(img);
        dlog("dlopen(%s) -> guest image\n", path);
        st->gpr[RAX] = (uint64_t)img;
        return;
    }
    void *h = dlopen(path, mode);
    dlog("dlopen(%s) -> host %p\n", path, h);
    st->gpr[RAX] = (uint64_t)h;
}

static void sp_dlsym(struct x64_state *st) {
    void *h = (void *)st->gpr[RDI];
    const char *sym = (const char *)st->gpr[RSI];
    char name[512];
    snprintf(name, sizeof name, "_%s", sym);
    uint64_t v = 0;
    if (steam64_dlsym(h, sym, &v))
        ;
    else if (is_guest_handle(h))
        v = img_export((struct img64 *)h, name);
    else {
        for (int i = 0; i < g_nimgs && !v; i++)
            v = img_export(g_imgs[i], name);
        if (!v) {
            v = name_find(name);
            if (!v) {
                void *hv = dlsym(h, sym);
                if (hv)
                    v = bridge_resolve(name, "", true);
            }
        }
    }
    if (g_trace)
        dlog("dlsym(%s) = %#llx\n", sym, (unsigned long long)v);
    st->gpr[RAX] = v;
}

static void sp_dlclose(struct x64_state *st) {
    void *h = (void *)st->gpr[RDI];
    st->gpr[RAX] = is_guest_handle(h) || steam64_dlclose(h) ? 0 : (uint64_t)dlclose(h);
}

typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} gdl_info;

static void sp_dladdr(struct x64_state *st) {
    uint64_t a = st->gpr[RDI];
    gdl_info *info = (gdl_info *)st->gpr[RSI];
    struct img64 *img = img_by_addr(a);
    if (img) {
        info->dli_fname = img->path;
        info->dli_fbase = (void *)img->base;
        info->dli_sname = NULL;
        info->dli_saddr = NULL;
        st->gpr[RAX] = 1;
        return;
    }
    st->gpr[RAX] = (uint64_t)dladdr((void *)a, (Dl_info *)info);
}

// --- signals and exception ports ------------------------------------------------------------

static void sp_sigaction(struct x64_state *st) {
    int sig = (int)st->gpr[RDI];
    struct sigaction *act = (struct sigaction *)st->gpr[RSI], *old = (struct sigaction *)st->gpr[RDX];
    if (old)
        memset(old, 0, sizeof *old);
    if (act && (act->sa_handler == SIG_IGN || act->sa_handler == SIG_DFL) && sig != SIGSEGV && sig != SIGBUS)
        sigaction(sig, act, NULL);
    else if (act && g_trace)
        dlog("sigaction(%d): guest handler ignored\n", sig);
    st->gpr[RAX] = 0;
}

static void sp_signal(struct x64_state *st) {
    int sig = (int)st->gpr[RDI];
    void *h = (void *)st->gpr[RSI];
    if ((h == SIG_IGN || h == SIG_DFL) && sig != SIGSEGV && sig != SIGBUS)
        signal(sig, h);
    st->gpr[RAX] = 0;
}

static void sp_swap_exception_ports(struct x64_state *st) {
    // task/thread_swap_exception_ports(task, mask, new_port, behavior, flavor, masks, count, ...):
    // the guest's crash reporter would take EXC_BAD_ACCESS away from the fault-call path.
    uint32_t *count = *(uint32_t **)(st->gpr[RSP] + 8);
    if (count)
        *count = 0;
    st->gpr[RAX] = KERN_SUCCESS;
}

// --- executable memory created by the guest ----------------------------------------------------

// The guest decrypts or generates x86 code at run time: memory it makes
// executable becomes guest code (the host never executes it).
static void guest_exec_range(uint64_t a, uint64_t len) {
    if (!len)
        return;
    dlog("bridge: guest code at %#llx-%#llx\n", (unsigned long long)a, (unsigned long long)(a + len));
    dxcpu64_add_code(a, a + len);
    struct img64 *img = calloc(1, sizeof *img); // so that is_guest_code and img_describe know it
    char name[64];
    snprintf(name, sizeof name, "jit@%llx", (unsigned long long)a);
    img->path = img->install_name = strdup(name);
    img->lo = img->text_lo = img->base = a;
    img->hi = img->text_hi = a + len;
    if (g_nimgs < 64)
        g_imgs[g_nimgs++] = img;
}

// The guest sees 4 KB pages (as on x86, and under Rosetta); host pages are 16 KB.
// Protections are emulated: guest code is never executed by the host, so only
// "becomes executable" matters (it turns the range into guest code). Host
// pages stay readable and writable.
static uint64_t g_page4k = 4096;

// pthread_setschedparam: logged; DX64_SCHED=keep ignores the game's priority
// changes (threads keep the default), DX64_SCHED=high raises every request to
// the maximum of its policy.
static void sp_setschedparam(struct x64_state *st) {
    pthread_t t = (pthread_t)st->gpr[RDI];
    int pol = (int)st->gpr[RSI];
    struct sched_param sp = *(struct sched_param *)st->gpr[RDX];
    const char *mode = getenv("DX64_SCHED");
    char name[64] = "";
    pthread_getname_np(t, name, sizeof name);
    if (mode)
        dlog("bridge: pthread_setschedparam(%s, policy %d, prio %d) %s\n", name, pol, sp.sched_priority, mode);
    // MD toggles its threads between 31 and 33 dozens of times a second; on macOS that
    // only costs (fewer >100 ms frames when ignored). DX64_SCHED=pass applies it.
    if (!mode || !strcmp(mode, "keep")) {
        st->gpr[RAX] = 0;
        return;
    }
    if (mode && !strcmp(mode, "high"))
        sp.sched_priority = sched_get_priority_max(pol);
    st->gpr[RAX] = (uint32_t)pthread_setschedparam(t, pol, &sp);
}

// --- host thunks for guest callbacks --------------------------------------------------------
// A guest function pointer handed to a host API is called by host code through a
// fault plus signal (on_fault), several microseconds per call. Hot callbacks
// (CFAllocator, qsort comparators) get a stub from the asm.S pool instead.
#define THUNK_MAX 1024
extern uint8_t dx64_thunks[];
uint64_t dx64_thunk_targets[THUNK_MAX];
static int g_nthunks;
static pthread_mutex_t g_thunk_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t host_thunk(uint64_t g) {
    if (!g || !is_guest_code(g))
        return g;
    pthread_mutex_lock(&g_thunk_lock);
    int i;
    for (i = 0; i < g_nthunks; i++)
        if (dx64_thunk_targets[i] == g)
            break;
    if (i == g_nthunks) {
        if (g_nthunks == THUNK_MAX) {
            pthread_mutex_unlock(&g_thunk_lock);
            return g; // pool exhausted: the fault path still works
        }
        __atomic_store_n(&dx64_thunk_targets[i], g, __ATOMIC_RELEASE);
        g_nthunks++;
    }
    pthread_mutex_unlock(&g_thunk_lock);
    return (uint64_t)(dx64_thunks + (size_t)i * 16);
}

uint64_t thunk_target(uint64_t h) {
    if (h < (uint64_t)dx64_thunks || h >= (uint64_t)dx64_thunks + THUNK_MAX * 16 || (h & 15))
        return 0;
    return dx64_thunk_targets[(h - (uint64_t)dx64_thunks) / 16];
}

static void sp_qsort(struct x64_state *st) {
    qsort((void *)st->gpr[RDI], st->gpr[RSI], st->gpr[RDX],
          (int (*)(const void *, const void *))host_thunk(st->gpr[RCX]));
}

static void sp_cfallocator_create(struct x64_state *st) {
    CFAllocatorContext c = *(CFAllocatorContext *)st->gpr[RSI];
    c.retain = (CFAllocatorRetainCallBack)host_thunk((uint64_t)c.retain);
    c.release = (CFAllocatorReleaseCallBack)host_thunk((uint64_t)c.release);
    c.copyDescription = (CFAllocatorCopyDescriptionCallBack)host_thunk((uint64_t)c.copyDescription);
    c.allocate = (CFAllocatorAllocateCallBack)host_thunk((uint64_t)c.allocate);
    c.reallocate = (CFAllocatorReallocateCallBack)host_thunk((uint64_t)c.reallocate);
    c.deallocate = (CFAllocatorDeallocateCallBack)host_thunk((uint64_t)c.deallocate);
    c.preferredSize = (CFAllocatorPreferredSizeCallBack)host_thunk((uint64_t)c.preferredSize);
    st->gpr[RAX] = (uint64_t)CFAllocatorCreate((CFAllocatorRef)st->gpr[RDI], &c);
}

// Without an active display (screen asleep, locked) CVDisplayLinkCreateWithActiveCGDisplays
// fails and the game waits for frames forever; a link on the main display still ticks.
static void sp_cvlink_create(struct x64_state *st) {
    CVDisplayLinkRef *out = (CVDisplayLinkRef *)st->gpr[RDI];
    CVReturn r = CVDisplayLinkCreateWithActiveCGDisplays(out);
    if (r != kCVReturnSuccess) {
        r = CVDisplayLinkCreateWithCGDisplay(CGMainDisplayID(), out);
        dlog("bridge: no active display, display link on the main display (%d)\n", r);
    }
    st->gpr[RAX] = (uint32_t)r;
}

// DX64_PROF frame pacing: CGLFlushDrawable (Feral's swap thread) marks frames;
// as a special it is counted by host_call_inner.
static void sp_cgl_flush_plain(struct x64_state *st) {
    if (!g_prof) {
        extern void frame_mark(void);
        frame_mark(); // frame count for input playback (counted by host_call_inner otherwise)
    }
    st->gpr[RAX] = (uint32_t)CGLFlushDrawable((CGLContextObj)st->gpr[RDI]);
}

// DX64_SHOT=<dir>[,<seconds>]: on CGLFlushDrawable, save the back buffer as PPM
// every few seconds (screen recording is not available to the tools).
static IOSurfaceRef g_surfaces[8];
static int g_nsurfaces;
static void sp_iosurface_create(struct x64_state *st) {
    IOSurfaceRef r = IOSurfaceCreate((CFDictionaryRef)st->gpr[RDI]);
    if (r && g_nsurfaces < 8)
        g_surfaces[g_nsurfaces++] = (IOSurfaceRef)CFRetain(r);
    st->gpr[RAX] = (uint64_t)r;
}
static void shot_surfaces(const char *dir, int n) {
    for (int i = 0; i < g_nsurfaces; i++) {
        IOSurfaceRef sf = g_surfaces[i];
        size_t w = IOSurfaceGetWidth(sf), h = IOSurfaceGetHeight(sf), bpe = IOSurfaceGetBytesPerElement(sf);
        size_t bpr = IOSurfaceGetBytesPerRow(sf);
        OSType fmt = IOSurfaceGetPixelFormat(sf);
        if (bpe != 4 && bpe != 8)
            continue;
        IOSurfaceLock(sf, kIOSurfaceLockReadOnly, NULL);
        const uint8_t *base = IOSurfaceGetBaseAddress(sf);
        char path[600];
        snprintf(path, sizeof path, "%s/surf%d_%03d.ppm", dir, i, n);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%zu %zu\n255\n", w, h);
            for (size_t y = 0; y < h; y++)
                for (size_t x = 0; x < w; x++) {
                    const uint8_t *p = base + y * bpr + x * bpe;
                    uint8_t rgb[3];
                    if (bpe == 8) { // RGBA16F: take the high bytes as a rough preview
                        const uint16_t *q = (const uint16_t *)p;
                        for (int c = 0; c < 3; c++) {
                            uint16_t hv = q[c];
                            int e = (hv >> 10) & 31;
                            float v = e ? ldexpf(1.0f + (hv & 1023) / 1024.0f, e - 15) : 0;
                            rgb[c] = v >= 1 ? 255 : (uint8_t)(v * 255);
                        }
                    } else if (fmt == 'BGRA' || fmt == 0) {
                        rgb[0] = p[2], rgb[1] = p[1], rgb[2] = p[0];
                    } else {
                        rgb[0] = p[0], rgb[1] = p[1], rgb[2] = p[2];
                    }
                    fwrite(rgb, 1, 3, f);
                }
            fclose(f);
        }
        IOSurfaceUnlock(sf, kIOSurfaceLockReadOnly, NULL);
        dlog("bridge: surface %d %zux%zu fmt %.4s bpe %zu -> %s\n", i, w, h, (char *)&fmt, bpe, path);
    }
}

static void *h_cgl_flush;
static void sp_cgl_flush(struct x64_state *st) {
    static const char *dir;
    static int every = 5, n;
    static double next;
    if (!dir) {
        const char *e = getenv("DX64_SHOT");
        static char d[512];
        snprintf(d, sizeof d, "%s", e ? e : "");
        char *c = strchr(d, ',');
        if (c) {
            *c = 0;
            every = atoi(c + 1);
        }
        dir = d;
    }
    double now = CFAbsoluteTimeGetCurrent();
    if (*dir && now >= next) {
        next = now + every;
        GLint vp[4] = {0}, fb = 0, dfb = 0;
        GLenum err0 = glGetError();
        glGetIntegerv(GL_VIEWPORT, vp);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &fb);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dfb);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        GLenum fbst = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
        GLint backing[2] = {0};
        CGLGetParameter((CGLContextObj)st->gpr[RDI], kCGLCPSurfaceBackingSize, backing);
        dlog("bridge: flush ctx %#llx current %p, fb read %d draw %d, default fb status %#x, err before %#x, backing %dx%d, thread main %d\n",
             (unsigned long long)st->gpr[RDI], (void *)CGLGetCurrentContext(), fb, dfb, fbst, err0, backing[0], backing[1], pthread_main_np());
        glReadBuffer(GL_BACK);
        int w = vp[2], h = vp[3];
        if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
            uint8_t *px = malloc((size_t)w * h * 4);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
            char path[600];
            snprintf(path, sizeof path, "%s/shot%03d.ppm", dir, n++);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", w, h);
                for (int y = h - 1; y >= 0; y--)
                    for (int x = 0; x < w; x++)
                        fwrite(px + ((size_t)y * w + x) * 4, 1, 3, f);
                fclose(f);
            }
            dlog("bridge: screenshot %s (%dx%d, gl error %#x)\n", path, w, h, glGetError());
            shot_surfaces(dir, n - 1);
            free(px);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
    }
    st->gpr[RAX] = (uint32_t)CGLFlushDrawable((CGLContextObj)st->gpr[RDI]);
    (void)h_cgl_flush;
}

static void sp_getpagesize(struct x64_state *st) {
    st->gpr[RAX] = 4096;
}

static void sp_sysconf(struct x64_state *st) {
    int name = (int)st->gpr[RDI];
    st->gpr[RAX] = name == _SC_PAGESIZE ? 4096 : (uint64_t)sysconf(name);
}

static void sp_mprotect(struct x64_state *st) {
    uint64_t a = st->gpr[RDI], len = st->gpr[RSI];
    int prot = (int)st->gpr[RDX];
    if (g_trace || getenv("DX64_MEMLOG"))
        dlog("mprotect(%#llx, %#llx, %d)\n", (unsigned long long)a, (unsigned long long)len, prot);
    if (prot & PROT_EXEC) {
        if (!is_guest_code(a))
            guest_exec_range(a, len);
        else
            dxcpu64_add_code(a, a + len); // bump the generation: code may have changed
    }
    if (prot != PROT_NONE) {
        uint64_t lo = a & ~0x3fffull, hi = (a + len + 0x3fff) & ~0x3fffull;
        mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE);
    }
    st->gpr[RAX] = 0;
}

// File mappings at 4 KB-aligned offsets: map from the 16 KB page below and
// return the pointer moved by the difference (remembered for munmap).
static struct {
    uint64_t user, real, len;
} g_maps[1024];
static pthread_mutex_t g_maps_lock = PTHREAD_MUTEX_INITIALIZER;

static void sp_mmap(struct x64_state *st) {
    uint64_t addr = st->gpr[RDI], len = st->gpr[RSI];
    int prot = (int)st->gpr[RDX], flags = (int)st->gpr[RCX], fd = (int)st->gpr[R8];
    off_t off = (off_t)st->gpr[R9];
    bool exec = prot & PROT_EXEC;
    if (exec)
        prot = (prot & ~PROT_EXEC) | PROT_READ;
    uint64_t delta = (uint64_t)off & 0x3fff;
    if (flags & MAP_FIXED)
        delta = addr & 0x3fff; // must equal off & 0x3fff for a valid mapping
    void *p;
    if (delta) {
        p = mmap((void *)(addr - ((flags & MAP_FIXED) ? delta : 0)), len + delta, prot, flags, fd, off - (off_t)delta);
        if (p != MAP_FAILED) {
            pthread_mutex_lock(&g_maps_lock);
            for (int i = 0; i < 1024; i++)
                if (!g_maps[i].user) {
                    g_maps[i].user = (uint64_t)p + delta;
                    g_maps[i].real = (uint64_t)p;
                    g_maps[i].len = len + delta;
                    break;
                }
            pthread_mutex_unlock(&g_maps_lock);
            p = (uint8_t *)p + delta;
        }
    } else
        p = mmap((void *)addr, len, prot, flags, fd, off);
    if (g_trace || getenv("DX64_MEMLOG"))
        dlog("mmap(%#llx, %#llx, %d, %#x, %d, %#llx) = %p\n", (unsigned long long)addr, (unsigned long long)len, prot,
             (unsigned)flags, fd, (unsigned long long)off, p);
    if (exec && p != MAP_FAILED)
        guest_exec_range((uint64_t)p, len);
    st->gpr[RAX] = (uint64_t)p;
}

static void sp_munmap(struct x64_state *st) {
    uint64_t a = st->gpr[RDI], len = st->gpr[RSI];
    pthread_mutex_lock(&g_maps_lock);
    for (int i = 0; i < 1024; i++)
        if (g_maps[i].user == a) {
            uint64_t r = g_maps[i].real, l = g_maps[i].len;
            g_maps[i].user = 0;
            pthread_mutex_unlock(&g_maps_lock);
            st->gpr[RAX] = (uint64_t)(int64_t)munmap((void *)r, l);
            return;
        }
    pthread_mutex_unlock(&g_maps_lock);
    // 4 KB granularity: unmap only whole host pages inside the range.
    uint64_t lo = (a + 0x3fff) & ~0x3fffull, hi = (a + len) & ~0x3fffull;
    if (hi > lo)
        munmap((void *)lo, hi - lo);
    st->gpr[RAX] = 0;
}

static void sp_vm_protect(struct x64_state *st) {
    // vm_protect(task, address, size, set_maximum, new_protection)
    uint64_t a = st->gpr[RSI], len = st->gpr[RDX];
    int prot = (int)st->gpr[R8];
    if (prot & VM_PROT_EXECUTE) {
        if (!is_guest_code(a))
            guest_exec_range(a, len);
        else
            dxcpu64_add_code(a, a + len);
    }
    st->gpr[RAX] = KERN_SUCCESS;
}

// --- init -------------------------------------------------------------------------------------

static const char *host_name(uint64_t target) {
    if (target >= (uint64_t)special_base && target < (uint64_t)special_base + (size_t)SPECIAL_MAX * SPECIAL_STRIDE)
        return specials[(target - (uint64_t)special_base) / SPECIAL_STRIDE].name;
    Dl_info di;
    return dladdr((void *)target, &di) && di.dli_sname ? di.dli_sname : "?";
}

// DX64_DUMP_AT=<seconds>[,<interval>]: print every guest thread's latest host
// call and the guest return addresses on its stack (hangs).
static void *dump_thread(void *arg) {
    const char *spec = arg;
    int at = atoi(spec);
    const char *comma = strchr(spec, ',');
    int every = comma ? atoi(comma + 1) : 0;
    sleep(at);
    for (;;) {
        dlog("=== guest threads at %ds\n", at);
        pthread_mutex_lock(&g_ctx_lock);
        for (int i = 0; i < MAX_CTX; i++) {
            struct gctx *c = g_ctxs[i];
            if (!c)
                continue;
            char name[64] = "";
            pthread_getname_np(c->thread, name, sizeof name);
            char b[128];
            dlog("-- thread %d '%s' depth %d last host call %s, rip %s\n", i, name, c->depth, host_name(c->last_host),
                 img_describe(c->st.rip, b, sizeof b));
            const uint64_t *sp = (const uint64_t *)c->st.gpr[RSP];
            int k = 0;
            for (int j = 0; j < 4096 && k < 14 && (uint8_t *)(sp + j) < c->stack_hi; j++)
                if (is_guest_code(sp[j])) {
                    dlog("     [rsp+%#x] %s\n", j * 8, img_describe(sp[j], b, sizeof b));
                    k++;
                }
        }
        pthread_mutex_unlock(&g_ctx_lock);
        if (!every)
            break;
        sleep(every);
        at += every;
    }
    return NULL;
}

// SIGABRT (std::terminate after an uncaught guest exception, assert): print the
// aborting guest thread's state and return addresses, then abort for real.
static void on_abort(int sig) {
    struct gctx *c = t_ctx;
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    dlog("=== SIGABRT in thread '%s'%s\n", name, c ? "" : " (no guest context)");
    if (c) {
        dlog("  last host call %s, depth %d\n", host_name(c->last_host), c->depth);
        dump_state(&c->st);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void bridge_init(void) {
    if (dxcpu64_state_size() != sizeof(struct x64_state))
        bridge_fatal("x64_state layout mismatch: Rust %zu, C %zu", dxcpu64_state_size(), sizeof(struct x64_state));
    pthread_key_create(&ctx_key, ctx_free);
    special_base = mmap(NULL, (size_t)SPECIAL_MAX * SPECIAL_STRIDE, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    g_trace = getenv("DX64_TRACE") ? atoi(getenv("DX64_TRACE")) : 0;
    prof_init();
    g_trace_fn = getenv("DX64_TRACE_FN");
    g_glcheck = getenv("DX64_GLCHECK") != NULL;
    signal(SIGABRT, on_abort);
    if (getenv("DX64_DUMP_AT")) {
        pthread_t t;
        pthread_create(&t, NULL, dump_thread, getenv("DX64_DUMP_AT"));
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);

    bridge_special("tlv_get_addr", tlv_get_addr);
    bridge_special("_tlv_bootstrap", tlv_get_addr);
    bridge_special("_tlv_atexit", sp_tlv_atexit);
    dxcpu64_set_tlv_thunk(bridge_special_addr("tlv_get_addr"));
    bridge_special("setjmp", sp_setjmp);
    bridge_special("_setjmp", sp_setjmp);
    bridge_special("sigsetjmp", sp_setjmp);
    bridge_special("longjmp", sp_longjmp);
    bridge_special("_longjmp", sp_longjmp);
    bridge_special("siglongjmp", sp_longjmp);
    bridge_special("_dyld_image_count", sp_dyld_image_count);
    bridge_special("_dyld_get_image_header", sp_dyld_get_image_header);
    bridge_special("_dyld_get_image_vmaddr_slide", sp_dyld_get_image_vmaddr_slide);
    bridge_special("_dyld_get_image_name", sp_dyld_get_image_name);
    bridge_special("_dyld_register_func_for_add_image", sp_dyld_register_add);
    bridge_special("_dyld_register_func_for_remove_image", sp_nop0);
    bridge_special("_dyld_find_unwind_sections", sp_dyld_find_unwind_sections);
    bridge_special("_NSGetExecutablePath", sp_NSGetExecutablePath);
    bridge_special("getsectbyname", sp_getsectbyname);
    bridge_special("getsegbyname", sp_getsegbyname);
    bridge_special("getsectbynamefromheader_64", sp_getsectbynamefromheader_64);
    bridge_special("getsectiondata", sp_getsectiondata);
    bridge_special("getsegmentdata", sp_getsegmentdata);
    bridge_special("dlopen", sp_dlopen);
    bridge_special("dlsym", sp_dlsym);
    bridge_special("dlclose", sp_dlclose);
    bridge_special("dladdr", sp_dladdr);
    bridge_special("sigaction", sp_sigaction);
    bridge_special("signal", sp_signal);
    bridge_special("mprotect", sp_mprotect);
    bridge_special("getpagesize", sp_getpagesize);
    bridge_special("CVDisplayLinkCreateWithActiveCGDisplays", sp_cvlink_create);
    bridge_special("pthread_setschedparam", sp_setschedparam);
    {
        extern void waittrace_init(void);
        waittrace_init();
        extern void hangdump_init(void);
        hangdump_init();
    }
    if (getenv("DX64_CBSTATS")) {
        g_cbstats = true;
        pthread_t t;
        pthread_create(&t, NULL, cbs_thread, (void *)(intptr_t)(atoi(getenv("DX64_CBSTATS")) > 0 ? atoi(getenv("DX64_CBSTATS")) : 10));
        pthread_detach(t);
    }
    {
        extern void input_init(void);
        input_init();
    }
    if (!getenv("DX64_NOTHUNKS")) {
        bridge_special("qsort", sp_qsort);
        bridge_special("CFAllocatorCreate", sp_cfallocator_create);
    }
    if (getenv("DX64_SHOT"))
    {
        bridge_special("CGLFlushDrawable", sp_cgl_flush);
        bridge_special("IOSurfaceCreate", sp_iosurface_create);
    } else if (getenv("DX64_PROF") || getenv("DX64_INPUT_REC") || getenv("DX64_INPUT_PLAY")) {
        bridge_special("CGLFlushDrawable", sp_cgl_flush_plain); // counted: frame boundary
    }
    bridge_special("sysconf", sp_sysconf);
    name_add("_vm_page_size", (uint64_t)&g_page4k);
    bridge_special("mmap", sp_mmap);
    bridge_special("munmap", sp_munmap);
    bridge_special("vm_protect", sp_vm_protect);
    bridge_special("task_swap_exception_ports", sp_swap_exception_ports);
    bridge_special("thread_swap_exception_ports", sp_swap_exception_ports);
    bridge_special("task_set_exception_ports", sp_nop0);
    bridge_special("thread_set_exception_ports", sp_nop0);
    fmt_install();
    objc_install();
    steam64_install();
}
