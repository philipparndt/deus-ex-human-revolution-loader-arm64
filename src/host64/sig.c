// Signatures (ObjC type-encoding syntax) and argument marshaling between the
// x86_64 SysV ABI (guest) and AAPCS64 (host, through libffi).
//
// The generic register mapping in bridge.c is exact for scalar arguments; this
// file handles the rest: structs (SysV passes > 16 bytes in memory and splits
// small ones by eightbyte class, AAPCS64 uses HFAs and indirect copies), struct
// returns (SysV hidden pointer in rdi vs. x8/HFA registers) and long double.
#include "x64.h"

#include <ffi/ffi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { K_VOID, K_INT, K_FLOAT, K_DOUBLE, K_LDOUBLE, K_STRUCT };
enum { C_NONE, C_INT, C_SSE, C_MEM };

struct ty {
    int kind;
    int size, align;
    bool is_signed;
    int nf;
    struct ty **f;
    int *off;
    ffi_type *ffi;
};

struct sig {
    struct ty *ret;
    int nargs;
    struct ty **args;
    ffi_cif cif;
    ffi_type **atypes;
    bool simple;
};

static struct ty *mk(int kind, int size, bool sgn) {
    struct ty *t = calloc(1, sizeof *t);
    t->kind = kind;
    t->size = t->align = size;
    t->is_signed = sgn;
    switch (kind) {
    case K_VOID:
        t->ffi = &ffi_type_void;
        t->size = t->align = 0;
        break;
    case K_FLOAT:
        t->ffi = &ffi_type_float;
        break;
    case K_DOUBLE:
        t->ffi = &ffi_type_double;
        break;
    case K_LDOUBLE: // guest: 80-bit in 16 bytes; host: long double == double
        t->ffi = &ffi_type_double;
        t->size = t->align = 16;
        break;
    case K_INT:
        t->ffi = size == 1   ? (sgn ? &ffi_type_sint8 : &ffi_type_uint8)
                 : size == 2 ? (sgn ? &ffi_type_sint16 : &ffi_type_uint16)
                 : size == 4 ? (sgn ? &ffi_type_sint32 : &ffi_type_uint32)
                             : (sgn ? &ffi_type_sint64 : &ffi_type_uint64);
        break;
    }
    return t;
}

static struct ty *parse_type(const char **pp);

static void skip_digits(const char **pp) {
    while (**pp == '-' || (**pp >= '0' && **pp <= '9'))
        (*pp)++;
}

static struct ty *parse_aggregate(const char **pp, char close, bool is_union) {
    const char *p = *pp;
    // name up to '=' (or the closing brace for opaque structs)
    int depth = 0;
    const char *q = p;
    while (*q && !(depth == 0 && (*q == '=' || *q == close))) {
        if (*q == '{' || *q == '(')
            depth++;
        if (*q == '}' || *q == ')')
            depth--;
        q++;
    }
    struct ty *t = calloc(1, sizeof *t);
    t->kind = K_STRUCT;
    t->align = 1;
    if (*q == '=') {
        p = q + 1;
        while (*p && *p != close) {
            if (*p == '"') { // field name
                p = strchr(p + 1, '"') + 1;
                continue;
            }
            struct ty *f = parse_type(&p);
            if (!f)
                return NULL;
            int count = 1;
            struct ty *elem = f;
            if (f->kind == K_STRUCT && f->nf && f->f[0] && f->ffi == NULL) {
                // array marker: see parse_type '['
            }
            for (int k = 0; k < count; k++) {
                t->f = realloc(t->f, (t->nf + 1) * sizeof *t->f);
                t->off = realloc(t->off, (t->nf + 1) * sizeof *t->off);
                int off = is_union ? 0 : (t->size + elem->align - 1) / elem->align * elem->align;
                t->f[t->nf] = elem;
                t->off[t->nf] = off;
                t->nf++;
                if (is_union) {
                    if (elem->size > t->size)
                        t->size = elem->size;
                } else
                    t->size = off + elem->size;
                if (elem->align > t->align)
                    t->align = elem->align;
            }
        }
    } else
        p = q;
    if (*p == close)
        p++;
    t->size = (t->size + t->align - 1) / t->align * t->align;
    // ffi type: unions as the largest member padded with bytes
    ffi_type *ft = calloc(1, sizeof *ft);
    ft->type = FFI_TYPE_STRUCT;
    if (is_union) {
        struct ty *big = NULL;
        for (int i = 0; i < t->nf; i++)
            if (!big || t->f[i]->size > big->size)
                big = t->f[i];
        ft->elements = calloc(2, sizeof(ffi_type *));
        ft->elements[0] = big ? big->ffi : &ffi_type_uint8;
    } else {
        ft->elements = calloc(t->nf + 1, sizeof(ffi_type *));
        for (int i = 0; i < t->nf; i++)
            ft->elements[i] = t->f[i]->ffi;
        if (!t->nf) {
            ft->elements = calloc(2, sizeof(ffi_type *));
            ft->elements[0] = &ffi_type_uint8;
        }
    }
    t->ffi = ft;
    *pp = p;
    return t;
}

static struct ty *parse_type(const char **pp) {
    const char *p = *pp;
    while (*p && strchr("rnNoORVAj", *p))
        p++;
    struct ty *t = NULL;
    char c = *p++;
    switch (c) {
    case 'c': t = mk(K_INT, 1, true); break;
    case 'C': case 'B': t = mk(K_INT, 1, false); break;
    case 's': t = mk(K_INT, 2, true); break;
    case 'S': t = mk(K_INT, 2, false); break;
    case 'i': case 'l': t = mk(K_INT, 4, true); break;
    case 'I': case 'L': t = mk(K_INT, 4, false); break;
    case 'q': t = mk(K_INT, 8, true); break;
    case 'Q': t = mk(K_INT, 8, false); break;
    case 'f': t = mk(K_FLOAT, 4, false); break;
    case 'd': t = mk(K_DOUBLE, 8, false); break;
    case 'D': t = mk(K_LDOUBLE, 16, false); break;
    case 'v': t = mk(K_VOID, 0, false); break;
    case '*': case '#': case ':': case '?': t = mk(K_INT, 8, false); break;
    case '@':
        t = mk(K_INT, 8, false);
        if (*p == '?')
            p++;
        else if (*p == '"')
            p = strchr(p + 1, '"') + 1;
        break;
    case '^': {
        t = mk(K_INT, 8, false);
        const char *q = p;
        if (*q == '?')
            p++;
        else {
            struct ty *pointee = parse_type(&q);
            (void)pointee;
            p = q;
        }
        break;
    }
    case 'b':
        skip_digits(&p);
        t = mk(K_INT, 4, false);
        break;
    case '[': {
        int n = (int)strtol(p, (char **)&p, 10);
        struct ty *e = parse_type(&p);
        if (!e)
            return NULL;
        if (*p == ']')
            p++;
        t = calloc(1, sizeof *t);
        t->kind = K_STRUCT;
        t->align = e->align ? e->align : 1;
        t->nf = n;
        t->f = calloc(n ? n : 1, sizeof *t->f);
        t->off = calloc(n ? n : 1, sizeof *t->off);
        for (int i = 0; i < n; i++) {
            t->f[i] = e;
            t->off[i] = i * e->size;
        }
        t->size = n * e->size;
        ffi_type *ft = calloc(1, sizeof *ft);
        ft->type = FFI_TYPE_STRUCT;
        ft->elements = calloc(n + 2, sizeof(ffi_type *));
        for (int i = 0; i < n; i++)
            ft->elements[i] = e->ffi;
        if (!n)
            ft->elements[0] = &ffi_type_uint8;
        t->ffi = ft;
        break;
    }
    case '{':
        t = parse_aggregate(&p, '}', false);
        break;
    case '(':
        t = parse_aggregate(&p, ')', true);
        break;
    default:
        return NULL;
    }
    *pp = p;
    return t;
}

// SysV eightbyte classification of a leaf at absolute offset.
static bool classify_leaves(const struct ty *t, int base, int cls[2]) {
    if (t->kind == K_STRUCT) {
        for (int i = 0; i < t->nf; i++)
            if (!classify_leaves(t->f[i], base + t->off[i], cls))
                return false;
        return true;
    }
    if (t->kind == K_LDOUBLE)
        return false;
    if (t->size == 0)
        return true;
    int e = base / 8;
    if ((base + t->size - 1) / 8 != e || e > 1)
        return false; // straddles an eightbyte
    int c = (t->kind == K_FLOAT || t->kind == K_DOUBLE) ? C_SSE : C_INT;
    if (cls[e] == C_NONE || (cls[e] == C_SSE && c == C_INT))
        cls[e] = c;
    return true;
}

// Returns the number of eightbytes (0 = memory class).
static int classify(const struct ty *t, int cls[2]) {
    cls[0] = cls[1] = C_NONE;
    if (t->kind == K_VOID)
        return 0;
    if (t->kind == K_LDOUBLE || t->size > 16 || t->size == 0)
        return 0;
    if (!classify_leaves(t, 0, cls))
        return 0;
    int n = (t->size + 7) / 8;
    for (int i = 0; i < n; i++)
        if (cls[i] == C_NONE)
            cls[i] = C_SSE; // padding-only eightbyte
    return n;
}

static bool all_leaves(const struct ty *t, int kind, int *n) {
    if (t->kind == K_STRUCT) {
        for (int i = 0; i < t->nf; i++)
            if (!all_leaves(t->f[i], kind, n))
                return false;
        return true;
    }
    (*n)++;
    return t->kind == kind;
}

// Locations: x86 SysV and Apple arm64, compared through the generic mapping of
// bridge_generic_call (int reg i -> x i, stack slot k -> x6/x7, then arm stack
// at 8 * (k - 2); xmm i -> v i).
enum { L_REG, L_STACK };
struct loc {
    int kind, n;
};
static struct loc generic_of(struct loc x86) {
    if (x86.kind == L_REG)
        return x86;
    if (x86.n < 2)
        return (struct loc){L_REG, 6 + x86.n};
    return (struct loc){L_STACK, 8 * (x86.n - 2)};
}
static bool loc_eq(struct loc a, struct loc b) {
    return a.kind == b.kind && a.n == b.n;
}

// Does the generic register/stack mapping pass this signature correctly?
static bool generic_equiv(const struct sig *s) {
    const struct ty *r = s->ret;
    int cls[2];
    if (r->kind == K_LDOUBLE)
        return false;
    if (r->kind == K_STRUCT) {
        int n = classify(r, cls), nd = 0;
        if (n == 0)
            return false;
        bool hfa_d = all_leaves(r, K_DOUBLE, &nd) && nd == n;
        bool ints = cls[0] == C_INT && (n == 1 || cls[1] == C_INT);
        if (!ints && !hfa_d)
            return false;
    }
    int gi = 0, fi = 0, xs = 0, gx = 0, fx = 0, as = 0;
    for (int i = 0; i < s->nargs; i++) {
        const struct ty *a = s->args[i];
        int nfp = 0, nint = 0;
        if (a->kind == K_LDOUBLE)
            return false;
        if (a->kind == K_FLOAT || a->kind == K_DOUBLE) {
            nfp = 1;
        } else if (a->kind == K_STRUCT) {
            int n = classify(a, cls), nd = 0;
            if (n == 0)
                return false; // memory class (copied on the x86 stack, by reference on arm64)
            if (all_leaves(a, K_DOUBLE, &nd) && nd == n)
                nfp = n;
            else if (cls[0] == C_INT && (n == 1 || cls[1] == C_INT))
                nint = n;
            else
                return false;
        } else {
            nint = 1;
        }
        if (nfp) {
            if (fi + nfp > 8 || fx + nfp > 8)
                return false;
            fi += nfp, fx += nfp;
            continue;
        }
        // integer eightbytes: x86 all in registers or all on the stack, likewise arm64
        bool x86_regs = gi + nint <= 6, arm_regs = gx + nint <= 8;
        int size = a->kind == K_STRUCT ? 8 : a->size;
        for (int k = 0; k < nint; k++) {
            struct loc x = x86_regs ? (struct loc){L_REG, gi + k} : (struct loc){L_STACK, xs + k};
            struct loc y;
            if (arm_regs) {
                y = (struct loc){L_REG, gx + k};
            } else {
                int al = size < 8 ? size : 8;
                as = (as + al - 1) / al * al;
                y = (struct loc){L_STACK, as};
                as += size;
            }
            if (!loc_eq(generic_of(x), y))
                return false;
        }
        if (x86_regs)
            gi += nint;
        else
            xs += nint;
        if (arm_regs)
            gx += nint;
        else
            gx = 8;
    }
    return true;
}

struct sig *sig_parse(const char *enc) {
    const char *p = enc;
    struct sig *s = calloc(1, sizeof *s);
    s->ret = parse_type(&p);
    if (!s->ret)
        goto bad;
    skip_digits(&p);
    while (*p) {
        struct ty *a = parse_type(&p);
        if (!a)
            goto bad;
        skip_digits(&p);
        s->args = realloc(s->args, (s->nargs + 1) * sizeof *s->args);
        s->args[s->nargs++] = a;
    }
    s->atypes = calloc(s->nargs + 1, sizeof(ffi_type *));
    for (int i = 0; i < s->nargs; i++)
        s->atypes[i] = s->args[i]->ffi;
    s->simple = generic_equiv(s);
    if (ffi_prep_cif(&s->cif, FFI_DEFAULT_ABI, s->nargs, s->ret->ffi, s->atypes) != FFI_OK)
        goto bad;
    return s;
bad:
    dlog("sig: cannot parse '%s'\n", enc);
    free(s);
    return NULL;
}

bool sig_is_simple(const struct sig *s) {
    return s && s->simple;
}

static const int k_gpr_order[6] = {RDI, RSI, RDX, RCX, R8, R9};

static long double_from_f80_dummy;
static double f80_to_double(const uint8_t *p) {
    uint64_t m;
    uint16_t se;
    memcpy(&m, p, 8);
    memcpy(&se, p + 8, 2);
    int sgn = se >> 15, e = se & 0x7fff;
    double v;
    if (e == 0 && m == 0)
        v = 0;
    else if (e == 0x7fff)
        v = (m << 1) ? NAN : INFINITY;
    else
        v = ldexp((double)m, e - 16383 - 63);
    (void)double_from_f80_dummy;
    return sgn ? -v : v;
}

static void double_to_f80(double d, uint8_t *p) {
    memset(p, 0, 16);
    uint16_t se = 0;
    uint64_t m = 0;
    if (d != 0 && !isnan(d) && !isinf(d)) {
        int e;
        double f = frexp(fabs(d), &e); // d = f * 2^e, f in [0.5, 1)
        m = (uint64_t)ldexp(f, 64);
        se = (uint16_t)(e - 1 + 16383);
    } else if (isinf(d)) {
        se = 0x7fff;
        m = 1ull << 63;
    } else if (isnan(d)) {
        se = 0x7fff;
        m = 3ull << 62;
    }
    if (signbit(d))
        se |= 0x8000;
    memcpy(p, &m, 8);
    memcpy(p + 8, &se, 2);
}

void sig_call_host(const struct sig *s, void *fn, struct x64_state *st) {
    uint8_t arena[2048];
    size_t used = 0;
    void *avalues[32];
    if (s->nargs > 32)
        bridge_fatal("sig: too many arguments");
    int cls[2];
    int rn = classify(s->ret, cls);
    bool ret_mem = s->ret->kind == K_STRUCT && rn == 0;
    int gi = ret_mem ? 1 : 0, fi = 0;
    uint8_t *stk = (uint8_t *)(st->gpr[RSP] + 8);
    for (int i = 0; i < s->nargs; i++) {
        const struct ty *t = s->args[i];
        size_t sz = t->size < 8 ? 8 : (size_t)t->size;
        if (used + sz + 16 > sizeof arena)
            bridge_fatal("sig: arguments too large");
        uint8_t *buf = arena + used;
        used += (sz + 15) & ~15ul;
        int ac[2];
        int n = classify(t, ac);
        int need_i = 0, need_f = 0;
        for (int k = 0; k < n; k++)
            if (ac[k] == C_INT)
                need_i++;
            else
                need_f++;
        if (n == 0 || gi + need_i > 6 || fi + need_f > 8) {
            size_t al = t->align > 8 ? (size_t)t->align : 8;
            stk = (uint8_t *)(((uint64_t)stk + al - 1) & ~(al - 1));
            if (t->kind == K_LDOUBLE) {
                double d = f80_to_double(stk);
                memcpy(buf, &d, 8);
            } else
                memcpy(buf, stk, t->size);
            stk += (t->size + 7) & ~7;
        } else {
            for (int k = 0; k < n; k++) {
                int len = t->size - 8 * k < 8 ? t->size - 8 * k : 8;
                if (ac[k] == C_INT)
                    memcpy(buf + 8 * k, &st->gpr[k_gpr_order[gi++]], len);
                else
                    memcpy(buf + 8 * k, st->xmm[fi++], len);
            }
        }
        avalues[i] = buf;
    }
    uint8_t rbuf[512] __attribute__((aligned(16)));
    void *rvalue = rbuf;
    if (s->ret->size > (int)sizeof rbuf)
        rvalue = malloc(s->ret->size);
    memset(rvalue, 0, 16);
    uint64_t sret = st->gpr[RDI];
    ffi_call((ffi_cif *)&s->cif, FFI_FN(fn), rvalue, avalues);
    switch (s->ret->kind) {
    case K_VOID:
        break;
    case K_LDOUBLE: {
        double d;
        memcpy(&d, rvalue, 8);
        st->x87.top = (st->x87.top - 1) & 7;
        st->x87.st[st->x87.top] = d;
        st->x87.empty &= ~(1u << st->x87.top);
        break;
    }
    default:
        if (ret_mem) {
            memcpy((void *)sret, rvalue, s->ret->size);
            st->gpr[RAX] = sret;
        } else {
            int ri = 0, rf = 0;
            for (int k = 0; k < rn; k++) {
                uint64_t v = 0;
                int len = s->ret->size - 8 * k < 8 ? s->ret->size - 8 * k : 8;
                memcpy(&v, (uint8_t *)rvalue + 8 * k, len);
                if (s->ret->kind == K_INT && s->ret->size < 8)
                    memcpy(&v, rvalue, 8); // ffi_arg-extended
                if (cls[k] == C_INT)
                    st->gpr[ri++ ? RDX : RAX] = v;
                else {
                    memset(st->xmm[rf], 0, 16);
                    memcpy(st->xmm[rf], &v, 8);
                    rf++;
                }
            }
        }
    }
    if (rvalue != rbuf)
        free(rvalue);
}

// --- closures: host calls a guest function with a known signature ---------------------------

struct closure {
    const struct sig *s;
    uint64_t fn;
};

static void closure_fn(ffi_cif *cif, void *ret, void **args, void *ud) {
    (void)cif;
    struct closure *c = ud;
    const struct sig *s = c->s;
    struct gcall g;
    memset(&g, 0, sizeof g);
    uint8_t stack[1024];
    size_t sl = 0;
    int cls[2];
    int rn = classify(s->ret, cls);
    bool ret_mem = s->ret->kind == K_STRUCT && rn == 0;
    int gi = 0, fi = 0;
    if (ret_mem)
        g.gpr[gi++] = (uint64_t)ret;
    for (int i = 0; i < s->nargs; i++) {
        const struct ty *t = s->args[i];
        int ac[2];
        int n = classify(t, ac);
        int need_i = 0, need_f = 0;
        for (int k = 0; k < n; k++)
            if (ac[k] == C_INT)
                need_i++;
            else
                need_f++;
        const uint8_t *src = args[i];
        if (n == 0 || gi + need_i > 6 || fi + need_f > 8) {
            size_t al = t->align > 8 ? (size_t)t->align : 8;
            sl = (sl + al - 1) & ~(al - 1);
            if (sl + t->size + 16 > sizeof stack)
                bridge_fatal("closure: stack arguments too large");
            if (t->kind == K_LDOUBLE)
                double_to_f80(*(const double *)src, stack + sl);
            else
                memcpy(stack + sl, src, t->size);
            sl += (t->size + 7) & ~7;
        } else {
            for (int k = 0; k < n; k++) {
                int len = t->size - 8 * k < 8 ? t->size - 8 * k : 8;
                uint64_t v = 0;
                if (t->kind == K_INT && t->size < 4) {
                    // extend sub-int arguments to 32 bits (clang's x86_64 convention)
                    int64_t x = t->size == 1 ? (t->is_signed ? (int64_t) * (int8_t *)src : *(uint8_t *)src)
                                             : (t->is_signed ? (int64_t) * (int16_t *)src : *(uint16_t *)src);
                    v = (uint32_t)x;
                } else
                    memcpy(&v, src + 8 * k, len);
                if (ac[k] == C_INT)
                    g.gpr[gi++] = v;
                else
                    memcpy(g.xmm[fi++], &v, 8);
            }
        }
    }
    g.stack = stack;
    g.stack_len = (sl + 7) & ~7ul;
    guest_invoke(c->fn, &g);
    switch (s->ret->kind) {
    case K_VOID:
        break;
    case K_LDOUBLE:
        *(double *)ret = g.st0;
        break;
    case K_INT:
        if (s->ret->size < 8) {
            uint64_t v = g.rax;
            if (s->ret->is_signed)
                v = s->ret->size == 1 ? (uint64_t)(int64_t)(int8_t)v
                    : s->ret->size == 2 ? (uint64_t)(int64_t)(int16_t)v
                                        : (uint64_t)(int64_t)(int32_t)v;
            else
                v &= s->ret->size == 1 ? 0xff : s->ret->size == 2 ? 0xffff : 0xffffffffull;
            *(ffi_arg *)ret = v;
        } else
            *(uint64_t *)ret = g.rax;
        break;
    default:
        if (!ret_mem) {
            uint8_t buf[16];
            int ri = 0, rf = 0;
            for (int k = 0; k < rn; k++) {
                if (cls[k] == C_INT)
                    memcpy(buf + 8 * k, ri++ ? &g.rdx : &g.rax, 8);
                else
                    memcpy(buf + 8 * k, rf++ ? g.xmm1 : g.xmm0, 8);
            }
            memcpy(ret, buf, s->ret->size);
        }
    }
}

void *sig_make_closure(const struct sig *s, uint64_t fn) {
    void *code;
    ffi_closure *cl = ffi_closure_alloc(sizeof(ffi_closure), &code);
    if (!cl)
        return NULL;
    struct closure *c = malloc(sizeof *c);
    c->s = s;
    c->fn = fn;
    if (ffi_prep_closure_loc(cl, (ffi_cif *)&s->cif, closure_fn, c, code) != FFI_OK)
        return NULL;
    return code;
}

// --- C functions whose arguments the generic mapping gets wrong ----------------------------

#define RECT "{CGRect={CGPoint=dd}{CGSize=dd}}"
#define CMTIME "{CMTime=qiIq}"
static const char *const k_csigs[][2] = {
    // more than two stack arguments, some narrower than 8 bytes (Apple arm64 packs them)
    {"_glBlitFramebuffer", "viiiiiiiiII"},
    {"_glTexSubImage3D", "vIiiiiiiiII^v"},
    {"_glCompressedTexSubImage3D", "vIiiiiiiiIi^v"},
    {"_CGImageCreate", "^vQQQQQ^vI^v^vBi"},
    {"_strtold_l", "D**^v"},
    {"_strtold", "D**"},
    {"_CTFontGetBoundingBox", RECT "^v"},
    {"_CGContextGetTextPosition", "{CGPoint=dd}^v"},
    {"_CGEventGetLocation", "{CGPoint=dd}^v"},
    {"_CGDisplayScreenSize", "{CGSize=dd}I"},
    {"_CGRectEqualToRect", "B" RECT RECT},
    {"_CGRectGetMaxX", "d" RECT},
    {"_CGRectGetMaxY", "d" RECT},
    {"_CGRectGetMidX", "d" RECT},
    {"_CGRectGetMidY", "d" RECT},
    {"_CGRectGetMinX", "d" RECT},
    {"_CGRectGetMinY", "d" RECT},
    {"_CGRectGetWidth", "d" RECT},
    {"_CGRectGetHeight", "d" RECT},
    {"_CGRectIsEmpty", "B" RECT},
    {"_CGRectContainsPoint", "B" RECT "{CGPoint=dd}"},
    {"_CGRectIntersectsRect", "B" RECT RECT},
    {"_CGRectIntersection", RECT RECT RECT},
    {"_CGRectUnion", RECT RECT RECT},
    {"_CGRectInset", RECT RECT "dd"},
    {"_CGRectOffset", RECT RECT "dd"},
    {"_CGRectIntegral", RECT RECT},
    {"_CGRectStandardize", RECT RECT},
    {"_NSPointInRect", "B{CGPoint=dd}" RECT},
    {"_NSInsetRect", RECT RECT "dd"},
    {"_NSIntersectionRect", RECT RECT RECT},
    {"_NSUnionRect", RECT RECT RECT},
    {"_NSEqualRects", "B" RECT RECT},
    {"_NSIsEmptyRect", "B" RECT},
    {"_NSStringFromRect", "@" RECT},
    {"_NSRectFill", "v" RECT},
    {"_NSFrameRect", "v" RECT},
    {"_CGDisplayBounds", RECT "I"},
    {"_CGContextFillRect", "v^v" RECT},
    {"_CGContextClearRect", "v^v" RECT},
    {"_CGContextStrokeRect", "v^v" RECT},
    {"_CGContextAddRect", "v^v" RECT},
    {"_CGContextDrawImage", "v^v" RECT "^v"},
    {"_CGContextClipToRect", "v^v" RECT},
    {"_CGPathAddRect", "v^v^v" RECT},
    {"_CGPathCreateWithRect", "^v" RECT "^v"},
    {"_CGPathCreateWithRoundedRect", "^v" RECT "dd^v"},
    {"_CGPathGetBoundingBox", RECT "^v"},
    {"_CTFontGetBoundingRectsForGlyphs", RECT "^vI^S^" RECT "q"},
    {"_CTLineGetImageBounds", RECT "^v^v"},
    {"_CTFramesetterSuggestFrameSizeWithConstraints", "{CGSize=dd}^v{CFRange=qq}^v{CGSize=dd}^v"},
    {"_CMTimeRangeMake", "{CMTimeRange=" CMTIME CMTIME "}" CMTIME CMTIME},
    {"_CMTimeMake", CMTIME "qi"},
    {"_CMTimeMakeWithSeconds", CMTIME "di"},
    {"_CMTimeGetSeconds", "d" CMTIME},
    {"_CMTimeAdd", CMTIME CMTIME CMTIME},
    {"_CMTimeSubtract", CMTIME CMTIME CMTIME},
    {"_CMTimeCompare", "i" CMTIME CMTIME},
    {"_CMSampleBufferGetPresentationTimeStamp", CMTIME "^v"},
    {"_CMSampleBufferGetDuration", CMTIME "^v"},
    {"_CMTimebaseGetTime", CMTIME "^v"},
};

const char *sig_c_signature(const char *name) {
    for (size_t i = 0; i < sizeof k_csigs / sizeof *k_csigs; i++)
        if (!strcmp(k_csigs[i][0], name))
            return k_csigs[i][1];
    return NULL;
}
