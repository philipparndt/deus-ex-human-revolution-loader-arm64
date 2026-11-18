// The Visual C++ 2008 / 2010 runtimes (msvcr90.dll, msvcr100.dll) for game
// DLLs that link them dynamically (The Fall's Wwise and Steamworks plugins):
// start-up (_initterm, _onexit, locks), memory, a few string and math
// functions. Structured / C++ exception handlers are not implemented (fatal
// when an exception reaches them).
//
// The _CI* math helpers take their arguments on the x87 stack, which host
// calls cannot read: they are small guest routines that store st(0) (and
// st(1)) to the stack and call a host function (win_crt_snippet).
#include "win.h"

#include "../api/common.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Both runtimes get the same implementation.
#define CRT_C(name)                                                                                \
    static void crt_##name(struct guest_regs *r);                                                  \
    THUNK_AS(w_msvcr90_##name, "msvcr90.dll!" #name) { crt_##name(r); }                            \
    THUNK_AS(w_msvcr100_##name, "msvcr100.dll!" #name) { crt_##name(r); }                          \
    static void crt_##name(__attribute__((unused)) struct guest_regs *r)
#define CRT_ALIAS(id, symname, impl)                                                               \
    THUNK_AS(w_msvcr90_##id, "msvcr90.dll!" symname) { crt_##impl(r); }                           \
    THUNK_AS(w_msvcr100_##id, "msvcr100.dll!" symname) { crt_##impl(r); }

// --- start-up and exit ------------------------------------------------------------------------------------------
// _initterm(begin, end): call every non-null function pointer
CRT_C(_initterm) {
    for (gaddr_t p = ARG(0); p < ARG(1); p += 4)
        if (gread32(p)) cpu_call(gread32(p), 0, NULL);
}
// _initterm_e: the same, stopping at the first that returns non-zero
CRT_C(_initterm_e) {
    for (gaddr_t p = ARG(0); p < ARG(1); p += 4)
        if (gread32(p)) {
            uint32_t rc = (uint32_t)cpu_call(gread32(p), 0, NULL);
            if (rc) RET(rc);
        }
    RET(0);
}
// Exit handlers are not run (the process ends with _exit).
CRT_C(_onexit) { RET(ARG(0)); }
CRT_C(__dllonexit) { RET(ARG(0)); }
CRT_C(_amsg_exit) { fatal("msvcr: _amsg_exit(%u)", ARG(0)); }
CRT_C(_purecall) { fatal("msvcr: pure virtual function called"); }
CRT_ALIAS(terminate, "?terminate@@YAXXZ", _purecall)
CRT_C(_crt_debugger_hook) {}
CRT_C(__clean_type_info_names_internal) {}
CRT_ALIAS(type_info_dtor, "?_type_info_dtor_internal_method@type_info@@QAEXXZ", __clean_type_info_names_internal)
CRT_C(_encode_pointer) { RET(ARG(0)); }
CRT_C(_decode_pointer) { RET(ARG(0)); }
CRT_C(_encoded_null) { RET(0); }

static pthread_mutex_t crt_locks[64];
static pthread_once_t crt_locks_once = PTHREAD_ONCE_INIT;
static void crt_locks_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    for (int i = 0; i < 64; i++) pthread_mutex_init(&crt_locks[i], &a);
}
CRT_C(_lock) {
    pthread_once(&crt_locks_once, crt_locks_init);
    pthread_mutex_lock(&crt_locks[ARG(0) & 63]);
}
CRT_C(_unlock) {
    pthread_once(&crt_locks_once, crt_locks_init);
    pthread_mutex_unlock(&crt_locks[ARG(0) & 63]);
}

// Exception handlers: only reached when an exception is raised
CRT_C(__CxxFrameHandler3) { fatal("msvcr: C++ exception handling (__CxxFrameHandler3) is not implemented"); }
CRT_C(__CppXcptFilter) { RET(0); } // EXCEPTION_CONTINUE_SEARCH
CRT_C(_except_handler3) { fatal("msvcr: structured exception handling (_except_handler3) is not implemented"); }
CRT_C(_except_handler4_common) { fatal("msvcr: structured exception handling (_except_handler4) is not implemented"); }

static void adjust_fdiv_init(gaddr_t a) { gwrite32(a, 0); }
GDATA_AS(msvcr90_adjust_fdiv, "msvcr90.dll!_adjust_fdiv", 4, adjust_fdiv_init);

// --- memory -----------------------------------------------------------------------------------------------------
CRT_C(malloc) { RET(gheap_alloc(ARG(0) ? ARG(0) : 1)); }
CRT_C(free) {
    if (ARG(0)) gheap_free(ARG(0));
}
CRT_ALIAS(op_new, "??2@YAPAXI@Z", malloc)
CRT_ALIAS(op_delete, "??3@YAXPAX@Z", free)
CRT_ALIAS(malloc_crt, "_malloc_crt", malloc)
CRT_C(memcpy) {
    memmove(g2h(ARG(0)), g2h(ARG(1)), ARG(2));
    RET(ARG(0));
}
CRT_C(memset) {
    memset(g2h(ARG(0)), (int)ARG(1), ARG(2));
    RET(ARG(0));
}

// --- strings ------------------------------------------------------------------------------------------------------
CRT_C(strncpy) {
    strncpy(g2h(ARG(0)), ARGS(1), ARG(2));
    RET(ARG(0));
}
// strncpy_s(dst, dstsize, src, count): _TRUNCATE = (size_t)-1
CRT_C(strncpy_s) {
    uint32_t cap = ARG(1), n = ARG(3);
    if (!ARG(0) || !cap) RET(22);
    const char *s = ARGS(2);
    size_t l = strnlen(s, n == 0xffffffff ? cap - 1 : n);
    if (l >= cap) l = cap - 1;
    memcpy(g2h(ARG(0)), s, l);
    ((char *)g2h(ARG(0)))[l] = 0;
    RET(0);
}
static uint32_t wlen(gaddr_t s) {
    uint32_t n = 0;
    while (gread16(s + 2 * n)) n++;
    return n;
}
// wcsncpy_s(dst, dstsize, src, count), wcsncat_s(dst, dstsize, src, count)
static uint32_t wcopy(gaddr_t dst, uint32_t cap, uint32_t at, gaddr_t src, uint32_t n) {
    if (!dst || !cap) return 22;
    uint32_t i = 0;
    for (; at + i + 1 < cap && i < n; i++) {
        uint16_t c = gread16(src + 2 * i);
        if (!c) break;
        gwrite16(dst + 2 * (at + i), c);
    }
    gwrite16(dst + 2 * (at + i), 0);
    return 0;
}
CRT_C(wcsncpy_s) { RET(wcopy(ARG(0), ARG(1), 0, ARG(2), ARG(3))); }
CRT_C(wcsncat_s) { RET(wcopy(ARG(0), ARG(1), wlen(ARG(0)), ARG(2), ARG(3))); }
CRT_C(printf) {
    char buf[2048];
    gfmt_vsnprintf(buf, sizeof buf, ARGS(0), GVA_FROM_ARG(1));
    LOGI("msvcr: %s", buf);
    RET(strlen(buf));
}
CRT_C(_snprintf) {
    char *s = NULL;
    int n = gfmt_vasprintf(&s, ARGS(2), GVA_FROM_ARG(3));
    uint32_t cap = ARG(1);
    if (n < 0) RET(0xffffffff);
    memcpy(g2h(ARG(0)), s, (uint32_t)n < cap ? (size_t)n + 1 : cap);
    free(s);
    RET((uint32_t)n <= cap ? (uint32_t)n : 0xffffffff); // _snprintf: -1 if truncated
}
// _vswprintf_c_l(buf, count, fmt, locale, va): wide formatting is not implemented (empty string)
CRT_C(_vswprintf_c_l) {
    if (ARG(0) && ARG(1)) gwrite16(ARG(0), 0);
    RET(0);
}

// qsort(base, n, size, cmp): insertion sort calling the guest comparator
CRT_C(qsort) {
    gaddr_t base = ARG(0), cmp = ARG(3);
    uint32_t n = ARG(1), sz = ARG(2);
    uint8_t *tmp = malloc(sz ? sz : 1);
    for (uint32_t i = 1; i < n; i++) {
        uint32_t j = i;
        memcpy(tmp, g2h(base + i * sz), sz);
        gaddr_t t = gheap_memdup(tmp, sz);
        while (j > 0) {
            uint32_t args[2] = {base + (j - 1) * sz, t};
            if ((int32_t)cpu_call(cmp, 2, args) <= 0) break;
            memcpy(g2h(base + j * sz), g2h(base + (j - 1) * sz), sz);
            j--;
        }
        memcpy(g2h(base + j * sz), tmp, sz);
        gheap_free(t);
    }
    free(tmp);
}
static uint32_t rand_state = 1;
CRT_C(srand) { rand_state = ARG(0); }
CRT_C(rand) {
    rand_state = rand_state * 214013u + 2531011u;
    RET((rand_state >> 16) & 0x7fff);
}
CRT_C(_time64) {
    int64_t t = (int64_t)time(NULL);
    if (ARG(0)) gwrite32(ARG(0), (uint32_t)t), gwrite32(ARG(0) + 4, (uint32_t)((uint64_t)t >> 32));
    RET64((uint64_t)t);
}

// --- math -----------------------------------------------------------------------------------------------------------
CRT_C(ceil) { RETD(ceil(ARGD(0))); }
CRT_C(floor) { RETD(floor(ARGD(0))); }
CRT_C(_finite) { RET(isfinite(ARGD(0)) ? 1 : 0); }

// Host halves of the _CI* routines: cdecl, double arguments on the stack.
THUNK_AS(w_ci_acos, "msvcrt-ci!acos") { RETD(acos(ARGD(0))); }
THUNK_AS(w_ci_atan, "msvcrt-ci!atan") { RETD(atan(ARGD(0))); }
THUNK_AS(w_ci_cos, "msvcrt-ci!cos") { RETD(cos(ARGD(0))); }
THUNK_AS(w_ci_exp, "msvcrt-ci!exp") { RETD(exp(ARGD(0))); }
THUNK_AS(w_ci_log, "msvcrt-ci!log") { RETD(log(ARGD(0))); }
THUNK_AS(w_ci_log10, "msvcrt-ci!log10") { RETD(log10(ARGD(0))); }
THUNK_AS(w_ci_sin, "msvcrt-ci!sin") { RETD(sin(ARGD(0))); }
THUNK_AS(w_ci_sqrt, "msvcrt-ci!sqrt") { RETD(sqrt(ARGD(0))); }
THUNK_AS(w_ci_tan, "msvcrt-ci!tan") { RETD(tan(ARGD(0))); }
THUNK_AS(w_ci_tanh, "msvcrt-ci!tanh") { RETD(tanh(ARGD(0))); }
// two arguments: x was st(1), y st(0)
THUNK_AS(w_ci_pow, "msvcrt-ci!pow") { RETD(pow(ARGD(0), ARGD(2))); }
THUNK_AS(w_ci_fmod, "msvcrt-ci!fmod") { RETD(fmod(ARGD(0), ARGD(2))); }

// Guest routine for "_CIname": one argument
//   sub esp, 8; fstp qword [esp]; call host; add esp, 8; ret
// two arguments (st(1) = x, st(0) = y):
//   sub esp, 16; fstp qword [esp+8]; fstp qword [esp]; call host; add esp, 16; ret
gaddr_t win_crt_snippet(const char *full) {
    static gaddr_t page;
    static uint32_t used;
    static struct {
        char name[16];
        gaddr_t at;
    } made[16];
    static int nmade;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    const char *bang = strchr(full, '!');
    if (!bang || strncmp(full, "msvcr", 5) || strncmp(bang + 1, "_CI", 3)) return 0;
    const char *fn = bang + 4;
    char host[64];
    snprintf(host, sizeof host, "msvcrt-ci!%s", fn);
    gaddr_t target = hostsym_lookup(host);
    if (!target) return 0;
    bool two = !strcmp(fn, "pow") || !strcmp(fn, "fmod");
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nmade; i++)
        if (!strcmp(made[i].name, fn)) {
            pthread_mutex_unlock(&lock);
            return made[i].at;
        }
    if (!page) page = gmem_map_anywhere(0x1000, GPROT_RWX, 0);
    gaddr_t at = page + used;
    uint8_t *c = g2h(at);
    int n = 0;
    if (two) {
        memcpy(c + n, "\x83\xec\x10\xdd\x5c\x24\x08\xdd\x1c\x24", 10), n += 10;
    } else {
        memcpy(c + n, "\x83\xec\x08\xdd\x1c\x24", 6), n += 6;
    }
    c[n++] = 0xe8;
    uint32_t rel = target - (at + (uint32_t)n + 4);
    memcpy(c + n, &rel, 4), n += 4;
    memcpy(c + n, two ? "\x83\xc4\x10\xc3" : "\x83\xc4\x08\xc3", 4), n += 4;
    used += (uint32_t)(n + 15) & ~15u;
    if (nmade < 16) strlcpy(made[nmade].name, fn, sizeof made[nmade].name), made[nmade++].at = at;
    pthread_mutex_unlock(&lock);
    return at;
}
