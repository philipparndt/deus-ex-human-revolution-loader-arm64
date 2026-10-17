// Metal renderer: shader compilation (ARB program text -> MSL -> Metal library).
//
// Programs are translated once per distinct text and compiled by background
// threads. Metal's compile cost is mostly per library, so the background
// compiles batches of BATCH shaders as one library (each in its own namespace;
// about 4x cheaper per shader). A draw that needs a shader not compiled yet
// either skips the draw and moves the shader to the front (default; it is then
// compiled alone) or waits (DXH_METAL_WAIT=1).
//
// Metal caches compiled libraries by source text, but batch compositions
// depend on timing. So batch sources are kept in a cache directory
// (DXH_METAL_CACHE, default ~/Library/Caches/dxhost/mgl, "0" = off) with an
// index from each shader's MSL hash to its batch: later runs compile the very
// same batch text, which Metal answers from its cache. Metal's cache is shared
// and evicts, so dxhost --metal-precompile also builds <batch>.metallib files
// with the offline Metal compiler (if installed); those load without compiling.
#include "mgl.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <unistd.h>

#define BATCH 16
#define URGENT_BATCH 8
#define BATCH_WAIT_NS 30000000ull // how long a queued shader waits for its batch to fill

struct mgl_batch {
    uint64_t id;            // hash of the batch source
    struct mgl_batch *next;
    __strong id<MTLLibrary> lib;
    int state;              // 0 = not loaded, SH_QUEUED, SH_COMPILING, SH_DONE
    bool failed, urgent;
};

static pthread_mutex_t compile_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t compile_cond = PTHREAD_COND_INITIALIZER;
static uint32_t shader_serial;
#define SH_BUCKETS 65536
static struct mgl_shader *sh_table[SH_BUCKETS];

// Compile statistics, logged with the per-second renderer counters.
_Atomic uint64_t mgl_compile_ms, mgl_compile_shaders, mgl_compile_libs;

static uint64_t text_hash(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// DXH_METAL_SALT: a comment in every source, so Metal's cache misses (first-run measurements)
static const char *salt(void) {
    static const char *s = (const char *)-1;
    if (s == (const char *)-1) s = getenv("DXH_METAL_SALT");
    return s;
}

// --- persistent batch cache (under compile_lock) ---------------------------------------------
struct idx_ent {
    uint64_t msl;           // 0 = empty
    struct mgl_batch *b;
    int member;             // -1: the batch is a single shader
};
static struct idx_ent *idx;
static size_t idx_cap, idx_n;
#define BATCH_BUCKETS 4096
static struct mgl_batch *batches[BATCH_BUCKETS];
static char cache_dir[1024];
static bool cache_on;
static bool offline; // dxhost --metal-precompile

// Program texts seen in any run ("programs" in the cache directory): hashes of
// the recorded ones, so each text is appended once.
static uint64_t *known;
static size_t known_cap, known_n;
static bool known_add(uint64_t h) { // false: already known
    if (!h) h = 1;
    if ((known_n + 1) * 2 > known_cap) {
        size_t oc = known_cap, nc = oc ? oc * 2 : 16384;
        uint64_t *o = known;
        known = calloc(nc, sizeof *known), known_cap = nc, known_n = 0;
        for (size_t i = 0; i < oc; i++)
            if (o[i]) known_add(o[i]);
        free(o);
    }
    size_t i = h & (known_cap - 1);
    while (known[i] && known[i] != h) i = (i + 1) & (known_cap - 1);
    if (known[i]) return false;
    known[i] = h, known_n++;
    return true;
}

const char *mgl_cache_dir(void) { return cache_on ? cache_dir : NULL; }

static dispatch_queue_t writer_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("mgl cache writer",
                                  dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    });
    return q;
}

void mgl_cache_append(const char *name, const void *header, size_t hlen, const void *data, size_t len) {
    if (!cache_on || !len) return;
    char *path = malloc(1100);
    snprintf(path, 1100, "%s/%s", cache_dir, name);
    void *h = hlen ? malloc(hlen) : NULL, *d = malloc(len);
    if (hlen) memcpy(h, header, hlen);
    memcpy(d, data, len);
    dispatch_async(writer_queue(), ^{
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            struct stat st;
            bool ok = true;
            if (hlen && !fstat(fd, &st) && st.st_size == 0) ok = write(fd, h, hlen) == (ssize_t)hlen;
            if (ok && write(fd, d, len) != (ssize_t)len) ok = false;
            if (!ok) LOGE("mgl: cannot write %s", path);
            close(fd);
        }
        free(path), free(h), free(d);
    });
}

// Reads the recorded programs; fn(text, len) per record (text NUL-terminated).
static int programs_read(void (^fn)(const char *text, uint32_t len)) {
    char path[1100];
    snprintf(path, sizeof path, "%s/programs", cache_dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int n = 0;
    unsigned long long h;
    unsigned len;
    while (fscanf(f, "P %llx %u", &h, &len) == 2 && fgetc(f) == '\n') {
        char *t = malloc(len + 1);
        if (fread(t, 1, len, f) != len) {
            free(t);
            break;
        }
        t[len] = 0;
        fgetc(f); // newline after the text
        fn(t, len);
        free(t);
        n++;
    }
    fclose(f);
    return n;
}

static void *warm_thread(void *arg);

static struct mgl_batch *batch_get(uint64_t id) {
    struct mgl_batch *b = batches[id & (BATCH_BUCKETS - 1)];
    while (b && b->id != id) b = b->next;
    if (!b) {
        b = calloc(1, sizeof *b);
        b->id = id;
        b->next = batches[id & (BATCH_BUCKETS - 1)];
        batches[id & (BATCH_BUCKETS - 1)] = b;
    }
    return b;
}

static void idx_put(uint64_t msl, struct mgl_batch *b, int member) {
    if (!msl) msl = 1;
    if ((idx_n + 1) * 2 > idx_cap) {
        size_t oc = idx_cap, nc = oc ? oc * 2 : 16384;
        struct idx_ent *o = idx;
        idx = calloc(nc, sizeof *idx), idx_cap = nc, idx_n = 0;
        for (size_t i = 0; i < oc; i++)
            if (o[i].msl) idx_put(o[i].msl, o[i].b, o[i].member);
        free(o);
    }
    size_t i = msl & (idx_cap - 1);
    while (idx[i].msl && idx[i].msl != msl) i = (i + 1) & (idx_cap - 1);
    if (!idx[i].msl) idx_n++;
    idx[i] = (struct idx_ent){msl, b, member};
}

static struct idx_ent *idx_find(uint64_t msl) {
    if (!msl) msl = 1;
    if (!idx_cap) return NULL;
    size_t i = msl & (idx_cap - 1);
    while (idx[i].msl) {
        if (idx[i].msl == msl) return &idx[i];
        i = (i + 1) & (idx_cap - 1);
    }
    return NULL;
}

static void cache_init(void) {
    const char *e = getenv("DXH_METAL_CACHE");
    if (e && !strcmp(e, "0")) return;
    if (e) snprintf(cache_dir, sizeof cache_dir, "%s", e);
    else snprintf(cache_dir, sizeof cache_dir, "%s/Library/Caches/dxhost/mgl", getenv("HOME") ? getenv("HOME") : "/tmp");
    [[NSFileManager defaultManager] createDirectoryAtPath:@(cache_dir) withIntermediateDirectories:YES attributes:nil
                                                    error:nil];
    cache_on = true;
    char path[1100];
    snprintf(path, sizeof path, "%s/index", cache_dir);
    FILE *f = fopen(path, "r");
    int n = 0;
    if (f) {
        unsigned long long msl, id;
        int member;
        while (fscanf(f, "%llx %llx %d", &msl, &id, &member) == 3) idx_put(msl, batch_get(id), member), n++;
        fclose(f);
    }
    __block int np = 0;
    programs_read(^(const char *t, uint32_t len) {
      known_add(text_hash((const uint8_t *)t, len));
      np++;
    });
    LOGI("mgl: shader cache %s: %d shaders, %d recorded programs", cache_dir, n, np);
    // DXH_METAL_WARM=0: no background warm-up of the recorded programs and pipelines
    const char *w = getenv("DXH_METAL_WARM");
    if (np && !offline && !(w && !strcmp(w, "0"))) {
        pthread_t t;
        pthread_create(&t, NULL, warm_thread, NULL);
        pthread_detach(t);
    }
}

// With compile_lock held.
static void ensure_cache(void) {
    static bool ready;
    if (!ready) ready = true, cache_init();
}

static void cache_store(NSString *src, uint64_t id, struct mgl_shader **list, int n) {
    if (!cache_on) return;
    char path[1100], tmp[1200];
    snprintf(path, sizeof path, "%s/%016llx.metal", cache_dir, (unsigned long long)id);
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    if (![src writeToFile:@(tmp) atomically:NO encoding:NSUTF8StringEncoding error:nil] || rename(tmp, path)) return;
    char line[64 * BATCH + 64], *l = line;
    for (int i = 0; i < n; i++)
        l += snprintf(l, sizeof line - (l - line), "%016llx %016llx %d\n", (unsigned long long)list[i]->msl_hash,
                      (unsigned long long)id, n == 1 ? -1 : i);
    snprintf(path, sizeof path, "%s/index", cache_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        if (write(fd, line, l - line) < 0) LOGE("mgl: cannot write the shader cache index");
        close(fd);
    }
}

// --- sources -----------------------------------------------------------------------------------
static const char *const msl_head = "#include <metal_stdlib>\nusing namespace metal;\n"
                                    "#pragma clang diagnostic ignored \"-Wunused-variable\"\n";
static const char *const msl_fconst = "constant int dx_alpha_func [[function_constant(0)]];\n";

// One library from the MSL of n shaders; member i lives in namespace s<i>.
static NSString *batch_source(struct mgl_shader **list, int n) {
    NSMutableString *b = [NSMutableString new];
    if (salt()) [b appendFormat:@"// %s\n", salt()];
    [b appendFormat:@"%s%s", msl_head, msl_fconst];
    for (int i = 0; i < n; i++) {
        NSMutableString *m = [NSMutableString stringWithUTF8String:list[i]->msl];
        [m replaceOccurrencesOfString:@(msl_head) withString:@"" options:0 range:NSMakeRange(0, m.length)];
        [m replaceOccurrencesOfString:@(msl_fconst) withString:@"" options:0 range:NSMakeRange(0, m.length)];
        [m replaceOccurrencesOfString:@" dx_fp(" withString:[NSString stringWithFormat:@" dx_fp_%d(", i] options:0
                                range:NSMakeRange(0, m.length)];
        [m replaceOccurrencesOfString:@" dx_vp(" withString:[NSString stringWithFormat:@" dx_vp_%d(", i] options:0
                                range:NSMakeRange(0, m.length)];
        [b appendFormat:@"namespace s%d {\n%@}\n", i, m];
    }
    return b;
}

static void set_entry(struct mgl_shader *sh, int member) {
    char k = sh->info.vertex ? 'v' : 'f';
    if (member < 0) snprintf(sh->fn_name, sizeof sh->fn_name, "dx_%cp", k);
    else snprintf(sh->fn_name, sizeof sh->fn_name, "s%d::dx_%cp_%d", member, k, member);
}

// The function the first draw most likely needs (fragment: alpha test off),
// made off the draw thread.
static void prepare_functions(struct mgl_shader *sh) {
    if (!sh->lib) return;
    if (sh->info.vertex) {
        sh->fn[0] = [sh->lib newFunctionWithName:@(sh->fn_name)];
    } else {
        MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
        int v = 7;
        [cv setConstantValue:&v type:MTLDataTypeInt atIndex:0];
        sh->fn[7] = [sh->lib newFunctionWithName:@(sh->fn_name) constantValues:cv error:nil];
    }
}

static id<MTLLibrary> compile_source(NSString *src, int shaders, uint32_t first_serial) {
    NSError *e = nil;
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.mathMode = MTLMathModeSafe;
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    id<MTLLibrary> lib = [mgl_dev newLibraryWithSource:src options:o error:&e];
    double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
    atomic_fetch_add(&mgl_compile_ms, (uint64_t)ms);
    atomic_fetch_add(&mgl_compile_shaders, (uint64_t)shaders);
    atomic_fetch_add(&mgl_compile_libs, 1);
    if (ms > 20.0 * (shaders > 0 ? shaders : 1))
        LOGI("mgl: shader %u%s: Metal compile %.1f ms (%d shader%s)", first_serial, shaders > 1 ? "+" : "", ms, shaders,
             shaders == 1 ? "" : "s");
    if (!lib) LOGE("mgl: shader %u: Metal compile failed: %s", first_serial, e.localizedDescription.UTF8String);
    return lib;
}

// --- queues (under compile_lock) ---------------------------------------------------------------
// Shaders waiting for a compile; urgent ones (a draw waits) go to the front.
static struct mgl_shader **cq;
static size_t cq_head, cq_tail, cq_cap;
// Cached batches waiting to be loaded.
static struct mgl_batch **bq;
static size_t bq_head, bq_tail, bq_cap;
static int background_compilers;
static void *compile_worker(void *arg);

static void ring_grow(void ***ring, size_t *head, size_t *tail, size_t *cap) {
    size_t nc = *cap ? *cap * 2 : 1024;
    void **n = malloc(nc * sizeof *n);
    for (size_t i = 0; i < *cap; i++) n[i] = (*ring)[(*head + i) % *cap];
    free(*ring);
    *ring = n, *tail -= *head, *head = 0, *cap = nc;
}
static void ring_push(void ***ring, size_t *head, size_t *tail, size_t *cap, void *x, bool front) {
    if (*tail - *head == *cap) ring_grow(ring, head, tail, cap);
    if (front) (*ring)[--*head % *cap] = x; // indices wrap; capacities are powers of two
    else (*ring)[(*tail)++ % *cap] = x;
    pthread_cond_signal(&compile_cond);
}

static void start_workers(void) {
    static bool started;
    if (started) return;
    started = true;
    // Few threads: while they compile, programs pile up and form batches. Metal's
    // compiler service runs several compiles in parallel by itself.
    int n = 3;
    const char *e = getenv("DXH_METAL_COMPILERS"); // background compile threads (0 = compile at first draw)
    if (e) n = atoi(e);
    else if (offline) n = (int)NSProcessInfo.processInfo.activeProcessorCount;
    background_compilers = n;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        pthread_create(&t, NULL, compile_worker, NULL);
        pthread_detach(t);
    }
}

static void compile_queue_push(struct mgl_shader *sh, bool front) {
    start_workers();
    sh->queued_at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ring_push((void ***)&cq, &cq_head, &cq_tail, &cq_cap, sh, front);
}

static void batch_queue_push(struct mgl_batch *b, bool front) {
    start_workers();
    ring_push((void ***)&bq, &bq_head, &bq_tail, &bq_cap, b, front);
}

// Compiles shaders (state SH_COMPILING, msl set) as one library. Called with
// compile_lock held, dropped meanwhile. A failed batch is retried shader by shader.
static void compile_list(struct mgl_shader **list, int n) {
    pthread_mutex_unlock(&compile_lock);
    id<MTLLibrary> lib;
    uint64_t id = 0;
    @autoreleasepool {
        NSString *src = n == 1 ? (salt() ? [NSString stringWithFormat:@"// %s\n%s", salt(), list[0]->msl] : @(list[0]->msl))
                               : batch_source(list, n);
        lib = compile_source(src, n, list[0]->serial);
        if (lib) {
            const char *u = src.UTF8String;
            id = text_hash((const uint8_t *)u, strlen(u));
            for (int i = 0; i < n; i++) {
                list[i]->lib = lib;
                set_entry(list[i], n == 1 ? -1 : i);
                prepare_functions(list[i]);
            }
            cache_store(src, id, list, n);
        }
    }
    pthread_mutex_lock(&compile_lock);
    if (!lib && n > 1) {
        for (int i = 0; i < n; i++) compile_list(&list[i], 1);
        return;
    }
    struct mgl_batch *b = lib && cache_on ? batch_get(id) : NULL;
    if (b) b->lib = lib, b->state = SH_DONE;
    for (int i = 0; i < n; i++) {
        struct mgl_shader *sh = list[i];
        if (b) idx_put(sh->msl_hash, b, n == 1 ? -1 : i);
        free(sh->msl);
        sh->msl = NULL;
        sh->failed = !lib;
        __atomic_store_n(&sh->state, SH_DONE, __ATOMIC_RELEASE);
    }
    pthread_cond_broadcast(&compile_cond);
}

// Loads a cached batch. Called with compile_lock held, dropped meanwhile.
static void load_batch(struct mgl_batch *b) {
    b->state = SH_COMPILING;
    pthread_mutex_unlock(&compile_lock);
    id<MTLLibrary> lib = nil;
    @autoreleasepool {
        char path[1100];
        snprintf(path, sizeof path, "%s/%016llx.metallib", cache_dir, (unsigned long long)b->id);
        if (!access(path, R_OK)) lib = [mgl_dev newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:nil];
        if (!lib) {
            snprintf(path, sizeof path, "%s/%016llx.metal", cache_dir, (unsigned long long)b->id);
            NSString *src = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:nil];
            if (src) lib = compile_source(src, 0, 0);
            else LOGE("mgl: shader cache: %s missing", path);
        }
    }
    pthread_mutex_lock(&compile_lock);
    b->lib = lib;
    b->failed = !lib;
    b->state = SH_DONE;
    pthread_cond_broadcast(&compile_cond);
}

// A shader that refers to a loaded batch becomes ready; a failed batch sends it
// to its own compile. With compile_lock held.
static void resolve_batch(struct mgl_shader *sh) {
    struct mgl_batch *b = sh->batch;
    if (!b || b->state != SH_DONE || sh->state != SH_QUEUED) return;
    sh->batch = NULL;
    if (b->failed) {
        compile_queue_push(sh, sh->urgent);
        return;
    }
    sh->lib = b->lib;
    struct idx_ent *e = idx_find(sh->msl_hash);
    set_entry(sh, e ? e->member : -1);
    free(sh->msl);
    sh->msl = NULL;
    __atomic_store_n(&sh->state, SH_DONE, __ATOMIC_RELEASE);
}

static void *compile_worker(void *arg) {
    pthread_setname_np("mgl compile");
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    pthread_mutex_lock(&compile_lock);
    for (;;) {
        // cached batches first: cheap, and their shaders were asked for
        if (bq_head != bq_tail) {
            struct mgl_batch *b = bq[bq_head++ % bq_cap];
            if (b->state == SH_QUEUED) load_batch(b);
            continue;
        }
        // let a batch fill up: the game hands programs over one by one
        size_t queued = cq_tail - cq_head;
        if (queued && queued < BATCH) {
            struct mgl_shader *first = cq[cq_head % cq_cap];
            uint64_t age = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - first->queued_at;
            if (!first->urgent && first->state == SH_QUEUED && !first->batch && age < BATCH_WAIT_NS) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                uint64_t ns = ts.tv_nsec + (BATCH_WAIT_NS - age);
                ts.tv_sec += ns / 1000000000, ts.tv_nsec = ns % 1000000000;
                pthread_cond_timedwait(&compile_cond, &compile_lock, &ts);
                continue;
            }
        }
        struct mgl_shader *list[BATCH];
        int n = 0;
        while (cq_head != cq_tail && n < BATCH) {
            struct mgl_shader *sh = cq[cq_head % cq_cap];
            if (sh->state != SH_QUEUED || sh->batch) {
                cq_head++;
                continue;
            }
            // urgent shaders (at the front) are batched among themselves, in smaller
            // batches: draws wait for them
            if (n && sh->urgent != list[0]->urgent) break;
            if (n && sh->urgent && n == URGENT_BATCH) break;
            cq_head++;
            sh->state = SH_COMPILING;
            list[n++] = sh;
        }
        if (!n) {
            pthread_cond_wait(&compile_cond, &compile_lock);
            continue;
        }
        compile_list(list, n);
    }
    return arg;
}

// Ready without asking for it (warm-up): resolves a loaded batch, never queues.
bool mgl_shader_poll(struct mgl_shader *sh) {
    if (__atomic_load_n(&sh->state, __ATOMIC_ACQUIRE) == SH_DONE) return !sh->failed && sh->lib;
    pthread_mutex_lock(&compile_lock);
    resolve_batch(sh);
    bool ok = sh->state == SH_DONE && !sh->failed && sh->lib;
    pthread_mutex_unlock(&compile_lock);
    return ok;
}

// A draw needs this shader. Not compiled yet: by default the draw is skipped and
// the shader compiled next in the background (objects appear a little later on
// the first run, frames keep going); DXH_METAL_WAIT=1 waits like OpenGL does.
bool mgl_shader_ready(struct mgl_shader *sh) {
    if (__atomic_load_n(&sh->state, __ATOMIC_ACQUIRE) == SH_DONE) return !sh->failed;
    static int wait = -1;
    if (wait < 0) wait = getenv("DXH_METAL_WAIT") ? atoi(getenv("DXH_METAL_WAIT")) : 0;
    pthread_mutex_lock(&compile_lock);
    if (sh->state == SH_TRANSLATING) {
        sh->urgent = true; // queued at the front once translated
        if (!wait && background_compilers > 0) {
            pthread_mutex_unlock(&compile_lock);
            return false;
        }
        while (sh->state == SH_TRANSLATING) pthread_cond_wait(&compile_cond, &compile_lock);
        if (sh->state == SH_DONE) {
            pthread_mutex_unlock(&compile_lock);
            return !sh->failed;
        }
    }
    resolve_batch(sh);
    if (!wait && background_compilers > 0) {
        if (sh->state == SH_QUEUED && !sh->urgent) {
            sh->urgent = true;
            struct mgl_batch *b = sh->batch;
            if (b && b->state == SH_QUEUED && !b->urgent) b->urgent = true, batch_queue_push(b, true);
            else if (!b) compile_queue_push(sh, true);
        }
        bool done = sh->state == SH_DONE;
        pthread_mutex_unlock(&compile_lock);
        return done && !sh->failed;
    }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (sh->batch && sh->batch->state == SH_QUEUED) load_batch(sh->batch);
    while (sh->batch && sh->batch->state == SH_COMPILING) pthread_cond_wait(&compile_cond, &compile_lock);
    resolve_batch(sh);
    if (sh->state == SH_QUEUED) {
        struct mgl_shader *one = sh;
        sh->state = SH_COMPILING;
        compile_list(&one, 1);
    }
    while (sh->state == SH_COMPILING) pthread_cond_wait(&compile_cond, &compile_lock);
    pthread_mutex_unlock(&compile_lock);
    double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
    if (ms > 20) LOGI("mgl: draw waited %.1f ms for shader %u", ms, sh->serial);
    return !sh->failed;
}

// The shader for a program text: translated once, then compiled in the
// background or loaded from the batch cache.
// Translation and queueing, on a background queue (the game hands over dozens
// of programs per frame while loading; translating them on its thread cost ~0.6 ms each).
static void translate(struct mgl_shader *sh, char *text) {
    char err[256];
    struct arb_info info;
    char *msl = arb2msl(text, (int)sh->len, &info, err, sizeof err);
    free(text);
    uint64_t mh = msl ? text_hash((const uint8_t *)msl, strlen(msl)) : 0;
    pthread_mutex_lock(&compile_lock);
    ensure_cache();
    sh->info = info;
    sh->msl = msl;
    sh->msl_hash = mh;
    if (!msl) {
        LOGE("mgl: shader %u: %s", sh->serial, err);
        sh->failed = true;
        __atomic_store_n(&sh->state, SH_DONE, __ATOMIC_RELEASE);
    } else {
        sh->state = SH_QUEUED;
        struct idx_ent *e = idx_find(sh->msl_hash);
        if (e && !e->b->failed && offline) {
            // precompiling: already in the cache
            free(sh->msl);
            sh->msl = NULL;
            __atomic_store_n(&sh->state, SH_DONE, __ATOMIC_RELEASE);
        } else if (e && !e->b->failed) {
            sh->batch = e->b;
            if (!e->b->state) e->b->state = SH_QUEUED, batch_queue_push(e->b, sh->urgent);
            resolve_batch(sh);
        } else {
            compile_queue_push(sh, sh->urgent);
        }
    }
    pthread_cond_broadcast(&compile_cond);
    pthread_mutex_unlock(&compile_lock);
}

struct mgl_shader *mgl_shader_lookup(uint64_t h, uint32_t len) {
    pthread_mutex_lock(&compile_lock);
    struct mgl_shader *sh = sh_table[h & (SH_BUCKETS - 1)];
    while (sh && (sh->hash != h || sh->len != len)) sh = sh->next;
    pthread_mutex_unlock(&compile_lock);
    return sh;
}

// The shader for a program text: translated once (in the background, or right
// here with sync), then compiled in the background or loaded from the batch
// cache. New texts are recorded for the warm-up of later runs and for
// dxhost --metal-precompile.
static struct mgl_shader *shader_get(const char *text, uint32_t len, bool sync) {
    uint64_t h = text_hash((const uint8_t *)text, len);
    pthread_mutex_lock(&compile_lock);
    struct mgl_shader *sh = sh_table[h & (SH_BUCKETS - 1)];
    while (sh && (sh->hash != h || sh->len != len)) sh = sh->next;
    if (sh) {
        pthread_mutex_unlock(&compile_lock);
        return sh;
    }
    sh = calloc(1, sizeof *sh);
    sh->hash = h, sh->len = len;
    sh->serial = ++shader_serial;
    sh->state = SH_TRANSLATING;
    sh->next = sh_table[h & (SH_BUCKETS - 1)];
    sh_table[h & (SH_BUCKETS - 1)] = sh;
    ensure_cache();
    bool record = cache_on && known_add(h);
    pthread_mutex_unlock(&compile_lock);
    if (record) {
        char head[64];
        int hn = snprintf(head, sizeof head, "P %016llx %u\n", (unsigned long long)h, len);
        char *rec = malloc(hn + len + 1);
        memcpy(rec, head, hn), memcpy(rec + hn, text, len), rec[hn + len] = '\n';
        mgl_cache_append("programs", NULL, 0, rec, hn + len + 1);
        free(rec);
    }
    static const char *dump = (const char *)-1;
    if (dump == (const char *)-1) dump = getenv("DXH_METAL_DUMP"); // directory for program texts
    if (dump) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%05u.txt", dump, sh->serial);
        FILE *f = fopen(path, "w");
        if (f) fwrite(text, 1, len, f), fclose(f);
    }
    char *copy = malloc(len + 1);
    memcpy(copy, text, len);
    copy[len] = 0;
    if (sync) {
        translate(sh, copy);
        return sh;
    }
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("mgl translate", dispatch_queue_attr_make_with_qos_class(
                                                       DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0));
    });
    dispatch_async(q, ^{
        translate(sh, copy);
    });
    return sh;
}

struct mgl_shader *mgl_shader_for(const char *text, uint32_t len) { return shader_get(text, len, false); }

// --- warm-up and precompiling ------------------------------------------------------------------
// Background thread at startup: every recorded program is translated and its
// cached batch loaded (or compiled), so areas seen in earlier runs draw at once;
// then the recorded pipelines are queued for the render thread.
static void *warm_thread(void *arg) {
    pthread_setname_np("mgl warm-up");
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NSMutableArray<NSData *> *texts = [NSMutableArray new];
    programs_read(^(const char *t, uint32_t len) {
      [texts addObject:[NSData dataWithBytes:t length:len]];
    });
    int n = (int)texts.count;
    dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(size_t i) {
      @autoreleasepool {
          shader_get(texts[i].bytes, (uint32_t)texts[i].length, true);
      }
    });
    LOGI("mgl: warm-up: %d recorded programs queued in %.0f ms", n, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6);
    mgl_pipelines_warm_load();
    return arg;
}

static int run_tool(NSArray<NSString *> *args) {
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/xcrun"];
    t.arguments = args;
    t.standardOutput = t.standardError = [NSFileHandle fileHandleWithNullDevice];
    if (![t launchAndReturnError:nil]) return -1;
    [t waitUntilExit];
    return t.terminationStatus;
}

// <batch>.metallib for every cached batch source that has none, with the
// offline Metal compiler (Xcode / xcodebuild -downloadComponent MetalToolchain).
static void build_metallibs(void) {
    if (run_tool(@[ @"-sdk", @"macosx", @"-f", @"metal" ])) {
        printf("metal-precompile: no offline Metal compiler (xcrun metal); later runs rely on Metal's own shader cache\n");
        return;
    }
    NSMutableArray<NSString *> *todo = [NSMutableArray new];
    NSString *dir = @(cache_dir);
    for (NSString *f in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil]) {
        if (![f hasSuffix:@".metal"]) continue;
        NSString *lib = [[dir stringByAppendingPathComponent:f.stringByDeletingPathExtension] stringByAppendingPathExtension:@"metallib"];
        if (![[NSFileManager defaultManager] fileExistsAtPath:lib]) [todo addObject:f.stringByDeletingPathExtension];
    }
    if (!todo.count) return;
    __block _Atomic int done = 0, failed = 0;
    int n = (int)todo.count;
    printf("metal-precompile: building %d metallibs\n", n);
    dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
      @autoreleasepool {
          NSString *base = [dir stringByAppendingPathComponent:todo[i]];
          NSString *src = [base stringByAppendingPathExtension:@"metal"], *air = [base stringByAppendingPathExtension:@"air"];
          NSString *tmp = [base stringByAppendingFormat:@".%d.tmp", (int)getpid()];
          bool ok = !run_tool(@[ @"-sdk", @"macosx", @"metal", @"-w", @"-fno-fast-math", @"-c", src, @"-o", air ]) &&
                    !run_tool(@[ @"-sdk", @"macosx", @"metallib", air, @"-o", tmp ]) &&
                    !rename(tmp.UTF8String, [base stringByAppendingPathExtension:@"metallib"].UTF8String);
          unlink(air.UTF8String), unlink(tmp.UTF8String);
          if (!ok) atomic_fetch_add(&failed, 1);
          int d = atomic_fetch_add(&done, 1) + 1;
          if (d % 16 == 0 || d == n) {
              printf("\r  %d/%d metallibs (%d failed)", d, n, (int)failed);
              fflush(stdout);
          }
      }
    });
    printf("\n");
}

int mgl_precompile_main(int argc, char **argv) {
    @autoreleasepool {
        offline = true;
        mgl_init();
        pthread_mutex_lock(&compile_lock);
        ensure_cache();
        pthread_mutex_unlock(&compile_lock);
        if (!cache_on) {
            fprintf(stderr, "metal-precompile: the shader cache is off (DXH_METAL_CACHE=0)\n");
            return 1;
        }
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        // recorded programs, then dumps (DXH_METAL_DUMP / DXH_GLPROG_STATS directories);
        // texts from dumps are recorded as well, for the warm-up of the next game run
        NSMutableArray<NSData *> *texts = [NSMutableArray new];
        int recorded = programs_read(^(const char *t, uint32_t len) {
          [texts addObject:[NSData dataWithBytes:t length:len]];
        });
        for (int i = 0; i < argc; i++) {
            NSArray<NSString *> *files = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:@(argv[i]) error:nil];
            if (!files) fprintf(stderr, "metal-precompile: cannot read %s\n", argv[i]);
            for (NSString *f in files) {
                if (![f hasSuffix:@".txt"]) continue;
                NSData *d = [NSData dataWithContentsOfFile:[@(argv[i]) stringByAppendingPathComponent:f]];
                if (d.length > 10 && !memcmp(d.bytes, "!!ARB", 5)) [texts addObject:d];
            }
        }
        int n = (int)texts.count;
        struct mgl_shader **list = calloc(n ? n : 1, sizeof *list);
        // translate on all cores; the compile threads pick the shaders up as batches
        dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
          @autoreleasepool {
              list[i] = shader_get(texts[i].bytes, (uint32_t)texts[i].length, true);
          }
        });
        printf("metal-precompile: %d programs (%d recorded, %d from dumps), cache %s\n", n, recorded, n - recorded,
               cache_dir);
        for (int last = -1;;) {
            int done = 0, failed = 0;
            pthread_mutex_lock(&compile_lock);
            for (int i = 0; i < n; i++)
                if (list[i]->state == SH_DONE) done++, failed += list[i]->failed;
            pthread_mutex_unlock(&compile_lock);
            if (done != last) {
                printf("\r  %d/%d ready (%d failed), %llu compiled in %llu libraries", done, n, failed,
                       (unsigned long long)mgl_compile_shaders, (unsigned long long)mgl_compile_libs);
                fflush(stdout);
                last = done;
            }
            if (done == n) break;
            usleep(250000);
        }
        dispatch_sync(writer_queue(), ^{}); // the cache files are complete
        printf("\n");
        build_metallibs();
        printf("metal-precompile: done in %.1f s\n", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9);
    }
    return 0;
}
