// Hang dump: `touch ~/Library/Logs/dxhost64-hang.req` writes, for every thread, where it
// is in guest code to ~/Library/Logs/dxhost64-hang.txt (several samples, 0.2 s apart):
// the host pc (or the translated block's guest rip), guest rsp/rbp and the rbp chain of
// guest return addresses, described as image+offset. Works without a debugger
// (dxhost64 is not signed for lldb attach).
#include "x64.h"

#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>

extern uint64_t dx64_jit_lookup(uint64_t pc);

static bool rd(uint64_t a, uint64_t *out) {
    vm_size_t got = 0;
    return a && !(a & 7) && vm_read_overwrite(mach_task_self(), a, 8, (vm_address_t)out, &got) == KERN_SUCCESS &&
           got == 8;
}

static void dump_threads(FILE *f, int round) {
    thread_act_array_t list;
    mach_msg_type_number_t n;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS)
        return;
    thread_act_t self = mach_thread_self();
    fprintf(f, "--- sample %d\n", round);
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        if (list[i] == self)
            goto next;
        thread_extended_info_data_t ei;
        mach_msg_type_number_t c = THREAD_EXTENDED_INFO_COUNT;
        char name[64] = "t";
        if (thread_info(list[i], THREAD_EXTENDED_INFO, (thread_info_t)&ei, &c) == KERN_SUCCESS && ei.pth_name[0])
            snprintf(name, sizeof name, "%s", ei.pth_name);
        arm_thread_state64_t ts;
        mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
        if (thread_suspend(list[i]) != KERN_SUCCESS)
            goto next;
        kern_return_t kr = thread_get_state(list[i], ARM_THREAD_STATE64, (thread_state_t)&ts, &sc);
        // while suspended: raw reads only (no dladdr / malloc: the thread may hold their locks)
        uint64_t pc = 0, jrsp = 0, jrbp = 0, srsp = 0, srbp = 0;
        if (kr == KERN_SUCCESS) {
            pc = arm_thread_state64_get_pc(ts);
            jrsp = ts.__x[13]; // jit.rs GREG: guest rsp/rbp live in x13/x14 in translated code
            jrbp = ts.__x[14];
            rd(ts.__x[28] + 4 * 8, &srsp); // otherwise in the guest state (x28)
            rd(ts.__x[28] + 5 * 8, &srbp);
        }
        thread_resume(list[i]);
        Dl_info di;
        bool in_jit = pc && !(dladdr((void *)pc, &di) && di.dli_fname);
        uint64_t rsp = in_jit ? jrsp : srsp, rbp = in_jit ? jrbp : srbp, chain[10] = {0}, top[4] = {0};
        int nc = 0;
        for (int k = 0; k < 4; k++)
            rd(rsp + 8 * k, &top[k]);
        while (nc < 10 && rbp) {
            uint64_t nb;
            if (!rd(rbp + 8, &chain[nc]) || !rd(rbp, &nb))
                break;
            nc++;
            if (nb <= rbp)
                break;
            rbp = nb;
        }
        char b[128];
        if (in_jit) {
            uint64_t g = dx64_jit_lookup(pc);
            fprintf(f, "%-28s jit %llx block %s\n", name, (unsigned long long)pc, g ? img_describe(g, b, sizeof b) : "?");
        } else {
            fprintf(f, "%-28s host %s\n", name, pc && di.dli_sname ? di.dli_sname : "?");
        }
        fprintf(f, "    [rsp]:");
        for (int k = 0; k < 4; k++)
            if (is_guest_code(top[k]))
                fprintf(f, " %s", img_describe(top[k], b, sizeof b));
        fprintf(f, "\n    rbp chain:");
        for (int k = 0; k < nc; k++)
            fprintf(f, " %s", is_guest_code(chain[k]) ? img_describe(chain[k], b, sizeof b) : "-");
        fprintf(f, "\n");
    next:
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
}

static void *watch(void *arg) {
    (void)arg;
    pthread_setname_np("dx64-hangdump");
    char req[1024], out[1024];
    const char *home = getenv("HOME");
    snprintf(req, sizeof req, "%s/Library/Logs/dxhost64-hang.req", home ? home : "/tmp");
    snprintf(out, sizeof out, "%s/Library/Logs/dxhost64-hang.txt", home ? home : "/tmp");
    for (;;) {
        sleep(1);
        if (access(req, F_OK))
            continue;
        unlink(req);
        FILE *f = fopen(out, "w");
        if (!f)
            continue;
        for (int r = 0; r < 5; r++) {
            dump_threads(f, r);
            fflush(f);
            usleep(200000);
        }
        fclose(f);
        dlog("hangdump: written to %s\n", out);
    }
    return NULL;
}

void hangdump_init(void) {
    pthread_t t;
    pthread_create(&t, NULL, watch, NULL);
    pthread_detach(t);
}
