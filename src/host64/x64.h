// x86_64 guest support (Mankind Divided): CPU core interface, loader, bridge.
//
// The guest shares the host's address space: guest pointers are host
// pointers. Guest code runs in dxcpu's x86_64 core; calls into the host leave
// the core (rip outside the loaded guest images) and are performed by the
// bridge with SysV -> AAPCS64 argument mapping. Host calls into guest code
// (callbacks, ObjC methods of guest classes) arrive either through libffi
// closures (known signatures) or by faulting on the non-executable guest text.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// --- CPU core (Rust, src/cpu/src/x64) ---------------------------------------------------------

struct x87 {
    double st[8];
    uint32_t top, empty;
    uint16_t cw, sw;
};

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

struct x64_state {
    uint64_t gpr[16];
    uint64_t rip;
    uint32_t flags, mxcsr;
    uint8_t xmm[16][16];
    uint64_t fs_base, gs_base;
    uint32_t exit_reason, pad;
    uint64_t fault_addr, fault_rip;
    uint64_t icount;
    uint64_t mm[8];
    struct x87 x87;
} __attribute__((aligned(16)));

enum { X64_STOP = 0, X64_STUB = 1, X64_FAULT = 2, X64_UNIMPL = 3, X64_HALT = 4 };

struct x64_engine;
struct x64_engine *dxcpu64_engine_new(void);
void dxcpu64_engine_free(struct x64_engine *);
uint32_t dxcpu64_run(struct x64_engine *, struct x64_state *, uint64_t stop);
void dxcpu64_flush(struct x64_engine *);
void dxcpu64_add_code(uint64_t lo, uint64_t hi);
bool dxcpu64_is_code(uint64_t addr);
void dxcpu64_host_direct(uint64_t target);
void dxcpu64_set_tlv_thunk(uint64_t addr);
void dxcpu64_set_objc(uint64_t special, uint64_t host);
void dxcpu64_objc_fast(uint64_t cls, uint64_t sel);
size_t dxcpu64_state_size(void);
uint32_t dxcpu64_disasm(uint64_t addr, char *buf, size_t len);
void dxcpu64_set_watch(uint64_t a);
uint64_t dxcpu64_watch2(void);

// --- loader (loader.c) -----------------------------------------------------------------------

struct img64 {
    char *path;
    char *install_name;
    uint8_t *file;
    size_t file_size;
    uint32_t filetype, flags;
    uint64_t base;  // mach header in memory
    int64_t slide;
    uint64_t lo, hi;
    uint64_t text_lo, text_hi;
    struct {
        char name[17];
        uint64_t addr, vmsize, fileoff, filesize;
    } segs[16];
    int nsegs;
    char **dylibs;  // ordinal - 1
    bool *dylib_weak;
    int ndylibs;
    const uint8_t *exports;
    uint32_t exports_size;
    const struct dyld_info_command *dyld_info;
    const struct nlist_64 *syms; // classic linking (no dyld info): symbol table
    uint32_t nsyms;
    const char *strtab;
    const struct dysymtab_command *dysym;
    uint64_t entry;       // LC_MAIN address, 0 for dylibs
    char **reexports;     // LC_REEXPORT_DYLIB install names
    int nreexports;
    bool system;          // stands in for a system library (libc++, libunwind)
    bool initialized;
    void *tlv_key;        // thread-local variables (bridge)
};

extern struct img64 *g_imgs[64];
extern int g_nimgs;

struct img64 *img_load(const char *path); // map + register; no binding
void img_link(struct img64 *img);         // rebase + bind (all imports eager)
void img_weak_bind_all(void);
uint64_t img_export(const struct img64 *img, const char *name);
struct img64 *img_by_addr(uint64_t a);
struct img64 *img_by_name(const char *install_name);
bool img_section(const struct img64 *img, const char *seg, const char *sect, uint64_t *addr, uint64_t *size);
const char *img_describe(uint64_t a, char *buf, size_t len);
// Find (and load + link) a guest library by install name; NULL if it is a host library.
struct img64 *img_open_guest(const char *install_name);
void img_run_initializers(struct img64 *img);
extern char g_exe_path[1024];
extern char g_app_dir[1024]; // .app/Contents

// --- bridge (bridge.c) ------------------------------------------------------------------------

struct gctx; // per-thread guest context
struct x64_state *bridge_state(void);
// Resolve an import of a guest image: guest export, bridge override or host symbol.
uint64_t bridge_resolve(const char *name, const char *from_lib, bool weak);
// Run guest code at `fn` with SysV integer arguments; returns rax.
uint64_t guest_call(uint64_t fn, int nargs, const uint64_t *args);
// General guest invocation: registers in, stack image (copied above the return
// address), results out.
struct gcall {
    uint64_t gpr[6];
    uint8_t xmm[8][16];
    const void *stack;
    size_t stack_len; // bytes, multiple of 8
    uint64_t rax, rdx;
    uint8_t xmm0[16], xmm1[16];
    double st0;
};
void guest_invoke(uint64_t fn, struct gcall *c);
uint64_t bridge_special_addr(const char *name);
// Run the current thread's guest state until it returns to the sentinel.
void guest_run(struct x64_state *st);
void bridge_init(void);
void bridge_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
bool is_guest_code(uint64_t a);

// Special (non-generic) host call handlers: run with the guest state at the
// call (return address at [rsp]); they set return registers. The bridge pops
// the return address afterwards.
typedef void (*special_fn)(struct x64_state *st);
void bridge_special(const char *name, special_fn f);

// Generic AAPCS64 call (asm.S).
struct hostcall {
    uint64_t x[8];
    uint64_t x8;
    uint64_t nstack;
    uint8_t q[8][16];
    uint64_t stack[64];
    uint64_t rx[2];
    uint8_t rq[4][16];
};
void dx64_call_host(void *fn, struct hostcall *hc);

// --- signatures (sig.c): ObjC type encodings, SysV <-> AAPCS64 via libffi --------------------

struct sig;
struct sig *sig_parse(const char *enc); // ObjC method type encoding (or C, same syntax)
bool sig_is_simple(const struct sig *s);  // only scalars: generic register mapping is exact
// Call host fn with arguments taken from the guest state (SysV), set guest return registers.
// A MEMORY-class return takes the hidden pointer from rdi (x86_64 _stret convention).
void sig_call_host(const struct sig *s, void *fn, struct x64_state *st);
// libffi closure that enters guest code `fn` with signature s; returns the host IMP.
void *sig_make_closure(const struct sig *s, uint64_t fn);
const char *sig_c_signature(const char *name); // known C function signatures (table)

// --- variadics (fmt.c) -----------------------------------------------------------------------

// Cursor over SysV arguments (registers + stack, or a guest va_list).
struct sysv_args {
    struct x64_state *st;
    int gp, fp;          // next register index
    uint64_t stack;      // next stack slot address
    uint64_t va;         // guest va_list pointer (0 = registers mode)
};
void sysv_args_init(struct sysv_args *a, struct x64_state *st, int used_gp, int used_fp);
void sysv_args_va(struct sysv_args *a, uint64_t va_list);
uint64_t sysv_next_int(struct sysv_args *a);
double sysv_next_double(struct sysv_args *a);
long double sysv_next_ldouble(struct sysv_args *a);
// Build an arm64 Darwin va_list (8-byte slots) for a printf/scanf/NSString format.
// kind: 'p' printf, 's' scanf. Returns slot count.
int fmt_build_va(const char *fmt, int kind, struct sysv_args *a, uint64_t *slots, int max);
int fmt_build_va_cf(void *cfstr_fmt, struct sysv_args *a, uint64_t *slots, int max);
void fmt_install(void);

// --- ObjC (objc.c) ---------------------------------------------------------------------------

void objc_register_image(struct img64 *img);
void objc_call_loads(struct img64 *img);
void objc_install(void);
const char *guest_imp_encoding(uint64_t imp);
uint64_t objc_closure_target(uint64_t host);
uint64_t host_thunk(uint64_t guest_fn);
uint64_t thunk_target(uint64_t host);
void bridge_generic_call(void *fn, struct x64_state *st);
extern char g_guest_libdir[1024];

// --- Steam (steam.c): steamclient.dylib proxy, offline mode --------------------------------

void steam64_install(void);
bool steam64_dlopen(const char *path, void **handle); // true: steamclient.dylib, *handle set
bool steam64_dlsym(void *handle, const char *sym, uint64_t *out);
bool steam64_dlclose(void *handle);

// --- logging --------------------------------------------------------------------------------

extern int g_trace; // DX64_TRACE: 1 = host calls, 2 = + callbacks
extern int g_prof; // DX64_PROF=<seconds>
void prof_count(const char *name);
void prof_init(void);
void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
