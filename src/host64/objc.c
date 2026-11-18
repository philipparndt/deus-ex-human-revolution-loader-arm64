// Objective-C for x86_64 guests: guest classes are realized by the host
// runtime in place (objc_readClassPair; class_t/class_ro_t/method lists have
// the same LP64 layout), with method IMPs replaced by libffi closures that
// enter the guest. Guest message sends go to the host runtime; when the
// resolved IMP belongs to the guest, execution continues there directly.
#include "x64.h"
#include <stdatomic.h>
#include <unistd.h>

#include <dlfcn.h>

#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- closure <-> guest IMP map --------------------------------------------------------------

struct cmap {
    uint64_t host, guest;
    const char *types;
    struct cmap *next;
};
static struct cmap *cmap_by_host[8192], *cmap_by_guest[8192];
static os_unfair_lock cmap_lock = OS_UNFAIR_LOCK_INIT;

static unsigned hptr(uint64_t a) {
    return (unsigned)((a >> 3) ^ (a >> 17)) % 8192;
}

uint64_t objc_closure_target(uint64_t host) {
    for (struct cmap *e = cmap_by_host[hptr(host)]; e; e = e->next)
        if (e->host == host)
            return e->guest;
    return 0;
}

const char *guest_imp_encoding(uint64_t imp) {
    for (struct cmap *e = cmap_by_guest[hptr(imp)]; e; e = e->next)
        if (e->guest == imp)
            return e->types;
    return NULL;
}

// Host-callable IMP for a guest method (closure; NULL if the signature is not understood).
static uint64_t guest_imp_closure(uint64_t imp, const char *types) {
    os_unfair_lock_lock(&cmap_lock);
    for (struct cmap *e = cmap_by_guest[hptr(imp)]; e; e = e->next)
        if (e->guest == imp && !strcmp(e->types, types)) {
            os_unfair_lock_unlock(&cmap_lock);
            return e->host;
        }
    os_unfair_lock_unlock(&cmap_lock);
    struct sig *s = sig_parse(types);
    if (!s)
        return 0;
    uint64_t h = (uint64_t)sig_make_closure(s, imp);
    if (!h)
        return 0;
    struct cmap *a = malloc(sizeof *a), *b = malloc(sizeof *b);
    a->host = b->host = h;
    a->guest = b->guest = imp;
    a->types = b->types = strdup(types);
    os_unfair_lock_lock(&cmap_lock);
    a->next = cmap_by_host[hptr(h)];
    cmap_by_host[hptr(h)] = a;
    b->next = cmap_by_guest[hptr(imp)];
    cmap_by_guest[hptr(imp)] = b;
    os_unfair_lock_unlock(&cmap_lock);
    return h;
}

// --- guest metadata layouts (x86_64 objc2) ------------------------------------------------

struct g_method {
    const char *name; // SEL after fixup
    const char *types;
    uint64_t imp;
};
struct g_method_list {
    uint32_t entsize_flags, count;
    struct g_method m[];
};
struct g_class_ro {
    uint32_t flags, instance_start, instance_size, reserved;
    uint64_t ivar_layout;
    const char *name;
    struct g_method_list *methods;
    uint64_t protocols, ivars, weak_ivar_layout, properties;
};
struct g_class {
    uint64_t isa, superclass, cache, vtable, data;
};
struct g_category {
    const char *name;
    uint64_t cls;
    struct g_method_list *inst, *cls_methods;
    uint64_t protocols, props;
};
struct g_protocol {
    uint64_t isa;
    const char *name;
    uint64_t protocols, inst_methods, cls_methods, opt_inst, opt_cls, props;
    uint32_t size, flags;
};
struct g_proto_list {
    uint64_t count;
    uint64_t list[];
};

static void replace_imps(struct g_method_list *ml) {
    if (!ml)
        return;
    uint32_t es = ml->entsize_flags & 0xfffc;
    if (es != sizeof(struct g_method) || (ml->entsize_flags & 0x80000000))
        bridge_fatal("objc: unexpected method list format %#x", ml->entsize_flags);
    for (uint32_t i = 0; i < ml->count; i++) {
        struct g_method *m = &ml->m[i];
        if (!is_guest_code(m->imp))
            continue;
        uint64_t h = guest_imp_closure(m->imp, m->types);
        if (h)
            m->imp = h;
        else
            dlog("objc: no closure for %s (%s); host calls fault into the guest\n", m->name, m->types);
    }
}

// --- protocols ----------------------------------------------------------------------------

static struct {
    uint64_t guest;
    Protocol *host;
} protos[1024];
static int nprotos;

static Protocol *proto_host(uint64_t g) {
    for (int i = 0; i < nprotos; i++)
        if (protos[i].guest == g)
            return protos[i].host;
    return NULL;
}

static void patch_proto_list(uint64_t pl) {
    if (!pl)
        return;
    struct g_proto_list *l = (void *)pl;
    for (uint64_t i = 0; i < l->count; i++) {
        Protocol *h = proto_host(l->list[i]);
        if (h)
            l->list[i] = (uint64_t)h;
    }
}

static void add_proto_methods(Protocol *p, uint64_t ml, BOOL required, BOOL instance) {
    if (!ml)
        return;
    struct g_method_list *l = (void *)ml;
    for (uint32_t i = 0; i < l->count; i++)
        protocol_addMethodDescription(p, sel_registerName(l->m[i].name), l->m[i].types, required, instance);
}

static void register_protocols(struct img64 *img) {
    uint64_t a, n;
    if (!img_section(img, "__DATA", "__objc_protolist", &a, &n))
        return;
    uint64_t *list = (uint64_t *)a;
    for (uint64_t i = 0; i < n / 8; i++) {
        struct g_protocol *gp = (void *)list[i];
        Protocol *p = objc_getProtocol(gp->name);
        if (!p) {
            p = objc_allocateProtocol(gp->name);
            if (p) {
                add_proto_methods(p, gp->inst_methods, YES, YES);
                add_proto_methods(p, gp->cls_methods, YES, NO);
                add_proto_methods(p, gp->opt_inst, NO, YES);
                add_proto_methods(p, gp->opt_cls, NO, NO);
                objc_registerProtocol(p);
            } else
                p = objc_getProtocol(gp->name);
        }
        if (nprotos < 1024) {
            protos[nprotos].guest = (uint64_t)gp;
            protos[nprotos].host = p;
            nprotos++;
        }
    }
    if (img_section(img, "__DATA", "__objc_protorefs", &a, &n)) {
        uint64_t *refs = (uint64_t *)a;
        for (uint64_t i = 0; i < n / 8; i++) {
            Protocol *h = proto_host(refs[i]);
            if (h)
                refs[i] = (uint64_t)h;
        }
    }
}

// --- classes --------------------------------------------------------------------------------

static bool class_in_image(struct img64 *img, uint64_t c) {
    return c >= img->lo && c < img->hi;
}

// Exported by libobjc, not declared in the SDK headers (used by Swift/bundles).
struct g_image_info {
    uint32_t version, flags;
};
extern Class objc_readClassPair(Class cls, const struct g_image_info *info);
static const struct g_image_info k_image_info = {0, 0};

static uint64_t realized[4096];
static int nrealized;

static bool is_realized(uint64_t c) {
    for (int i = 0; i < nrealized; i++)
        if (realized[i] == c)
            return true;
    return false;
}

static void realize(struct img64 *img, struct g_class *gc, int depth) {
    if (depth > 64)
        bridge_fatal("objc: superclass loop");
    if (is_realized((uint64_t)gc))
        return;
    struct g_class_ro *ro = (void *)(gc->data & ~7ull);
    if (gc->superclass && class_in_image(img, gc->superclass))
        realize(img, (struct g_class *)gc->superclass, depth + 1);
    if (nrealized < 4096)
        realized[nrealized++] = (uint64_t)gc;
    struct g_class *meta = (void *)gc->isa;
    struct g_class_ro *mro = (void *)(meta->data & ~7ull);
    gc->vtable = 0;
    meta->vtable = 0;
    replace_imps(ro->methods);
    replace_imps(mro->methods);
    patch_proto_list(ro->protocols);
    patch_proto_list(mro->protocols);
    Class c = objc_readClassPair((Class)gc, &k_image_info);
    if (!c)
        bridge_fatal("objc: objc_readClassPair failed for %s", ro->name);
    if (g_trace)
        dlog("objc: class %s\n", ro->name);
}

static void attach_methods(Class cls, struct g_method_list *ml) {
    if (!ml)
        return;
    for (uint32_t i = 0; i < ml->count; i++) {
        struct g_method *m = &ml->m[i];
        SEL sel = sel_registerName(m->name);
        uint64_t imp = m->imp;
        if (is_guest_code(imp)) {
            uint64_t h = guest_imp_closure(imp, m->types);
            if (h)
                imp = h;
        }
        class_replaceMethod(cls, sel, (IMP)imp, m->types);
    }
}

void objc_register_image(struct img64 *img) {
    uint64_t a, n;
    // Selector references: unique through the host runtime.
    if (img_section(img, "__DATA", "__objc_selrefs", &a, &n)) {
        uint64_t *refs = (uint64_t *)a;
        for (uint64_t i = 0; i < n / 8; i++)
            refs[i] = (uint64_t)sel_registerName((const char *)refs[i]);
    }
    register_protocols(img);
    if (img_section(img, "__DATA", "__objc_classlist", &a, &n)) {
        uint64_t *list = (uint64_t *)a;
        for (uint64_t i = 0; i < n / 8; i++)
            realize(img, (struct g_class *)list[i], 0);
        dlog("objc: %llu classes from %s\n", (unsigned long long)(n / 8), img->path);
    }
    if (img_section(img, "__DATA", "__objc_catlist", &a, &n)) {
        uint64_t *list = (uint64_t *)a;
        for (uint64_t i = 0; i < n / 8; i++) {
            struct g_category *cat = (void *)list[i];
            Class cls = (Class)cat->cls;
            if (!cls)
                continue;
            attach_methods(cls, cat->inst);
            attach_methods(object_getClass((id)cls), cat->cls_methods);
            if (cat->protocols) {
                patch_proto_list(cat->protocols);
                struct g_proto_list *pl = (void *)cat->protocols;
                for (uint64_t k = 0; k < pl->count; k++)
                    class_addProtocol(cls, (Protocol *)pl->list[k]);
            }
            if (g_trace)
                dlog("objc: category %s on %s\n", cat->name, class_getName(cls));
        }
    }
}

static void call_load(struct g_method_list *ml, uint64_t self) {
    if (!ml)
        return;
    SEL load = sel_registerName("load");
    for (uint32_t i = 0; i < ml->count; i++)
        if ((SEL)ml->m[i].name == load || !strcmp(ml->m[i].name, "load")) {
            uint64_t imp = ml->m[i].imp;
            uint64_t g = objc_closure_target(imp);
            uint64_t args[2] = {self, (uint64_t)load};
            guest_call(g ? g : imp, 2, args);
        }
}

void objc_call_loads(struct img64 *img) {
    uint64_t a, n;
    if (img_section(img, "__DATA", "__objc_nlclslist", &a, &n)) {
        uint64_t *list = (uint64_t *)a;
        for (uint64_t i = 0; i < n / 8; i++) {
            struct g_class *gc = (void *)list[i];
            Class c = (Class)gc;
            Method m = class_getClassMethod(c, sel_registerName("load"));
            if (m) {
                uint64_t imp = (uint64_t)method_getImplementation(m);
                uint64_t g = objc_closure_target(imp);
                uint64_t args[2] = {(uint64_t)c, (uint64_t)sel_registerName("load")};
                if (g)
                    guest_call(g, 2, args);
            }
        }
    }
    if (img_section(img, "__DATA", "__objc_nlcatlist", &a, &n)) {
        uint64_t *list = (uint64_t *)a;
        for (uint64_t i = 0; i < n / 8; i++) {
            struct g_category *cat = (void *)list[i];
            call_load(cat->cls_methods, cat->cls);
        }
    }
}

// --- message sends ------------------------------------------------------------------------

struct plan {
    Class cls;
    SEL sel;
    const struct sig *sig; // NULL: generic mapping
    int var_fixed;         // variadic: number of fixed arguments (incl. self, _cmd), 0 = not
    int var_fmt;           // index of the format argument, -1 = nil-terminated list
    struct plan *next;
};
static struct plan *plans[16384];
static os_unfair_lock plan_lock = OS_UNFAIR_LOCK_INIT;

static const struct {
    const char *sel;
    int fixed, fmt;
} k_varsels[] = {
    {"stringWithFormat:", 3, 2},
    {"initWithFormat:", 3, 2},
    {"appendFormat:", 3, 2},
    {"stringByAppendingFormat:", 3, 2},
    {"localizedStringWithFormat:", 3, 2},
    {"predicateWithFormat:", 3, 2},
    {"initWithFormat:locale:", 4, 2},
    {"raise:format:", 4, 3},
    {"alertWithMessageText:defaultButton:alternateButton:otherButton:informativeTextWithFormat:", 7, 6},
    {"arrayWithObjects:", 3, -1},
    {"initWithObjects:", 3, -1},
    {"setWithObjects:", 3, -1},
    {"orderedSetWithObjects:", 3, -1},
    {"dictionaryWithObjectsAndKeys:", 3, -1},
    {"initWithObjectsAndKeys:", 3, -1},
};

static struct plan *get_plan(Class cls, SEL sel) {
    unsigned h = (unsigned)(((uintptr_t)cls >> 4) ^ ((uintptr_t)sel >> 3)) % 16384;
    os_unfair_lock_lock(&plan_lock);
    for (struct plan *p = plans[h]; p; p = p->next)
        if (p->cls == cls && p->sel == sel) {
            os_unfair_lock_unlock(&plan_lock);
            return p;
        }
    os_unfair_lock_unlock(&plan_lock);
    struct plan *p = calloc(1, sizeof *p);
    p->cls = cls;
    p->sel = sel;
    const char *name = sel_getName(sel);
    for (size_t i = 0; i < sizeof k_varsels / sizeof *k_varsels; i++)
        if (!strcmp(name, k_varsels[i].sel)) {
            p->var_fixed = k_varsels[i].fixed;
            p->var_fmt = k_varsels[i].fmt;
        }
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
        const char *types = method_getTypeEncoding(m);
        if (types) {
            struct sig *s = sig_parse(types);
            if (s && !sig_is_simple(s))
                p->sig = s;
        }
    }
    os_unfair_lock_lock(&plan_lock);
    p->next = plans[h];
    plans[h] = p;
    os_unfair_lock_unlock(&plan_lock);
    return p;
}

static const int k_gpr[6] = {RDI, RSI, RDX, RCX, R8, R9};

static void call_variadic_method(struct plan *p, IMP imp, struct x64_state *st) {
    struct hostcall hc;
    memset(&hc, 0, sizeof hc);
    for (int i = 0; i < p->var_fixed && i < 6; i++)
        hc.x[i] = st->gpr[k_gpr[i]];
    struct sysv_args a;
    sysv_args_init(&a, st, p->var_fixed, 0);
    uint64_t slots[64];
    int n = 0;
    if (p->var_fmt >= 0)
        n = fmt_build_va_cf((void *)st->gpr[k_gpr[p->var_fmt]], &a, slots, 64);
    else if (st->gpr[k_gpr[p->var_fixed - 1]]) {
        // nil-terminated list after a non-nil first object (objects and keys alike)
        while (n < 63) {
            uint64_t v = sysv_next_int(&a);
            slots[n++] = v;
            if (!v)
                break;
        }
    }
    memcpy(hc.stack, slots, n * 8);
    hc.nstack = n;
    dx64_call_host((void *)imp, &hc);
    st->gpr[RAX] = hc.rx[0];
    st->gpr[RDX] = hc.rx[1];
}


static __thread int t_plain_send; // dispatch() called for objc_msgSend (receiver's class)

// Dispatch a send whose receiver/arguments are in the guest state (SysV order).
// DX64_GPUSTATS=<seconds>: GPU time of the game's Metal command buffers (from their
// GPUStartTime / GPUEndTime), to tell GPU-bound frames from CPU-bound ones.
static _Atomic uint64_t gpu_ns, gpu_n, gpu_max_ns, gpu_last_end_ns, gpu_union_ns;
static void *gpu_thread(void *arg) {
    int secs = (int)(intptr_t)arg;
    pthread_setname_np("dx64-gpustats");
    for (;;) {
        sleep(secs);
        uint64_t ns = atomic_exchange(&gpu_ns, 0), n = atomic_exchange(&gpu_n, 0);
        uint64_t mx = atomic_exchange(&gpu_max_ns, 0), un = atomic_exchange(&gpu_union_ns, 0);
        dlog("[gpu] %llu command buffers, GPU busy %.0f%% (sum %.0f%%), max %.1f ms\n", (unsigned long long)n,
             un / (secs * 1e7), ns / (secs * 1e7), mx / 1e6);
    }
    return NULL;
}
static void gpu_watch(id cb) {
    static SEL add, gs, ge;
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DX64_GPUSTATS");
        on = e != NULL;
        if (on) {
            add = sel_registerName("addCompletedHandler:");
            gs = sel_registerName("GPUStartTime");
            ge = sel_registerName("GPUEndTime");
            pthread_t t;
            pthread_create(&t, NULL, gpu_thread, (void *)(intptr_t)(atoi(e) > 0 ? atoi(e) : 5));
            pthread_detach(t);
        }
    }
    if (!on || !class_respondsToSelector(object_getClass(cb), gs))
        return;
    void (^h)(id) = ^(id b) {
        double s0 = ((double (*)(id, SEL))objc_msgSend)(b, gs), s1 = ((double (*)(id, SEL))objc_msgSend)(b, ge);
        if (s1 <= s0)
            return;
        uint64_t a = (uint64_t)(s0 * 1e9), z = (uint64_t)(s1 * 1e9), d = z - a;
        gpu_ns += d;
        gpu_n++;
        uint64_t m = gpu_max_ns;
        while (d > m && !atomic_compare_exchange_weak(&gpu_max_ns, &m, d))
            ;
        // busy time without double counting overlapping buffers (completion is in order per queue)
        uint64_t last = atomic_exchange(&gpu_last_end_ns, z > gpu_last_end_ns ? z : gpu_last_end_ns);
        if (z > last)
            gpu_union_ns += z - (a > last ? a : last);
    };
    ((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, add, h);
}

static void dispatch(struct x64_state *st, Class cls, SEL sel) {
    int plain = t_plain_send;
    t_plain_send = 0;
    IMP imp = class_getMethodImplementation(cls, sel);
    if (g_prof)
        prof_count(sel_getName(sel));
    // DX64_TRACE_SEL=substring: log matching sends with time and, for NSEvent arguments, their age
    static const char *trace_sel = (const char *)-1;
    if (trace_sel == (const char *)-1)
        trace_sel = getenv("DX64_TRACE_SEL");
    int traced = trace_sel && strstr(sel_getName(sel), trace_sel);
    if (traced) {
        double now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        id arg = (id)st->gpr[RDX];
        static Class nsevent;
        if (!nsevent)
            nsevent = objc_getClass("NSEvent");
        double age = -1;
        const char *sn = sel_getName(sel);
        int takes_event = !strcmp(sn, "keyDown:") || !strcmp(sn, "keyUp:") || !strcmp(sn, "sendEvent:") ||
                          !strcmp(sn, "flagsChanged:") || !strcmp(sn, "postEvent:atStart:");
        if (takes_event && arg) {
            Class ac = object_getClass(arg);
            for (Class c = ac; c; c = class_getSuperclass(c))
                if (c == nsevent) {
                    age = now - ((double (*)(id, SEL))objc_msgSend)(arg, sel_registerName("timestamp"));
                    break;
                }
        }
        char tn[64] = "";
        pthread_getname_np(pthread_self(), tn, sizeof tn);
        dlog("[sel %.3f] %s -[%s %s] event age %.1f ms\n", now * 1e3, tn, class_getName(cls), sel_getName(sel),
             age < 0 ? -1.0 : age * 1e3);
    }
    // input recording / playback (input.c) sees every event the game fetches
    static SEL next_event;
    if (!next_event)
        next_event = sel_registerName("nextEventMatchingMask:untilDate:inMode:dequeue:");
    extern bool input_active(void);
    extern bool input_event(id);
    if (sel == next_event)
        traced = 1; // keep it off the direct path (input playback, wait limit below)
    // DX64_WAKETRACE=1: application-defined events posted by game threads (the main
    // thread's wakeup) and what the main thread's nextEventMatchingMask returns
    static int waketrace = -1;
    if (waketrace < 0)
        waketrace = getenv("DX64_WAKETRACE") != NULL;
    static SEL post_ev;
    if (!post_ev)
        post_ev = sel_registerName("postEvent:atStart:");
    if (waketrace && sel == post_ev && st->gpr[RDX]) {
        long ty = ((long (*)(id, SEL))objc_msgSend)((id)st->gpr[RDX], sel_registerName("type"));
        if (ty == 15)
            dlog("[wake] post %.3f main %d\n", clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6, pthread_main_np());
    }
    if (waketrace && sel == post_ev)
        traced = 1; // off the direct path, to see every post
    static SEL commit;
    if (!commit)
        commit = sel_registerName("commit");
    if (sel == commit && getenv("DX64_GPUSTATS")) {
        gpu_watch((id)st->gpr[RDI]);
        traced = 1;
    }
    uint64_t g = objc_closure_target((uint64_t)imp);
    if (g || is_guest_code((uint64_t)imp)) {
        st->rip = g ? g : (uint64_t)imp; // continue in the guest; the return address stays
        return;
    }
    struct plan *p = get_plan(cls, sel);
    double ne_t0 = 0, ne_until = 0;
    // Late wakeups of the main thread: MD runs its game loop in a nested nextEventMatchingMask
    // (inside a delayed-perform timer of -[NSApplication run]). Game threads hand the main
    // thread tasks, wake it with -[NSApp postEvent:atStart:] (ApplicationDefined event) and
    // wait for the result. On macOS 27 such an event posted from another thread often only
    // ends the wait at the next display refresh (16.6 ms later; DX64_WAKETRACE shows it).
    // A standalone Cocoa test shows the same late deliveries, less often; extra
    // CFRunLoopWakeUp, run loop sources or posting through the main queue do not help.
    // MD: 40 frames >100 ms per minute, 0 with the limit. DX64_NE_MAXWAIT=<ms> (default 2,
    // 0 = off) bounds the sleep so a missed wakeup costs at most that.
    if (sel == next_event) {
        static double maxw = -1;
        if (maxw < 0)
            maxw = (getenv("DX64_NE_MAXWAIT") ? atof(getenv("DX64_NE_MAXWAIT")) : 2) / 1e3;
        id d = (id)st->gpr[RCX];
        if (maxw > 0 && d && ((double (*)(id, SEL))objc_msgSend)(d, sel_registerName("timeIntervalSinceNow")) > maxw)
            st->gpr[RCX] = (uint64_t)((id(*)(Class, SEL, double))objc_msgSend)(
                objc_getClass("NSDate"), sel_registerName("dateWithTimeIntervalSinceNow:"), maxw);
    }
    if (traced && sel == next_event && (trace_sel || waketrace)) {
        ne_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
        id d = (id)st->gpr[RCX];
        ne_until = d ? ((double (*)(id, SEL))objc_msgSend)(d, sel_registerName("timeIntervalSinceNow")) * 1e3 : -1;
    }
    if (g_trace)
        dlog("[objc] -[%s %s]\n", class_getName(cls), sel_getName(sel));
    if (p->var_fixed)
        call_variadic_method(p, imp, st);
    else if (p->sig)
        sig_call_host(p->sig, (void *)imp, st);
    else {
        bridge_generic_call((void *)imp, st);
        // translated code may send this directly through the host objc_msgSend from now on
        if (plain && !g_trace && !traced && !getenv("DX64_NODIRECT"))
            dxcpu64_objc_fast((uint64_t)cls, (uint64_t)sel);
    }
    if (traced && trace_sel && sel != next_event && !strcmp(trace_sel, sel_getName(sel)))
        dlog("[sel] -[%s %s] -> %#llx\n", class_getName(cls), sel_getName(sel), (unsigned long long)st->gpr[RAX]);
    if (ne_t0 > 0)
        dlog("[nextEvent] %.3f waited %.2f ms (until %.1f ms) -> %ld\n", ne_t0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6 - ne_t0,
             ne_until, st->gpr[RAX] ? ((long (*)(id, SEL))objc_msgSend)((id)st->gpr[RAX], sel_registerName("type")) : -1L);
    if (sel == next_event && input_active() && input_event((id)st->gpr[RAX]))
        st->gpr[RAX] = 0; // the F7 hotkey is not passed on
}

static void nil_result(struct x64_state *st) {
    st->gpr[RAX] = st->gpr[RDX] = 0;
    memset(st->xmm[0], 0, 32);
}

static void sp_msgSend(struct x64_state *st) {
    id self = (id)st->gpr[RDI];
    if (!self) {
        nil_result(st);
        return;
    }
    t_plain_send = 1;
    dispatch(st, object_getClass(self), (SEL)st->gpr[RSI]);
}

static void sp_msgSend_stret(struct x64_state *st) {
    id self = (id)st->gpr[RSI];
    if (!self)
        return; // x86_64 objc_msgSend_stret with nil leaves the buffer alone
    dispatch(st, object_getClass(self), (SEL)st->gpr[RDX]);
}

struct objc_super2 {
    id receiver;
    Class cls;
};

static void sp_msgSendSuper2(struct x64_state *st) {
    struct objc_super2 *s = (void *)st->gpr[RDI];
    st->gpr[RDI] = (uint64_t)s->receiver;
    dispatch(st, class_getSuperclass(s->cls), (SEL)st->gpr[RSI]);
}

static void sp_msgSendSuper(struct x64_state *st) {
    struct objc_super2 *s = (void *)st->gpr[RDI];
    st->gpr[RDI] = (uint64_t)s->receiver;
    dispatch(st, s->cls, (SEL)st->gpr[RSI]);
}

static void sp_msgSendSuper2_stret(struct x64_state *st) {
    struct objc_super2 *s = (void *)st->gpr[RSI];
    st->gpr[RSI] = (uint64_t)s->receiver;
    dispatch(st, class_getSuperclass(s->cls), (SEL)st->gpr[RDX]);
}

static void sp_msgSend_fpret(struct x64_state *st) {
    sp_msgSend(st); // long double returns: handled by the signature (K_LDOUBLE)
}

// class_getMethodImplementation & co. hand out closures for guest methods; a
// guest calling them is redirected by host_call (objc_closure_target).

void objc_install(void) {
    bridge_special("objc_msgSend", sp_msgSend);
    dxcpu64_set_objc(bridge_special_addr("objc_msgSend"), (uint64_t)dlsym(RTLD_DEFAULT, "objc_msgSend"));
    bridge_special("objc_msgSend_stret", sp_msgSend_stret);
    bridge_special("objc_msgSend_fpret", sp_msgSend_fpret);
    bridge_special("objc_msgSendSuper", sp_msgSendSuper);
    bridge_special("objc_msgSendSuper2", sp_msgSendSuper2);
    bridge_special("objc_msgSendSuper2_stret", sp_msgSendSuper2_stret);
}
