// Human Revolution: persistent cache of the engine's shader text generation.
//
// The engine converts each D3D9 shader to an ARB program text when a material
// is first used (0xa35b20, called once from the program creation at 0xa35600).
// The conversion builds the text from tens of thousands of small string
// operations and costs 50-100 ms per frame while an area streams in, on every
// run. patches.c routes that call through lookup (before) and store (after a
// miss); hits return a malloc'd copy (the engine frees the text).
//
// Key: the D3D9 bytecode (obj+0x180), the permutation state (arg3), the program
// type and stage (obj+0x10). Measured: within a run these determine the text
// exactly; DXH_HR_SHADERTEXT_VERIFY=1 regenerates on hits and compares.
//
//   DXH_HR_SHADERTEXT=0         off
//   DXH_HR_SHADERTEXT_VERIFY=1  generate anyway, log mismatches with the cache
//   cache file: ~/Library/Caches/dxhost/hr-shadertext.bin
#include "common.h"
#include "gmem.h"
#include "thunk.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ARG3_BYTES 32

struct key {
    uint64_t a, b;
};

struct entry {
    struct key k;
    uint32_t type_out, len;
    char *text;
    struct entry *next;
};

#define BUCKETS 16384
static struct entry *table[BUCKETS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *file;
static int mode = -1; // 0 off, 1 on, 2 verify
static unsigned hits, misses, mismatches;

static uint64_t fnv(const void *p, size_t n, uint64_t h) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// Length of a D3D9 shader token stream (up to and including the end token), 0 if invalid.
static uint32_t d3d_len(gaddr_t bc) {
    if (!bc || !gmem_is_mapped(bc, 4) || (gread32(bc) & 0xfffe0000u) != 0xfffe0000u) return 0;
    uint32_t i = 1;
    while (i < (1u << 18)) {
        if (!gmem_is_mapped(bc + 4 * i, 4)) return 0;
        uint32_t t = gread32(bc + 4 * i);
        if (t == 0x0000ffffu) return 4 * (i + 1);
        if ((t & 0xffff) == 0xfffe) i += (t >> 16) + 1; // comment block
        else i += ((t >> 24) & 0xf) + 1;                // instruction (SM2+ length field)
    }
    return 0;
}

static bool make_key(gaddr_t obj, uint32_t type, gaddr_t arg3, struct key *k) {
    gaddr_t bc = gread32(obj + 0x180);
    uint32_t len = d3d_len(bc);
    if (!len || !arg3 || !gmem_is_mapped(arg3, ARG3_BYTES)) return false;
    uint32_t extra[3] = {type, gread32(obj + 0x10), len};
    k->a = fnv(extra, sizeof extra, fnv(g2h(arg3), ARG3_BYTES, fnv(g2h(bc), len, 1469598103934665603ull)));
    k->b = fnv(extra, sizeof extra, fnv(g2h(arg3), ARG3_BYTES, fnv(g2h(bc), len, 0x84222325cbf29ce4ull)));
    return true;
}

static struct entry *find(const struct key *k) {
    for (struct entry *e = table[k->a & (BUCKETS - 1)]; e; e = e->next)
        if (e->k.a == k->a && e->k.b == k->b) return e;
    return NULL;
}

static struct entry *add(const struct key *k, uint32_t type_out, const char *text, uint32_t len) {
    struct entry *e = calloc(1, sizeof *e);
    e->k = *k, e->type_out = type_out, e->len = len;
    e->text = malloc(len + 1);
    memcpy(e->text, text, len);
    e->text[len] = 0;
    e->next = table[k->a & (BUCKETS - 1)];
    table[k->a & (BUCKETS - 1)] = e;
    return e;
}

// File records: key (16) | type_out (4) | len (4) | text
static void init(void) {
    const char *e = getenv("DXH_HR_SHADERTEXT");
    mode = e && !atoi(e) ? 0 : getenv("DXH_HR_SHADERTEXT_VERIFY") && atoi(getenv("DXH_HR_SHADERTEXT_VERIFY")) ? 2 : 1;
    if (!mode) return;
    const char *home = getenv("HOME");
    if (!home) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/Library/Caches/dxhost", home);
    mkdir(path, 0755);
    strlcat(path, "/hr-shadertext.bin", sizeof path);
    FILE *f = fopen(path, "rb");
    unsigned n = 0;
    if (f) {
        struct key k;
        uint32_t hdr[2];
        while (fread(&k, sizeof k, 1, f) == 1 && fread(hdr, sizeof hdr, 1, f) == 1 && hdr[1] < (16u << 20)) {
            char *t = malloc(hdr[1]);
            if (fread(t, 1, hdr[1], f) != hdr[1]) {
                free(t);
                break;
            }
            if (!find(&k)) add(&k, hdr[0], t, hdr[1]), n++;
            free(t);
        }
        fclose(f);
    }
    file = fopen(path, "ab");
    LOGI("hr-shadertext: %u cached shader texts%s", n, mode == 2 ? " (verify mode)" : "");
}

static __thread struct {
    gaddr_t obj;
    struct key k;
    bool valid;
    struct entry *cached; // verify mode: the hit that is regenerated anyway
} pending;

THUNK_AS(dxh_hr_shader_text_lookup, "_dxh_hr_shader_text_lookup") {
    gaddr_t obj = ARG(0), typep = ARG(1), arg3 = ARG(2);
    pthread_mutex_lock(&lock);
    if (mode < 0) init();
    pending.valid = false, pending.cached = NULL;
    if (mode && make_key(obj, gread32(typep), arg3, &pending.k)) {
        pending.obj = obj, pending.valid = true;
        struct entry *e = find(&pending.k);
        if (e && mode == 1) {
            hits++;
            pthread_mutex_unlock(&lock);
            gaddr_t g = gheap_alloc(e->len + 1);
            memcpy(g2h(g), e->text, e->len + 1);
            gwrite32(typep, e->type_out);
            pending.valid = false;
            RET(g);
        }
        pending.cached = e;
    }
    pthread_mutex_unlock(&lock);
    RET(0);
}

THUNK_AS(dxh_hr_shader_text_store, "_dxh_hr_shader_text_store") {
    gaddr_t text = ARG(0), obj = ARG(1), typep = ARG(2);
    if (!pending.valid || pending.obj != obj || !text) return;
    pending.valid = false;
    const char *t = g2h(text);
    uint32_t len = (uint32_t)strlen(t), type_out = gread32(typep);
    pthread_mutex_lock(&lock);
    if (pending.cached) {
        if (pending.cached->len != len || memcmp(pending.cached->text, t, len) || pending.cached->type_out != type_out) {
            if (mismatches++ < 20)
                LOGE("hr-shadertext: MISMATCH with the cached text (len %u vs %u): the key misses an input",
                     pending.cached->len, len);
        } else {
            hits++;
        }
    } else if (!find(&pending.k)) {
        misses++;
        add(&pending.k, type_out, t, len);
        if (file) {
            uint32_t hdr[2] = {type_out, len};
            fwrite(&pending.k, sizeof pending.k, 1, file);
            fwrite(hdr, sizeof hdr, 1, file);
            fwrite(t, 1, len, file);
            fflush(file);
        }
    }
    if ((hits + misses) % 500 == 0)
        LOGI("hr-shadertext: %u hits, %u generated%s", hits, misses, mismatches ? " (MISMATCHES!)" : "");
    pthread_mutex_unlock(&lock);
}
