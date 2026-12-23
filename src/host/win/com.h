// COM objects implemented by the host (DirectX interfaces).
//
// An interface is a table of methods in vtable order. Each method is a host
// function (stdcall, `this` is ARG(0)); a method without one logs its name and
// returns `ret`, or ends the run when `ret` is COM_FATAL. Objects live in guest
// memory: [vtable][refcount][host state pointer (8 bytes)].
#pragma once
#include "win.h"

#define COM_FATAL 0xdeadc0deu
#define S_OK 0u
#define E_NOTIMPL 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_FAIL 0x80004005u

struct com_method {
    const char *name;
    int nargs;   // including this
    thunk_fn fn; // NULL: log and return ret
    uint32_t ret;
};

struct com_iface {
    const char *name;
    const struct com_method *methods;
    int count;
    gaddr_t vtable; // built on first use
};

#define COM_IFACE(var, methods_) struct com_iface var = {#var, methods_, sizeof methods_ / sizeof *methods_, 0}

// DXH_COM_LOG=1: log the first call of every method (with its arguments).
extern bool com_log_first;
// Log how often each method was called so far.
void com_log_counts(void);
// New object with reference count 1; state is kept as a host pointer.
gaddr_t com_new(struct com_iface *iface, void *state);
void *com_state(gaddr_t obj);
// Usual IUnknown methods for objects made by com_new (Release frees the guest
// object at 0; the host state is not freed).
void com_query_interface(struct guest_regs *r);
void com_add_ref(struct guest_regs *r);
void com_release(struct guest_regs *r);
#define COM_UNKNOWN                                                                                \
    {"QueryInterface", 3, com_query_interface, 0}, {"AddRef", 1, com_add_ref, 0},                  \
    {"Release", 1, com_release, 0}
