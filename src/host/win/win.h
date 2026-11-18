// Win32 layer: host implementations of the Windows DLL functions that the
// games' PE images import (kernel32, user32, gdi32, winmm, ...).
//
//   WAPI(kernel32, GetTickCount, 0) { RET(...); }       // stdcall, pops 4*n bytes
//   WAPI_C(user32, wsprintfA) { ... }                   // cdecl (varargs)
//
// Thunks are registered as "<dll>.dll!<name>" (dll lower case), which is
// what the PE import resolver and GetProcAddress look up.
#pragma once
#include "../cpu.h"
#include "../log.h"
#include "../thunk.h"

#include <stdbool.h>
#include <stdint.h>

#define WAPI(dll, name, nargs)                                                                     \
    static void wimpl_##dll##_##name(struct guest_regs *r);                                        \
    THUNK_AS(w_##dll##_##name, #dll ".dll!" #name) {                                               \
        r->pop = 4 * (nargs);                                                                      \
        wimpl_##dll##_##name(r);                                                                   \
    }                                                                                              \
    static void wimpl_##dll##_##name(__attribute__((unused)) struct guest_regs *r)

#define WAPI_C(dll, name) THUNK_AS(w_##dll##_##name, #dll ".dll!" #name)

// Thunk aliases (e.g. ordinal exports): the same implementation under another name.
#define WAPI_ALIAS(dll, name, alias, nargs)                                                        \
    THUNK_AS(w_##dll##_##alias, #dll ".dll!" #alias) {                                             \
        r->pop = 4 * (nargs);                                                                      \
        wimpl_##dll##_##name(r);                                                                   \
    }

// Stub that only returns a value (and logs its first call).
#define WSTUB(dll, name, nargs, value)                                                             \
    WAPI(dll, name, nargs) {                                                                       \
        static bool warned_;                                                                       \
        if (!warned_) {                                                                            \
            warned_ = true;                                                                        \
            LOGI("win: stub " #dll "!" #name " called");                                           \
        }                                                                                          \
        RET(value);                                                                                \
    }

// --- process / threads (process.c) ------------------------------------------------------------------
struct pe_image;
int win_main(int argc, char **argv);
gaddr_t win_teb(void);                // current thread's TEB
void win_set_last_error(uint32_t e);
uint32_t win_get_last_error(void);
uint32_t win_thread_id(void);
const char *win_game_root(void);      // host directory mapped to drive C:
const char *win_profile_root(void);   // host directory of C:\Users\Player (files.c)
// LoadLibrary: game DLL (PE) or a host-implemented system DLL. Returns HMODULE.
gaddr_t win_load_library(const char *name);
gaddr_t win_get_proc_address(gaddr_t hmod, const char *name, uint32_t ordinal);
struct pe_image *win_module_image(gaddr_t hmod); // NULL for host DLLs
gaddr_t win_exe_module(void);
const char *win_module_path(gaddr_t hmod, char *buf, size_t len); // Windows path
// Raise a Windows exception from host code (unhandled: fatal).
_Noreturn void win_fatal_exception(uint32_t code, const char *what);

// --- handles (handles.c) ------------------------------------------------------------------------------
enum win_htype { WH_NONE, WH_FILE, WH_FIND, WH_EVENT, WH_MUTEX, WH_SEMAPHORE, WH_THREAD, WH_PROCESS, WH_OTHER };
struct win_object {
    enum win_htype type;
    int refs;
    void (*destroy)(struct win_object *);
};
uint32_t win_handle_new(struct win_object *obj); // takes one reference
struct win_object *win_handle_get(uint32_t h, enum win_htype type); // no new reference; NULL if wrong type
bool win_handle_close(uint32_t h);
#define WIN_INVALID_HANDLE 0xffffffffu

// Waitable objects (sync.c): signalled state for WaitFor*Object(s).
struct win_waitable;
// Wait for one object; returns WAIT_OBJECT_0 (0), WAIT_TIMEOUT (0x102) or WAIT_FAILED.
uint32_t win_wait(uint32_t h, uint32_t ms);
void win_thread_finished(struct win_object *thread_obj, uint32_t code);

// --- strings (strings.c) --------------------------------------------------------------------------------
// UTF-16 guest string -> malloc'd UTF-8 (NULL for a NULL pointer).
char *win_wstr(gaddr_t ws);
// Length in UTF-16 units.
uint32_t win_wcslen(gaddr_t ws);
// Write UTF-8 as UTF-16 into a guest buffer of cap units (with terminator, truncated).
// Returns units written without the terminator.
uint32_t win_put_wstr(gaddr_t dst, uint32_t cap, const char *s);
// ANSI (code page 1252) guest string -> UTF-8 and back.
char *win_astr(gaddr_t s);
uint32_t win_put_astr(gaddr_t dst, uint32_t cap, const char *s);
// Units needed for s as UTF-16 (without terminator).
uint32_t win_wlen_utf8(const char *s);

// --- files (files.c) ----------------------------------------------------------------------------------------
// Windows path (UTF-8) -> host path (malloc'd). Drive letters map to the game root.
char *win_host_path(const char *winpath);
// Host path -> Windows path in buf.
const char *win_win_path(const char *host, char *buf, size_t len);
uint32_t win_errno_to_error(int e);
int win_file_fd(uint32_t h); // host fd of a file handle, -1 if none

// --- user32 (user32.m) ------------------------------------------------------------------------------------
void win_user_init(void);

// Windows error codes used across files
enum {
    ERROR_SUCCESS = 0,
    ERROR_INVALID_FUNCTION = 1,
    ERROR_FILE_NOT_FOUND = 2,
    ERROR_PATH_NOT_FOUND = 3,
    ERROR_ACCESS_DENIED = 5,
    ERROR_INVALID_HANDLE = 6,
    ERROR_NOT_ENOUGH_MEMORY = 8,
    ERROR_NO_MORE_FILES = 18,
    ERROR_HANDLE_EOF = 38,
    ERROR_NOT_SUPPORTED = 50,
    ERROR_FILE_EXISTS = 80,
    ERROR_INVALID_PARAMETER = 87,
    ERROR_INSUFFICIENT_BUFFER = 122,
    ERROR_MOD_NOT_FOUND = 126,
    ERROR_PROC_NOT_FOUND = 127,
    ERROR_ALREADY_EXISTS = 183,
    ERROR_ENVVAR_NOT_FOUND = 203,
    ERROR_NO_MORE_ITEMS = 259,
    ERROR_CALL_NOT_IMPLEMENTED = 120,
};
