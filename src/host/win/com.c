// COM objects implemented by the host: vtables of thunks in guest memory.
#include "com.h"

#include "../gmem.h"

#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// One per vtable slot. The thunk's registered name is the first member, so the
// dispatcher finds its slot again through thunk_name(id).
struct com_slot {
    char name[96];
    const struct com_method *m;
    struct com_iface *iface;
    _Atomic uint64_t calls;
};

bool com_log_first;
static struct com_slot *slots[4096];
static int nslots;

void com_log_counts(void) {
    char line[4096];
    struct com_iface *cur = NULL;
    int n = 0;
    for (int i = 0; i <= nslots; i++) {
        struct com_slot *s = i < nslots ? slots[i] : NULL;
        if ((!s || s->iface != cur || n > 3900) && n) {
            LOGI("com: calls %s: %s", cur->name, line);
            n = 0;
        }
        if (!s) break;
        cur = s->iface;
        if (s->calls) n += snprintf(line + n, sizeof line - (size_t)n, "%s %llu, ", s->m->name, (unsigned long long)s->calls);
    }
}

static void com_dispatch(struct guest_regs *r) {
    struct com_slot *s = (struct com_slot *)(uintptr_t)thunk_name(r->thunk_id);
    r->pop = 4 * (uint32_t)s->m->nargs;
    bool first = !s->calls++;
    if (first || (!s->m->fn && s->m->ret == COM_FATAL)) {
        char args[160] = "";
        int n = 0;
        for (int i = 1; i < s->m->nargs && n < (int)sizeof args - 12; i++)
            n += snprintf(args + n, sizeof args - (size_t)n, "%s%#x", i > 1 ? ", " : "", ARG(i));
        if (!s->m->fn && s->m->ret == COM_FATAL)
            fatal("guest called unimplemented COM method %s(%s) (return address %#x)", s->name, args, gread32(r->esp));
        if (com_log_first && s->m->nargs > 0 && strcmp(s->m->name, "AddRef") && strcmp(s->m->name, "Release"))
            LOGI("com: first %s(%s)%s", s->name, args, s->m->fn ? "" : " (stub)");
    }
    if (s->m->fn) {
        s->m->fn(r);
        return;
    }
    RET(s->m->ret);
}

gaddr_t com_new(struct com_iface *iface, void *state) {
    if (!iface->vtable) {
        const char *e = getenv("DXH_COM_LOG");
        if (e && atoi(e) > 0) com_log_first = true;
        gaddr_t vt = gheap_calloc((uint32_t)iface->count, 4);
        for (int i = 0; i < iface->count; i++) {
            struct com_slot *s = calloc(1, sizeof *s);
            snprintf(s->name, sizeof s->name, "%s::%s", iface->name, iface->methods[i].name);
            s->m = &iface->methods[i];
            s->iface = iface;
            if (nslots < 4096) slots[nslots++] = s;
            gwrite32(vt + 4 * (uint32_t)i, thunk_register_dynamic(s->name, com_dispatch));
        }
        iface->vtable = vt;
    }
    gaddr_t obj = gheap_calloc(1, 16);
    gwrite32(obj, iface->vtable);
    gwrite32(obj + 4, 1);
    uint64_t p = (uint64_t)(uintptr_t)state;
    gwrite32(obj + 8, (uint32_t)p);
    gwrite32(obj + 12, (uint32_t)(p >> 32));
    return obj;
}

void *com_state(gaddr_t obj) {
    return (void *)(uintptr_t)((uint64_t)gread32(obj + 8) | (uint64_t)gread32(obj + 12) << 32);
}

// QueryInterface(this, riid, out): every interface asked for is this object.
void com_query_interface(struct guest_regs *r) {
    gaddr_t iid = ARG(1);
    LOGI("com: QueryInterface {%08x-%04x-%04x} on %#x", gread32(iid), gread16(iid + 4), gread16(iid + 6), ARG(0));
    gwrite32(ARG(0) + 4, gread32(ARG(0) + 4) + 1);
    gwrite32(ARG(2), ARG(0));
    RET(S_OK);
}

void com_add_ref(struct guest_regs *r) {
    uint32_t n = gread32(ARG(0) + 4) + 1;
    gwrite32(ARG(0) + 4, n);
    RET(n);
}

void com_release(struct guest_regs *r) {
    uint32_t n = gread32(ARG(0) + 4) - 1;
    gwrite32(ARG(0) + 4, n);
    if (!n) gheap_free(ARG(0));
    RET(n);
}
