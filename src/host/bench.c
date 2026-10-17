// dxhost --bench-thunks [iterations]: cost of guest -> host calls (thunk round
// trips). Guest code calls a host function in a loop; the time per iteration is
// the full round trip: translated code -> stub -> dispatcher -> host_dispatch ->
// thunk -> back into translated code.
#include "cpu.h"
#include "gmem.h"
#include "hobj.h"
#include "log.h"
#include "thunk.h"
#include "api/cf_bridge.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t nop_calls;
static void bench_nop(struct guest_regs *r) { nop_calls++; RET(0); }
static void bench_args(struct guest_regs *r) { RET(ARG(0) + ARG(1)); }

struct emit {
    uint8_t *p;
    gaddr_t at;
    int n;
};

static void b(struct emit *e, uint8_t v) { e->p[e->n++] = v; }
static void w32(struct emit *e, uint32_t v) {
    memcpy(e->p + e->n, &v, 4);
    e->n += 4;
}
static void push_imm(struct emit *e, uint32_t v) { b(e, 0x68), w32(e, v); }
static void call(struct emit *e, gaddr_t to) {
    b(e, 0xE8);
    w32(e, to - (e->at + (uint32_t)e->n + 4));
}
static void add_esp(struct emit *e, uint8_t n) { b(e, 0x83), b(e, 0xC4), b(e, n); }

// Builds: push ebx; mov ebx, iters; loop: <body>; dec ebx; jnz loop; pop ebx; ret
typedef void (*body_fn)(struct emit *e, void *ctx);
static gaddr_t build(body_fn body, void *ctx, uint32_t iters) {
    gaddr_t page = gmem_map_anywhere(GPAGE_SIZE, GPROT_RWX, 0); // fresh code: no stale translation
    struct emit e = {g2h(page), page, 0};
    b(&e, 0x53);
    b(&e, 0xBB), w32(&e, iters);
    int loop = e.n;
    body(&e, ctx);
    b(&e, 0x4B);
    int rel = loop - (e.n + 2);
    if (rel < -128) {
        b(&e, 0x0F), b(&e, 0x85), w32(&e, (uint32_t)(loop - (e.n + 4)));
    } else {
        b(&e, 0x75), b(&e, (uint8_t)rel);
    }
    b(&e, 0x5B);
    b(&e, 0xC3);
    return page;
}

struct one_call {
    gaddr_t fn;
    int nargs;
    uint32_t args[4];
};
static void body_call(struct emit *e, void *ctx) {
    struct one_call *c = ctx;
    for (int i = c->nargs - 1; i >= 0; i--) push_imm(e, c->args[i]);
    call(e, c->fn);
    if (c->nargs) add_esp(e, (uint8_t)(4 * c->nargs));
}

// malloc(32) then free(result)
struct pair {
    gaddr_t a, b;
    uint32_t arg;
};
static void body_alloc_free(struct emit *e, void *ctx) {
    struct pair *p = ctx;
    push_imm(e, p->arg);
    call(e, p->a);
    add_esp(e, 4);
    b(e, 0x50); // push eax
    call(e, p->b);
    add_esp(e, 4);
}

// CFStringCreateCopy(NULL, s) then CFRelease(result)
static void body_copy_release(struct emit *e, void *ctx) {
    struct pair *p = ctx;
    push_imm(e, p->arg);
    push_imm(e, 0);
    call(e, p->a);
    add_esp(e, 8);
    b(e, 0x50);
    call(e, p->b);
    add_esp(e, 4);
}

static double now_ns(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void run(const char *name, body_fn body, void *ctx, uint32_t iters, int calls_per_iter) {
    gaddr_t code = build(body, ctx, iters / 10); // warm up (translation)
    cpu_call(code, 0, NULL);
    code = build(body, ctx, iters);
    double best = 1e30;
    for (int rep = 0; rep < 5; rep++) {
        double t0 = now_ns();
        cpu_call(code, 0, NULL);
        double dt = now_ns() - t0;
        if (dt < best) best = dt;
    }
    printf("%-40s %8.1f ns per call\n", name, best / iters / calls_per_iter);
}

int bench_thunks_main(int argc, char **argv) {
    uint32_t iters = argc > 0 ? (uint32_t)atoi(argv[0]) : 2000000;
    gmem_init(CPU_DIRECT_LOW, CPU_EXECUTES_GUEST_PAGES);
    cpu_init();
    hobj_init();
    thunks_init();
    cpu_thread_attach();

    struct one_call nop = {thunk_register_dynamic("bench_nop", bench_nop), 0, {0}};
    run("trivial thunk, no args", body_call, &nop, iters, 1);
    printf("(nop thunk called %llu times)\n", (unsigned long long)nop_calls);
    struct one_call args = {thunk_register_dynamic("bench_args", bench_args), 2, {1, 2}};
    run("trivial thunk, 2 args", body_call, &args, iters, 1);

    CFStringRef s = CFStringCreateWithCString(NULL, "levels/detroit/streaming/section_042.drm", kCFStringEncodingUTF8);
    gaddr_t gs = cfg(s);
    struct one_call len = {hostsym_lookup("_CFStringGetLength"), 1, {gs}};
    run("CFStringGetLength", body_call, &len, iters, 1);
    struct one_call retain = {hostsym_lookup("_CFRetain"), 1, {gs}};
    run("CFRetain", body_call, &retain, iters, 1);
    struct one_call release = {hostsym_lookup("_CFRelease"), 1, {gs}};
    run("CFRelease (balanced by the CFRetain run)", body_call, &release, iters, 1);
    struct pair copy_rel = {hostsym_lookup("_CFStringCreateCopy"), hostsym_lookup("_CFRelease"), gs};
    run("CFStringCreateCopy + CFRelease", body_copy_release, &copy_rel, iters, 2);
    struct pair mf = {hostsym_lookup("_malloc"), hostsym_lookup("_free"), 32};
    run("malloc(32) + free", body_alloc_free, &mf, iters, 2);
    struct one_call strlen_c = {hostsym_lookup("_strlen"), 1, {gheap_strdup("levels/detroit/section.drm")}};
    run("strlen (host thunk)", body_call, &strlen_c, iters, 1);
    struct one_call access_c = {hostsym_lookup("_access"), 2, {gheap_strdup("/tmp"), 0}};
    run("access(\"/tmp\")", body_call, &access_c, iters / 10, 1);
    return 0;
}
