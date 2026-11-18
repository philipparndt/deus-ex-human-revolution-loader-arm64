// C interface of the Rust dxcpu engine (src/cpu).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct dxcpu_engine dxcpu_engine;
typedef struct dxcpu_state dxcpu_state;

enum { DXCPU_STOP = 0, DXCPU_STUB = 1, DXCPU_FAULT = 2, DXCPU_UNIMPLEMENTED = 3, DXCPU_HALT = 4 };
enum { DXR_EAX, DXR_ECX, DXR_EDX, DXR_EBX, DXR_ESP, DXR_EBP, DXR_ESI, DXR_EDI, DXR_EIP, DXR_EFLAGS, DXR_FAULT_EIP,
       DXR_FAULT_ADDR, DXR_FS_BASE, DXR_GS_BASE };

void dxcpu_set_guest_base(uint8_t *base);
dxcpu_engine *dxcpu_engine_new(uint32_t stub_lo, uint32_t stub_hi);
void dxcpu_engine_flush(dxcpu_engine *e);
void dxcpu_translate_stats(uint64_t *ns, uint64_t *blocks); // JIT translation time / blocks, cumulative
void dxcpu_block_map_on(void);             // record host -> guest block addresses from now on
uint32_t dxcpu_host_to_guest(uintptr_t pc); // guest eip of the block at host pc, 0 if none
uint32_t dxcpu_host_to_guest_insn(uintptr_t pc, uint32_t *insn); // same, and the guest instruction
// Warm start: blocks translated in the code ranges (n pairs lo, hi) are recorded per
// thread name in a cache file in dir and translated ahead when a thread of that name
// starts again.
uint32_t dxcpu_warm_init(const char *dir, const uint32_t *ranges, uint32_t n); // returns recorded blocks
void dxcpu_engine_warm(dxcpu_engine *e, const char *name);
bool dxcpu_warm_save(void);
dxcpu_state *dxcpu_state_new(void);
uint32_t dxcpu_run(dxcpu_engine *e, dxcpu_state *s, uint32_t stop);
uint32_t dxcpu_get_reg(const dxcpu_state *s, uint32_t idx);
void dxcpu_set_reg(dxcpu_state *s, uint32_t idx, uint32_t v);
// The state starts with gpr[8], eip, eflags (CpuState is repr(C)); hot paths
// read and write them directly (checked against dxcpu_get_reg at startup).
static inline uint32_t *dxcpu_regs(dxcpu_state *s) { return (uint32_t *)s; }
// Handler for host calls inside dxcpu_run (no exit per call): called with the
// state synced, eip = the stub address and the engine's user value; returns
// nonzero after performing the call (registers updated, eip = return address),
// 0 to make dxcpu_run return DXCPU_STUB. NULL removes it.
void dxcpu_set_stub_handler(uint32_t (*fn)(dxcpu_state *s, uint32_t eip, uintptr_t user));
void dxcpu_engine_set_user(dxcpu_engine *e, uintptr_t user);
void dxcpu_x87_push(dxcpu_state *s, double v);
double dxcpu_x87_pop(dxcpu_state *s);
uint64_t dxcpu_icount(const dxcpu_state *s);
uint32_t dxcpu_disasm(uint32_t addr, char *buf, uint32_t len);
void dxcpu_print_stats(void);
void dxcpu_set_ret_flags_live(bool on);
void dxcpu_add_fresh_range(uint32_t lo, uint32_t hi); // self-modifying code: always decoded afresh // flags at ret may be read by the caller (hand-written code)
bool dxcpu_code_changed(uint32_t addr, uint32_t len);
void dxcpu_set_mapped_query(bool (*f)(uint32_t addr, uint32_t len));
