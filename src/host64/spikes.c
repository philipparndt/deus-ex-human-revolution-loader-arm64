// DX64_SPIKES=<file>: frame spike recorder. A sampler thread reads the PC (and
// the first unsymbolized return address on the frame-pointer chain, i.e. the
// translated guest code that led there) of the busy game threads every
// millisecond. When a frame (DX64_PROF frame marker) takes longer than
// DX64_SPIKE_MS (default 60), the samples of that frame are appended to <file>:
//   spike <start_ms> <dur_ms>
//   <thread> <pc-or-symbol> <jit caller or ->  <count>
// JIT addresses are mapped to guest code offline (DX64_JITDUMP).
#include "x64.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RING 4096
#define MAXT 160
struct samp {
    uint64_t t;
    uint16_t th;
    uint64_t pc, caller, g[3]; // g: guest return addresses further up (rbp chain)
};
static struct samp ring[RING];
static unsigned ring_n;
static _Atomic uint64_t spike_lo, spike_hi; // pending window, set by the frame marker
static uint64_t g_spike_ns;
static FILE *g_out;
static char tnames[MAXT][64];
static thread_act_t tports[MAXT];
static int nthr;

static bool safe_read(uint64_t addr, uint64_t *out) {
    vm_size_t got = 0;
    return addr && !(addr & 7) &&
           vm_read_overwrite(mach_task_self(), addr, 8, (vm_address_t)out, &got) == KERN_SUCCESS && got == 8;
}

static bool is_host_code(uint64_t pc) {
    Dl_info di;
    return dladdr((void *)pc, &di) && di.dli_fname;
}

void spikes_frame(uint64_t start, uint64_t end) {
    if (g_out && end - start > g_spike_ns) {
        atomic_store(&spike_lo, start);
        atomic_store(&spike_hi, end);
    }
}

static void refresh_threads(void) {
    thread_act_array_t list;
    mach_msg_type_number_t n;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS)
        return;
    for (int i = 0; i < nthr; i++)
        mach_port_deallocate(mach_task_self(), tports[i]);
    nthr = 0;
    thread_act_t self = mach_thread_self();
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        thread_extended_info_data_t ei;
        mach_msg_type_number_t c = THREAD_EXTENDED_INFO_COUNT;
        bool keep = false;
        if (list[i] != self && thread_info(list[i], THREAD_EXTENDED_INFO, (thread_info_t)&ei, &c) == KERN_SUCCESS) {
            // the game threads that matter for frame time
            const char *nm = ei.pth_name;
            keep = !strstr(nm, "dx64-spikes");
            if (keep && nthr < MAXT) {
                thread_identifier_info_data_t id;
                mach_msg_type_number_t ic = THREAD_IDENTIFIER_INFO_COUNT;
                uint64_t tid = thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &ic) == KERN_SUCCESS
                                   ? id.thread_id
                                   : 0;
                snprintf(tnames[nthr], sizeof tnames[0], "%s#%llu", nm[0] ? nm : "t", (unsigned long long)tid);
                tports[nthr++] = list[i];
                continue;
            }
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
}

static void dump(uint64_t lo, uint64_t hi) {
    // aggregate (thread, pc-symbol, caller) for samples in [lo, hi]
    struct agg {
        int th;
        char what[96];
        uint64_t caller, g[3];
        int n;
    };
    static struct agg a[2048];
    int na = 0;
    for (unsigned i = 0; i < RING; i++) {
        struct samp *s = &ring[i];
        if (s->t < lo || s->t > hi)
            continue;
        char what[96];
        Dl_info di;
        if (dladdr((void *)s->pc, &di) && di.dli_fname) {
            const char *f = strrchr(di.dli_fname, '/');
            snprintf(what, sizeof what, "%s(%s)", di.dli_sname ? di.dli_sname : "?", f ? f + 1 : di.dli_fname);
        } else
            snprintf(what, sizeof what, "jit:%llx", (unsigned long long)s->pc);
        uint64_t caller = s->caller;
        int k;
        for (k = 0; k < na; k++)
            if (a[k].th == s->th && a[k].caller == caller && !memcmp(a[k].g, s->g, sizeof s->g) && !strcmp(a[k].what, what))
                break;
        if (k == na) {
            if (na == 2048)
                continue;
            a[na].th = s->th;
            strcpy(a[na].what, what);
            a[na].caller = caller;
            memcpy(a[na].g, s->g, sizeof s->g);
            a[na].n = 0;
            na++;
        }
        a[k].n++;
    }
    fprintf(g_out, "spike %llu %.1f\n", (unsigned long long)(lo / 1000000), (hi - lo) / 1e6);
    for (int k = 0; k < na; k++)
        if (a[k].n >= 1)
            fprintf(g_out, "  %s %s %llx,%llx,%llx,%llx %d\n", tnames[a[k].th], a[k].what, (unsigned long long)a[k].caller,
                    (unsigned long long)a[k].g[0], (unsigned long long)a[k].g[1], (unsigned long long)a[k].g[2], a[k].n);
    fflush(g_out);
}

static void *sampler(void *arg) {
    (void)arg;
    pthread_setname_np("dx64-spikes");
    for (unsigned tick = 0;; tick++) {
        if (tick % 2000 == 0)
            refresh_threads();
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (int i = 0; i < nthr; i++) {
            arm_thread_state64_t ts;
            mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
            // only running threads (and the game's main threads, to see what they wait for)
            thread_basic_info_data_t bi;
            mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
            bool key = strstr(tnames[i], "WinMain") || strstr(tnames[i], "Swap");
            if (!key && (thread_info(tports[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) != KERN_SUCCESS ||
                         bi.run_state != TH_STATE_RUNNING))
                continue;
            if (thread_suspend(tports[i]) != KERN_SUCCESS)
                continue;
            kern_return_t kr = thread_get_state(tports[i], ARM_THREAD_STATE64, (thread_state_t)&ts, &c);
            // while suspended: raw reads only (no dladdr / malloc: the thread may hold their locks)
            uint64_t pc = 0, caller = 0, gret = 0, lr = 0, rets[24], gch[3] = {0, 0, 0};
            int nrets = 0;
            if (kr == KERN_SUCCESS) {
                pc = arm_thread_state64_get_pc(ts);
                lr = arm_thread_state64_get_lr(ts);
                uint64_t rsp, rbp;
                if (safe_read(ts.__x[28] + 4 * 8, &rsp))
                    safe_read(rsp, &gret);
                if (safe_read(ts.__x[28] + 5 * 8, &rbp))
                    for (int k = 0; k < 3 && rbp && !(rbp & 7); k++) {
                        uint64_t nb;
                        if (!safe_read(rbp + 8, &gch[k]) || !safe_read(rbp, &nb) || nb <= rbp)
                            break;
                        rbp = nb;
                    }
                uint64_t fp = arm_thread_state64_get_fp(ts);
                while (nrets < 24 && fp && !(fp & 7)) {
                    uint64_t r2, nfp;
                    if (!safe_read(fp + 8, &r2) || !safe_read(fp, &nfp))
                        break;
                    rets[nrets++] = r2;
                    if (nfp <= fp)
                        break;
                    fp = nfp;
                }
            }
            thread_resume(tports[i]);
            if (pc && is_host_code(pc)) {
                if (gret && is_guest_code(gret))
                    caller = gret | (1ull << 63); // host call from translated code: guest return address
                else if (lr && !is_host_code(lr))
                    caller = lr;
                for (int d = 0; !caller && d < nrets; d++)
                    if (rets[d] && !is_host_code(rets[d]))
                        caller = rets[d];
            }
            if (!pc)
                continue;
            struct samp *s = &ring[ring_n++ % RING];
            s->t = now;
            s->th = i;
            s->pc = pc;
            s->caller = caller;
            for (int k = 0; k < 3; k++)
                s->g[k] = (caller >> 63) && is_guest_code(gch[k]) ? gch[k] : 0;
        }
        uint64_t hi = atomic_load(&spike_hi);
        if (hi && now > hi + 2000000) {
            uint64_t lo = atomic_exchange(&spike_lo, 0);
            atomic_store(&spike_hi, 0);
            dump(lo, hi);
            extern void waittrace_dump(FILE *, uint64_t, uint64_t);
            waittrace_dump(g_out, lo, hi);
            fflush(g_out);
        }
        usleep(1000);
    }
    return NULL;
}

void spikes_init(void) {
    const char *p = getenv("DX64_SPIKES");
    if (!p)
        return;
    g_out = fopen(p, "w");
    if (!g_out)
        return;
    g_spike_ns = (uint64_t)(getenv("DX64_SPIKE_MS") ? atof(getenv("DX64_SPIKE_MS")) : 60) * 1000000ull;
    pthread_t t;
    pthread_create(&t, NULL, sampler, NULL);
}
