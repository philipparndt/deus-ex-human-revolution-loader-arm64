// Variadic functions. SysV passes variadic arguments like fixed ones (registers
// first, al = vector registers used); Darwin arm64 passes every variadic
// argument on the stack in 8-byte slots, and its va_list is a plain pointer to
// such slots. The format string tells how many arguments there are and which
// are floating point; from that we build the slots and call the host function
// with them on the stack (or, for v* functions, as the va_list).
#include "x64.h"

#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static const int k_gpr[6] = {RDI, RSI, RDX, RCX, R8, R9};

void sysv_args_init(struct sysv_args *a, struct x64_state *st, int used_gp, int used_fp) {
    a->st = st;
    a->gp = used_gp;
    a->fp = used_fp;
    a->stack = st->gpr[RSP] + 8;
    a->va = 0;
}

void sysv_args_va(struct sysv_args *a, uint64_t va) {
    a->st = NULL;
    a->va = va;
}

// x86_64 va_list: { u32 gp_offset; u32 fp_offset; void *overflow_arg_area; void *reg_save_area; }
struct sysv_va {
    uint32_t gp_offset, fp_offset;
    uint64_t overflow, reg_save;
};

uint64_t sysv_next_int(struct sysv_args *a) {
    if (a->va) {
        struct sysv_va *v = (void *)a->va;
        if (v->gp_offset < 48) {
            uint64_t r = *(uint64_t *)(v->reg_save + v->gp_offset);
            v->gp_offset += 8;
            return r;
        }
        uint64_t r = *(uint64_t *)v->overflow;
        v->overflow += 8;
        return r;
    }
    if (a->gp < 6)
        return a->st->gpr[k_gpr[a->gp++]];
    uint64_t r = *(uint64_t *)a->stack;
    a->stack += 8;
    return r;
}

double sysv_next_double(struct sysv_args *a) {
    double d;
    if (a->va) {
        struct sysv_va *v = (void *)a->va;
        if (v->fp_offset < 176) {
            memcpy(&d, (void *)(v->reg_save + v->fp_offset), 8);
            v->fp_offset += 16;
            return d;
        }
        memcpy(&d, (void *)v->overflow, 8);
        v->overflow += 8;
        return d;
    }
    if (a->fp < 8) {
        memcpy(&d, a->st->xmm[a->fp++], 8);
        return d;
    }
    memcpy(&d, (void *)a->stack, 8);
    a->stack += 8;
    return d;
}

static double f80(const uint8_t *p) {
    uint64_t m;
    uint16_t se;
    memcpy(&m, p, 8);
    memcpy(&se, p + 8, 2);
    int e = se & 0x7fff;
    double v = e == 0 && m == 0 ? 0 : e == 0x7fff ? ((m << 1) ? NAN : INFINITY) : ldexp((double)m, e - 16383 - 63);
    return (se >> 15) ? -v : v;
}

long double sysv_next_ldouble(struct sysv_args *a) {
    uint64_t *area = a->va ? &((struct sysv_va *)a->va)->overflow : &a->stack;
    *area = (*area + 15) & ~15ull;
    double d = f80((const uint8_t *)*area);
    *area += 16;
    return d;
}

// Classes of the arguments a format consumes: 'i' integer/pointer, 'd' double,
// 'L' long double. Handles positional arguments (%n$, *n$).
static int fmt_classes(const char *f, int kind, char *cls, int max) {
    char pos[64];
    int npos = 0, nseq = 0;
    bool positional = false;
    memset(pos, 0, sizeof pos);
    for (const char *p = f; *p; p++) {
        if (*p != '%')
            continue;
        p++;
        if (*p == '%')
            continue;
        if (kind == 's') {
            // scanf: every conversion except %% and suppressed ones takes a pointer
            bool suppress = false;
            if (*p == '*')
                suppress = true;
            while (*p && !strchr("diouxXaAeEfFgGsScC[pn@", *p))
                p++;
            if (*p == '[') {
                p++;
                if (*p == '^')
                    p++;
                if (*p == ']')
                    p++;
                while (*p && *p != ']')
                    p++;
            }
            if (!suppress && nseq < max)
                cls[nseq++] = 'i';
            if (!*p)
                break;
            continue;
        }
        // printf: [argpos$][flags][width][.precision][length]conv
        int argpos = 0;
        const char *q = p;
        while (*q >= '0' && *q <= '9')
            q++;
        if (*q == '$' && q > p) {
            argpos = atoi(p);
            positional = true;
            p = q + 1;
        }
        while (*p && strchr("-+ #0'", *p))
            p++;
        for (int part = 0; part < 2; part++) {
            if (*p == '*') {
                p++;
                int wp = 0;
                q = p;
                while (*q >= '0' && *q <= '9')
                    q++;
                if (*q == '$' && q > p) {
                    wp = atoi(p);
                    p = q + 1;
                }
                if (wp && wp < 64)
                    pos[wp] = 'i', npos = wp > npos ? wp : npos;
                else if (nseq < max)
                    cls[nseq++] = 'i';
            } else
                while (*p >= '0' && *p <= '9')
                    p++;
            if (part == 0 && *p == '.')
                p++;
            else if (part == 0)
                break;
        }
        bool L = false;
        while (*p && strchr("hlLqjztv", *p)) {
            if (*p == 'L')
                L = true;
            p++;
        }
        char c = *p;
        if (!c)
            break;
        char k;
        if (strchr("eEfFgGaA", c))
            k = L ? 'L' : 'd';
        else if (strchr("diouxXcCsSpn@DOU", c))
            k = 'i';
        else
            continue;
        if (argpos && argpos < 64) {
            pos[argpos] = k;
            if (argpos > npos)
                npos = argpos;
        } else if (nseq < max)
            cls[nseq++] = k;
    }
    if (positional) {
        int n = 0;
        for (int i = 1; i <= npos && n < max; i++)
            cls[n++] = pos[i] ? pos[i] : 'i';
        return n;
    }
    return nseq;
}

static int build_slots(const char *cls, int n, struct sysv_args *a, uint64_t *slots, int max) {
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (cls[i] == 'd') {
            double d = sysv_next_double(a);
            memcpy(&slots[k++], &d, 8);
        } else if (cls[i] == 'L') {
            double d = (double)sysv_next_ldouble(a);
            memcpy(&slots[k++], &d, 8);
        } else
            slots[k++] = sysv_next_int(a);
    }
    return k;
}

int fmt_build_va(const char *fmt, int kind, struct sysv_args *a, uint64_t *slots, int max) {
    char cls[64];
    int n = fmt ? fmt_classes(fmt, kind, cls, 64) : 0;
    return build_slots(cls, n, a, slots, max);
}

static char *cf_to_utf8(CFStringRef s) {
    if (!s)
        return strdup("");
    CFIndex len = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    char *b = malloc(len);
    if (!CFStringGetCString(s, b, len, kCFStringEncodingUTF8))
        b[0] = 0;
    return b;
}

int fmt_build_va_cf(void *cfstr_fmt, struct sysv_args *a, uint64_t *slots, int max) {
    char *f = cf_to_utf8((CFStringRef)cfstr_fmt);
    int n = fmt_build_va(f, 'p', a, slots, max);
    free(f);
    return n;
}

// --- function table --------------------------------------------------------------------------

enum { V_PRINTF, V_SCANF, V_CF, V_WSCANF, V_WPRINTF, V_ONE, V_INTS };
struct vfunc {
    const char *name;
    int kind;
    int fmt;   // index of the format argument (V_ONE: number of fixed arguments)
    int va;    // index of the va_list argument, -1 = variadic
};

static const struct vfunc k_vfuncs[] = {
    {"printf", V_PRINTF, 0, -1},
    {"fprintf", V_PRINTF, 1, -1},
    {"sprintf", V_PRINTF, 1, -1},
    {"snprintf", V_PRINTF, 2, -1},
    {"asprintf", V_PRINTF, 1, -1},
    {"dprintf", V_PRINTF, 1, -1},
    {"syslog", V_PRINTF, 1, -1},
    {"__sprintf_chk", V_PRINTF, 3, -1},
    {"__snprintf_chk", V_PRINTF, 4, -1},
    {"vprintf", V_PRINTF, 0, 1},
    {"vfprintf", V_PRINTF, 1, 2},
    {"vsprintf", V_PRINTF, 1, 2},
    {"vsnprintf", V_PRINTF, 2, 3},
    {"vasprintf", V_PRINTF, 1, 2},
    {"vsyslog", V_PRINTF, 1, 2},
    {"__vsnprintf_chk", V_PRINTF, 4, 5},
    {"__vsprintf_chk", V_PRINTF, 3, 4},
    {"sscanf", V_SCANF, 1, -1},
    {"fscanf", V_SCANF, 1, -1},
    {"scanf", V_SCANF, 0, -1},
    {"vsscanf", V_SCANF, 1, 2},
    {"vfscanf", V_SCANF, 1, 2},
    {"vswscanf", V_WSCANF, 1, 2},
    {"swscanf", V_WSCANF, 1, -1},
    {"NSLog", V_CF, 0, -1},
    {"NSLogv", V_CF, 0, 1},
    {"CFStringCreateWithFormat", V_CF, 2, -1},
    {"CFStringCreateWithFormatAndArguments", V_CF, 2, 3},
    {"CFStringAppendFormat", V_CF, 2, -1},
    {"CFStringAppendFormatAndArguments", V_CF, 2, 3},
    {"open", V_ONE, 2, -1},
    {"openat", V_ONE, 3, -1},
    {"fcntl", V_ONE, 2, -1},
    {"ioctl", V_ONE, 2, -1},
    {"sem_open", V_ONE, 2, -1},
    {"shm_open", V_ONE, 2, -1},
    {"asprintf_l", V_PRINTF, 2, -1},
    {"snprintf_l", V_PRINTF, 3, -1},
    {"sscanf_l", V_SCANF, 2, -1},
    {"swprintf", V_WPRINTF, 2, -1},
    {"syscall", V_INTS, 1, -1},
    {"CGEventCreateScrollWheelEvent", V_INTS, 4, -1},
};

static void *vfunc_host[sizeof k_vfuncs / sizeof *k_vfuncs];

static void call_variadic(const struct vfunc *v, void *host, struct x64_state *st) {
    struct hostcall hc;
    memset(&hc, 0, sizeof hc);
    int nfixed = (v->kind == V_ONE || v->kind == V_INTS) ? v->fmt : (v->va >= 0 ? v->va + 1 : v->fmt + 1);
    for (int i = 0; i < nfixed && i < 6; i++)
        hc.x[i] = st->gpr[k_gpr[i]];
    uint64_t slots[64];
    int n = 0;
    struct sysv_args a;
    if (v->va >= 0)
        sysv_args_va(&a, st->gpr[k_gpr[v->va]]);
    else
        sysv_args_init(&a, st, nfixed, 0);
    const char *fmt = (v->kind == V_ONE || v->kind == V_INTS) ? NULL : (const char *)st->gpr[k_gpr[v->fmt]];
    switch (v->kind) {
    case V_ONE:
        slots[n++] = sysv_next_int(&a);
        break;
    case V_INTS:
        while (n < 6)
            slots[n++] = sysv_next_int(&a);
        break;
    case V_PRINTF:
        n = fmt_build_va(fmt, 'p', &a, slots, 64);
        break;
    case V_SCANF:
        n = fmt_build_va(fmt, 's', &a, slots, 64);
        break;
    case V_WSCANF:
    case V_WPRINTF: {
        char nf[1024];
        const wchar_t *w = (const wchar_t *)fmt;
        size_t i = 0;
        for (; w && w[i] && i < sizeof nf - 1; i++)
            nf[i] = w[i] < 128 ? (char)w[i] : '?';
        nf[i] = 0;
        n = fmt_build_va(nf, v->kind == V_WSCANF ? 's' : 'p', &a, slots, 64);
        break;
    }
    case V_CF:
        n = fmt_build_va_cf((void *)fmt, &a, slots, 64);
        break;
    }
    if (v->va >= 0) {
        hc.x[v->va] = (uint64_t)slots; // arm64 Darwin va_list
        hc.nstack = 0;
    } else {
        memcpy(hc.stack, slots, n * 8);
        hc.nstack = n;
    }
    dx64_call_host(host, &hc);
    st->gpr[RAX] = hc.rx[0];
    st->gpr[RDX] = hc.rx[1];
}

// One special per function; the index is recovered from the handler table.
#define VF(i) \
    static void vf_##i(struct x64_state *st) { call_variadic(&k_vfuncs[i], vfunc_host[i], st); }
VF(0) VF(1) VF(2) VF(3) VF(4) VF(5) VF(6) VF(7) VF(8) VF(9) VF(10) VF(11) VF(12) VF(13) VF(14) VF(15)
VF(16) VF(17) VF(18) VF(19) VF(20) VF(21) VF(22) VF(23) VF(24) VF(25) VF(26) VF(27) VF(28) VF(29) VF(30)
VF(31) VF(32) VF(33) VF(34) VF(35) VF(36) VF(37) VF(38) VF(39) VF(40) VF(41)
static const special_fn k_vf_handlers[] = {
    vf_0,  vf_1,  vf_2,  vf_3,  vf_4,  vf_5,  vf_6,  vf_7,  vf_8,  vf_9,  vf_10, vf_11,
    vf_12, vf_13, vf_14, vf_15, vf_16, vf_17, vf_18, vf_19, vf_20, vf_21, vf_22, vf_23,
    vf_24, vf_25, vf_26, vf_27, vf_28, vf_29, vf_30, vf_31, vf_32, vf_33, vf_34, vf_35,
    vf_36, vf_37, vf_38, vf_39, vf_40, vf_41,
};
_Static_assert(sizeof k_vf_handlers / sizeof *k_vf_handlers == sizeof k_vfuncs / sizeof *k_vfuncs,
               "one handler per variadic function");

// CFCalendarDecomposeAbsoluteTime(cal, CFAbsoluteTime at, const char *desc, int *...)
// CFCalendarComposeAbsoluteTime(cal, CFAbsoluteTime *at, const char *desc, int ...)
// CFCalendarGetComponentDifference(cal, at1, at2, options, desc, int *...)
// CFCalendarAddComponents(cal, CFAbsoluteTime *at, options, desc, int ...)
// One variadic argument per character of desc.
static void *h_decompose, *h_compose, *h_difference, *h_add;
static void cal_call(void *fn, struct x64_state *st, int nfixed_int, int nfixed_fp, int desc_idx) {
    struct hostcall hc;
    memset(&hc, 0, sizeof hc);
    for (int i = 0; i < nfixed_int; i++)
        hc.x[i] = st->gpr[k_gpr[i]];
    memcpy(hc.q, st->xmm, sizeof hc.q);
    const char *desc = (const char *)st->gpr[k_gpr[desc_idx]];
    struct sysv_args a;
    sysv_args_init(&a, st, nfixed_int, nfixed_fp);
    int n = 0;
    for (; desc && desc[n] && n < 64; n++)
        hc.stack[n] = sysv_next_int(&a);
    hc.nstack = n;
    dx64_call_host(fn, &hc);
    st->gpr[RAX] = hc.rx[0];
}
static void sp_cal_decompose(struct x64_state *st) {
    cal_call(h_decompose, st, 2, 1, 1); // cal, desc (at in xmm0)
}
static void sp_cal_compose(struct x64_state *st) {
    cal_call(h_compose, st, 3, 0, 2);
}
static void sp_cal_difference(struct x64_state *st) {
    cal_call(h_difference, st, 3, 2, 2); // cal, options, desc (at1, at2 in xmm0/1)
}
static void sp_cal_add(struct x64_state *st) {
    cal_call(h_add, st, 4, 0, 3);
}

#include <dlfcn.h>
void fmt_install(void) {
    h_decompose = dlsym(RTLD_DEFAULT, "CFCalendarDecomposeAbsoluteTime");
    h_compose = dlsym(RTLD_DEFAULT, "CFCalendarComposeAbsoluteTime");
    h_difference = dlsym(RTLD_DEFAULT, "CFCalendarGetComponentDifference");
    h_add = dlsym(RTLD_DEFAULT, "CFCalendarAddComponents");
    bridge_special("CFCalendarDecomposeAbsoluteTime", sp_cal_decompose);
    bridge_special("CFCalendarComposeAbsoluteTime", sp_cal_compose);
    bridge_special("CFCalendarGetComponentDifference", sp_cal_difference);
    bridge_special("CFCalendarAddComponents", sp_cal_add);
    for (size_t i = 0; i < sizeof k_vfuncs / sizeof *k_vfuncs; i++) {
        vfunc_host[i] = dlsym(RTLD_DEFAULT, k_vfuncs[i].name);
        if (vfunc_host[i])
            bridge_special(k_vfuncs[i].name, k_vf_handlers[i]);
    }
}
