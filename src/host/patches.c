// Fixes for bugs in the game's own code, applied to the loaded image before it
// runs. Each patch checks the original bytes at its site and is skipped when
// they differ (other game build), so it can never corrupt foreign code.
// Patched code jumps into a "cave": a guest page holding the replacement.
#include "patches.h"

#include "gmem.h"
#include "log.h"
#include "thunk.h"

#include <stdlib.h>
#include <string.h>

static gaddr_t cave_base, cave_next;

static gaddr_t cave_alloc(uint32_t n) {
    if (!cave_base) {
        cave_base = cave_next = gmem_map_anywhere(4096, GPROT_RWX, 0);
        if (!cave_base) return 0;
    }
    if (cave_next + n > cave_base + 4096) return 0;
    gaddr_t a = cave_next;
    cave_next += (n + 15) & ~15u;
    return a;
}

static void put_jmp(uint8_t *p, gaddr_t at, gaddr_t to) { // e9 rel32
    int32_t rel = (int32_t)(to - (at + 5));
    p[0] = 0xE9;
    memcpy(p + 1, &rel, 4);
}

static void put_jcc(uint8_t *p, uint8_t cc, gaddr_t at, gaddr_t to) { // 0f 8x rel32
    int32_t rel = (int32_t)(to - (at + 6));
    p[0] = 0x0F;
    p[1] = cc;
    memcpy(p + 2, &rel, 4);
}

// Write into the image's code (mapped read-only/executable).
static void code_write(gaddr_t at, const void *src, uint32_t n) {
    gaddr_t page = at & ~4095u, end = (at + n + 4095) & ~4095u;
    gmem_protect(page, end - page, GPROT_RWX);
    memcpy(g2h(at), src, n);
    gmem_protect(page, end - page, GPROT_READ | GPROT_EXEC);
}

static bool site_matches(gaddr_t at, const uint8_t *orig, uint32_t n) {
    return memcmp(g2h(at), orig, n) == 0;
}

// Deus Ex: Human Revolution - Director's Cut (Feral, 2014): the movie player's
// "next frame due" test (0xb4cc00) ignores the playback state, and its catch-up
// loop (0x6802b8: while (due) skip_frame()) only advances while playing. If the
// game stalls for longer than the rest of a movie (backgrounded app, loading
// spike), skip_frame reaches the end, sets the state to stopped and leaves the
// last frame's time, so the loop spins forever with the audio repeating. The
// same happens when a movie is paused with a frame due. Fix: not due unless
// playing (state 1 at movie+0x44).
static void patch_hr_movie_due(int32_t slide) {
    static const uint8_t orig[] = {0x66, 0x0F, 0x57, 0xC0,        // xorpd   xmm0, xmm0
                                   0x66, 0x0F, 0x2E, 0x46, 0x10}; // ucomisd xmm0, [esi+0x10]
    gaddr_t site = 0xb4cc0d + (uint32_t)slide;
    gaddr_t ret_not_due = 0xb4cce1 + (uint32_t)slide;
    gaddr_t resume = site + sizeof orig; // the original "je not_due" on the start time
    if (!site_matches(site, orig, sizeof orig)) return;
    // Sanity check of the surroundings: je rel32 to ret_not_due right after the site.
    const uint8_t *je = g2h(resume);
    int32_t rel;
    memcpy(&rel, je + 2, 4);
    if (je[0] != 0x0F || je[1] != 0x84 || resume + 6 + (uint32_t)rel != ret_not_due) return;

    uint8_t cave[4 + 6 + sizeof orig + 5];
    gaddr_t c = cave_alloc(sizeof cave);
    if (!c) return;
    static const uint8_t cmp_state[] = {0x83, 0x7E, 0x44, 0x01}; // cmp dword [esi+0x44], 1
    memcpy(cave, cmp_state, 4);
    put_jcc(cave + 4, 0x85, c + 4, ret_not_due); // jne not_due
    memcpy(cave + 10, orig, sizeof orig);         // the replaced instructions
    put_jmp(cave + 10 + sizeof orig, c + 10 + sizeof orig, resume);
    memcpy(g2h(c), cave, sizeof cave);

    uint8_t jmp[sizeof orig];
    memset(jmp, 0x90, sizeof jmp);
    put_jmp(jmp, site, c);
    code_write(site, jmp, sizeof jmp);
    LOGI("patch: HR movie frame-due test checks the playback state (%#x -> %#x)", site, c);
}

// Deus Ex: Human Revolution - Director's Cut: the job function that inflates
// streamed resources (0x188360) runs the engine's own zlib copy (inflate at
// 0x186430) in emulation, which keeps the worker threads busy and makes frames
// wait in dense areas. Its entry jumps to a native version (zlib.c).
static void patch_hr_inflate_job(int32_t slide) {
    static const uint8_t orig[] = {0x55, 0x89, 0xE5, 0x53, 0x57, 0x56,        // push ebp; mov ebp,esp; push ebx/edi/esi
                                   0x81, 0xEC, 0x5C, 0xA5, 0x00, 0x00};       // sub esp, 0xa55c
    gaddr_t site = 0x188360 + (uint32_t)slide;
    gaddr_t call = 0x1884ae + (uint32_t)slide, inflate_fn = 0x186430 + (uint32_t)slide;
    if (!site_matches(site, orig, sizeof orig)) return;
    // Sanity check: the job function calls the engine's inflate with flush 2.
    const uint8_t *c = g2h(call);
    int32_t rel;
    memcpy(&rel, c + 1, 4);
    if (c[0] != 0xE8 || call + 5 + (uint32_t)rel != inflate_fn) return;
    gaddr_t native = hostsym_lookup("_dxh_hr_inflate_job");
    if (!native) return;
    uint8_t jmp[5];
    put_jmp(jmp, site, native);
    code_write(site, jmp, sizeof jmp);
    LOGI("patch: HR resource inflate jobs run natively (%#x -> %#x)", site, native);
}

// Deus Ex: Human Revolution: the engine's shader text generation (0xa35b20,
// one call site in the program creation at 0xa35600) goes through a host cache
// (api/hr_shadertext.c). The call becomes a call into a cave:
//     text = lookup(obj, type_ptr, arg3); if (!text) { text = generate(...); store(text, obj, type_ptr, arg3); }
static void patch_hr_shader_text(int32_t slide) {
    gaddr_t call = 0xa356b7 + (uint32_t)slide, fn = 0xa35b20 + (uint32_t)slide;
    static const uint8_t prologue[] = {0x55, 0x89, 0xE5, 0x53, 0x57, 0x56, 0x81, 0xEC, 0xFC, 0x04, 0x00, 0x00};
    if (!site_matches(fn, prologue, sizeof prologue)) return;
    const uint8_t *c = g2h(call);
    int32_t rel;
    memcpy(&rel, c + 1, 4);
    if (c[0] != 0xE8 || call + 5 + (uint32_t)rel != fn) return;
    gaddr_t lookup = hostsym_lookup("_dxh_hr_shader_text_lookup"), store = hostsym_lookup("_dxh_hr_shader_text_store");
    if (!lookup || !store) return;
    // entry: [esp] = return, [esp+4] obj, [esp+8] type_ptr, [esp+12] arg3
    static const uint8_t push3[] = {0xFF, 0x74, 0x24, 0x0C, 0xFF, 0x74, 0x24, 0x0C, 0xFF, 0x74, 0x24, 0x0C};
    uint8_t cave[96];
    int n = 0;
    gaddr_t k = cave_alloc(sizeof cave);
    if (!k) return;
#define EMIT(...) do { const uint8_t b_[] = {__VA_ARGS__}; memcpy(cave + n, b_, sizeof b_); n += sizeof b_; } while (0)
#define CALL(to) do { int32_t r_ = (int32_t)((to) - (k + n + 5)); cave[n] = 0xE8; memcpy(cave + n + 1, &r_, 4); n += 5; } while (0)
    memcpy(cave + n, push3, sizeof push3), n += sizeof push3; // obj, type_ptr, arg3
    CALL(lookup);
    EMIT(0x83, 0xC4, 0x0C);       // add esp, 12
    EMIT(0x85, 0xC0);             // test eax, eax
    EMIT(0x75, 0x00);             // jnz done (patched below)
    int jnz = n - 1;
    memcpy(cave + n, push3, sizeof push3), n += sizeof push3;
    CALL(fn);                     // the engine's generation
    EMIT(0x83, 0xC4, 0x0C);       // add esp, 12
    EMIT(0x50);                   // push eax (keep the result)
    EMIT(0xFF, 0x74, 0x24, 0x10); // push arg3      ([esp+16])
    EMIT(0xFF, 0x74, 0x24, 0x10); // push type_ptr  ([esp+16] after the push)
    EMIT(0xFF, 0x74, 0x24, 0x10); // push obj
    EMIT(0x50);                   // push eax (text)
    CALL(store);
    EMIT(0x83, 0xC4, 0x10);       // add esp, 16
    EMIT(0x58);                   // pop eax
    cave[jnz] = (uint8_t)(n - (jnz + 1));
    EMIT(0xC3);                   // done: ret
#undef EMIT
#undef CALL
    memcpy(g2h(k), cave, n);
    uint8_t ins[5] = {0xE8};
    int32_t nrel = (int32_t)(k - (call + 5));
    memcpy(ins + 1, &nrel, 4);
    code_write(call, ins, sizeof ins);
    LOGI("patch: HR shader text generation goes through the host cache (%#x -> cave %#x)", call, k);
}

// Deus Ex: Human Revolution - Director's Cut: the developers' map selector and
// debug menu are still in the code, but the Flash callbacks that ask for them
// answer a constant false. With DXH_DEBUGMENU=1 they answer true:
//   0x4b131b  start screen "CanShowMapSelectorOption"
//   0x4c5b99  main menu setMenuInfo(canContinue, showMapSelector): second argument
//   0x4d4952  pause menu "ShouldShowDebugMenu" (entry calls "OpenDebugMenu")
// Each builds a Scaleform bool value {0, type 2, false}; the false becomes true.
static void patch_hr_debug_menu(int32_t slide) {
    static const struct { uint32_t at; uint8_t n; uint8_t orig[27]; } sites[] = {
        {0x4b131b, 27, {0xC7, 0x85, 0x70, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,  // mov [ebp-0x90], 0
                        0xC7, 0x85, 0x74, 0xFF, 0xFF, 0xFF, 0x02, 0x00, 0x00, 0x00,  // mov [ebp-0x8c], 2 (bool)
                        0xC6, 0x85, 0x78, 0xFF, 0xFF, 0xFF, 0x00}},                  // mov byte [ebp-0x88], 0
        {0x4c5b99, 10, {0xC7, 0x45, 0xE4, 0x02, 0x00, 0x00, 0x00,                    // mov [ebp-0x1c], 2 (bool)
                        0xC6, 0x00, 0x00}},                                          // mov byte [eax], 0
        {0x4d4952, 18, {0xC7, 0x45, 0x80, 0x00, 0x00, 0x00, 0x00,                    // mov [ebp-0x80], 0
                        0xC7, 0x45, 0x84, 0x02, 0x00, 0x00, 0x00,                    // mov [ebp-0x7c], 2 (bool)
                        0xC6, 0x45, 0x88, 0x00}},                                    // mov byte [ebp-0x78], 0
    };
    const char *e = getenv("DXH_DEBUGMENU");
    if (!e || !*e || !strcmp(e, "0")) return;
    for (unsigned i = 0; i < sizeof sites / sizeof *sites; i++)
        if (!site_matches(sites[i].at + (uint32_t)slide, sites[i].orig, sites[i].n)) return;
    static const uint8_t one = 1;
    for (unsigned i = 0; i < sizeof sites / sizeof *sites; i++)
        code_write(sites[i].at + (uint32_t)slide + sites[i].n - 1, &one, 1);
    LOGI("patch: HR map selector and debug menu entries enabled (DXH_DEBUGMENU)");
}

void patches_apply(struct image *exe) {
    if (getenv("DXH_NO_PATCHES")) return;
    patch_hr_movie_due(exe->slide);
    patch_hr_inflate_job(exe->slide);
    patch_hr_shader_text(exe->slide);
    patch_hr_debug_menu(exe->slide);
}
