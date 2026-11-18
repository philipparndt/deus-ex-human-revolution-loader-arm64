# Mankind Divided: native arm64 plan

Status 2026-11-16: interpreter, loader and ABI bridge work; MD reaches
Feral's options window natively (no Rosetta, no JIT yet).

## The binary

Feral's Mac release (Steam app 337000, `games/md`, 64 GB incl. data):

- `Deus Ex Mankind Divided` — Mach-O **x86_64**, 129 MB, SDK 10.13, classic
  dyld info (`LC_DYLD_INFO_ONLY`, no chained fixups), `LC_MAIN`.
- 34 + 7 weak dylibs: Cocoa/AppKit, Metal, QuartzCore, OpenGL (weak, 266 GL/CGL
  imports for the fallback renderer), CoreAudio/AudioToolbox, AVFoundation,
  GameKit-free; bundled x86_64 dylibs `libfmod`, `libfmodstudio`,
  `libsteam_api`, `QuincyKit.framework` (crash reporter).
- 1921 undefined symbols: ~460 libc/libSystem, ~240 CoreFoundation, ~100 ObjC
  classes, 14 Metal, rest frameworks.
- 14.8 M instructions. SSE everywhere; **AVX (256-bit ymm) in ~6900
  instructions**, behind `cpuid`/`xgetbv` checks (5 `xgetbv`, 17 `cpuid`), so an
  SSE4.2-only CPU model is enough.

Under Rosetta (macOS 27) it starts and reaches Feral's pre-game options window
(the game itself not tried further: needs a click on Play).

## Why it is a different project from HR

HR is 32-bit: guest memory is a 4 GB window, every pointer is translated
(`g2h`), every structure is converted, and dxcpu is an i386 JIT. MD is 64-bit:

| | HR (i386) | MD (x86_64) |
|---|---|---|
| address space | separate 4 GB window | **shared with the host** (guest pointer = host pointer) |
| struct layout | ILP32, converted per call | LP64 Darwin on both sides: **identical** (except `long double`, `va_list`) |
| ObjC objects | wrapped (`hobj`) | **the real objects**, messages forwarded |
| calls | cdecl, args on the stack | SysV: rdi, rsi, rdx, rcx, r8, r9, xmm0–7 → AAPCS64 x0–x7, v0–v7 |
| CPU | i386 + x87 + SSE/MMX | x86_64 + SSE4.2 (+ AVX optional); x87 only for `long double` |

So the host layer gets much thinner (no data conversion, Metal and AppKit used
directly), but the CPU side needs a 64-bit translator.

## Plan

1. **dxcpu x86_64 mode** (largest part). iced-x86 already decodes 64-bit. New:
   16 GPRs (+ r8–r15 in the arm64 register map), REX, 64-bit operand size,
   RIP-relative addressing, `syscall`-free user code, SSE4.2 (most exists for
   i386), no x87 except `long double` (rare). Interpreter first (differential
   tests against the existing i386 paths where semantics match), then JIT.
   Guest memory = host memory: no `g2h` base register, loads/stores direct;
   TSO barriers as for HR.
2. **Mach-O x86_64 loader**: `macho.c` is i386-only; 64-bit segments, rebase/
   bind opcodes are the same format. Load the bundled x86_64 dylibs (fmod,
   steam_api) as guest images.
3. **ABI bridge**: one generic trampoline per signature class: guest SysV
   registers → host AAPCS64 call (libffi with signatures; `tools/gen_objc_sigs.py`
   style tables for C functions), host callbacks → guest (blocks, function
   pointers, ObjC methods of guest classes). `objc_msgSend` from the guest goes
   to the real runtime; guest-defined classes (Feral's NSApplication delegate,
   views) are registered with IMPs that enter the guest.
4. **First light**: libc + CoreFoundation + the launcher window (AppKit), then
   Metal (should mostly pass through), audio (fmod is guest code → CoreAudio
   underneath), input.

Estimate: months, not weeks; step 1 is most of it. Rosetta keeps working in
the meantime (Apple: full Rosetta through macOS 27).

## Progress

**x86_64 interpreter (done, 2026-11-16).** `dxcpu::x64` — `State` (16 GPRs,
16 xmm, fs/gs base), guest memory = host memory, TSO barriers shared with the
i386 core. Integer core written for 64-bit (REX, RIP-relative, 0x67, 128-bit
mul/div, cmpxchg16b via `caspal`, crc32c, popcnt/lzcnt/tzcnt, string ops with a
bulk path). SSE/MMX and x87 are **shared** with the i386 core: `sse.rs` and
`fpu.rs` are generic over `machine::Machine` (monomorphized, the i386 path is
unchanged). New for both modes: SSE4.1/4.2 (insertps, blend*, dpps/dppd,
round*, pmovsx/zx, pextr*/pinsr*, ptest, pmulld/pmuldq, pmin/pmax, packusdw,
phminposuw, mpsadbw, pcmpeqq/gtq) and 64-bit scalar conversions. CPU model
reported by cpuid: Westmere-class, SSE4.2 + POPCNT + CX16 + LZCNT, no AVX.
MD uses SSE4.1 unconditionally (insertps ~8 000×, blendps ~5 700×).

Verification:
- `examples/difftest64` (Unicorn, Haswell model, 64-bit mode): random
  instructions incl. REX/r8–r15 forms, 0F38/0F3A maps biased; int 120 k and
  SSE 80 k instructions without mismatches (tolerated Unicorn bugs are listed
  in the filter: REX on lahf/sahf and MMX, cmpps imm≥8, in-place phadd, dpps
  summation order).
- `examples/difftest_sse` (i386, Rosetta + Unicorn Nehalem): 40 k, 0 mismatches,
  SSE4.1 checked against Rosetta (Rosetta keeps AF/OF/PF/SF on ptest; SDM
  clears them, we follow the SDM).
- `tests/x64.rs`: recursion, RIP-relative, wide mul/div, CRC-32C check value,
  cmpxchg16b/lock xadd, rep movsq/stosb, 64-bit cvt, SSE4.1, x87 long double.
- i386 regression: jit_equiv, jittest, jittest_sse, difftest int/x87, DX1 smoke run.

Next in step 1: x86_64 JIT (reuse the arm64 emitter; 16 guest GPRs need a new
register map), then the Mach-O x86_64 loader and ABI bridge (steps 2–3) — an
interpreter-only first light is possible before the JIT.

**First light with the interpreter (2026-11-16).** `make md` builds
`build/arm64-x64/dxhost64` (`src/host64/`); `make run-md` starts MD natively
on arm64, no Rosetta. It reaches **Feral's options window** (AppKit, the
game's own ObjC classes, Steam via the host `steamclient.dylib`, guest threads).

- `loader.c`: x86_64 Mach-O loader (dyld-info and classic relocations, export
  trie, weak coalescing, TLV, `__mod_init_func`); guest memory = host memory,
  guest text mapped non-executable.
- **Guest libc++**: arm64 libc++ uses the alternate `std::string` layout, so
  the host's cannot serve guest code. `tools/build_guest_libcxx64.sh` builds
  x86_64 libc++/libc++abi/libunwind (LLVM 20.1.8) into `build/guest64/lib`;
  C++ exceptions then unwind guest frames entirely in the guest.
- `bridge.c`: host calls leave the core when rip is outside guest code; scalar
  calls map SysV → AAPCS64 directly; "specials" (fake addresses) for setjmp,
  TLV, dyld/dlopen, getsectbyname, mmap/mprotect, signals, exception ports.
  Host → guest: calling non-executable guest text faults, the handler
  redirects to `dx64_guest_entry` (works for blocks, pthread start routines,
  CF callbacks without signatures).
- `sig.c`: ObjC type encodings → SysV/AAPCS64 marshaling with libffi (struct
  args/returns, `_stret`); guest ObjC methods get libffi closures.
- `objc.c`: guest classes realized in place with `objc_readClassPair`,
  categories, protocols, selector uniquing; `objc_msgSend` jumps straight to
  guest IMPs.
- `fmt.c`: variadics (printf/scanf/NSLog/CFString formats, open/fcntl,
  CFCalendar) rebuilt as arm64 stack slots / va_list.
- Pitfalls found: the game decrypts code into mmap'd memory (mprotect +X →
  becomes guest code); it rounds with the page size, so the guest is told
  4 KB pages and protections are emulated; Breakpad's add-image callback is
  disabled (`DX64_DYLD_ADD_IMAGE=1` to enable).
- Debug: `DX64_TRACE=1|2`, `DX64_MISSING=1`, `DX64_MEMLOG=1`,
  `DX64_WATCH=<main offset>` (write watch), `DX64_PEEK=off,...`.

Next: click through the options window (Play) and follow the next failures;
then the x86_64 JIT (interpreter: ~1 min to the window).

## Steam (offline mode, Steam going away)

`src/host64/steam.c`. MD has no `libsteam_api` import: Feral's loader maps the
bundled x86_64 `libsteam_api.dylib` (Steamworks SDK 1.37) itself, so it runs as
guest code. Its two ways to Steam are intercepted:

- `SteamAPI_IsSteamRunning` / `ConfigureSteamClientPath` ask the Mach service
  `com.valvesoftware.steam.ipctool` for Steam's pid and path. Offline,
  `bootstrap_look_up` and `mach_msg` (bridge specials) answer for it (version
  0x68, pid = our own), so `SteamAPI_Init` goes on without Steam.
- `dlopen(".../steamclient.dylib")` returns a pseudo handle; `CreateInterface`,
  `Steam_BGetCallback`, `Steam_FreeLastCallback`, `Steam_GetAPICallResult`,
  `Steam_ReleaseThreadLocalMemory` come from steam.c (Breakpad_* from the real
  client while online).

Every interface is a proxy whose vtable entries are arm64 trampolines: online
they tail-call the real client's method (this replaced), offline they go to
local implementations (vtable layout of the SDK 1.37 interfaces:
`steam_ifaces.h`, generated by `tools/gen_steam_ifaces.py` from the SDK
headers). Offline: owned; installed DLC = the DLC depots of
`appmanifest_337000.acf`; identity from `config/loginusers.vdf` (`MostRecent`,
else the first login); language = UserConfig `language` of the app manifest;
ISteamRemoteStorage in `userdata/<account>/337000/remote`; stats and
achievements in memory; async calls (encrypted app ticket: no connection,
stats, file reads/writes) complete through queued `SteamAPICallCompleted_t`.

Steam quitting during a session used to end the game in steamclient
(`pipes.cpp: fatal stalled cross-thread pipe (pipe is disconnected)`). The
session now switches to offline answers on that assertion (the client's
`AssertMsgHelper<true>::AssertFailed` import is rebound), on
`SteamShutdown_t`, or when the Steam process exits (kqueue on `SteamPID`).

Interfaces the game uses (first calls, menu): ISteamClient (pipe, user, all
getters), ISteamUtils (GetAppID, IsSteamInBigPictureMode, GetIPCountry,
RunFrame), ISteamUser (GetSteamID, GetUserDataFolder, GetAuthSessionTicket,
BLoggedOn, RequestEncryptedAppTicket, GetEncryptedAppTicket), ISteamApps
(BIsSubscribed(App), GetAppOwner, BIsSubscribedFromFreeWeekend,
GetCurrentBetaName, GetDLCCount, BGetDLCDataByIndex, BIsDlcInstalled,
GetDlcDownloadProgress, GetCurrentGameLanguage), ISteamUserStats
(GetNumAchievements, RequestCurrentStats, GetAchievement), ISteamFriends
(GetPersonaName), ISteamRemoteStorage (GetFileCount, GetFileNameAndSize,
FileExists, GetFileSize, FileRead), ISteamController (Init,
GetActionSetHandle, GetConnectedControllers, RunFrame), ISteamScreenshots
(HookScreenshots). Saves are not written through ISteamRemoteStorage: Feral
links `SaveData/Steam Saves (<account>)` to the Steam remote folder and writes
there directly.

## Open questions

- Use our own x86_64 JIT, or reuse the Windows/HR work by targeting Rosetta-
  style AOT? (JIT, consistent with dxcpu.)
- Is the GOG copy of MD (Windows, D3D11/12) of any use? Not for this path.
