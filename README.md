# Deus Ex: Human Revolution loader for Apple Silicon

Run the **Mac version of _Deus Ex: Human Revolution – Director's Cut_** (Feral
Interactive, 2014) on current Apple Silicon Macs, using **your own copy of the
game**.

The original Mac release is a 32-bit Intel (i386) application. macOS dropped
32-bit support in Catalina (10.15), and Rosetta 2 never ran 32-bit apps, so the
game no longer starts on any current Mac. Windows compatibility layers (Wine,
CrossOver, etc.) did not work reliably for this game either.

This project is a loader that runs the unmodified original Mac binary:

- it loads the i386 Mach-O executable and its libraries into a 32-bit guest
  address space inside a 64-bit process,
- executes the 32-bit x86 code with an own **x86 → arm64 JIT** (or Rosetta 2 as a
  development backend),
- and replaces every macOS API the 2014 game uses (Carbon, legacy Objective-C
  runtime, OpenGL/CGL, CoreAudio/OpenAL, AVFoundation, CoreFoundation, IOKit,
  Steamworks, …) with thin bridges to the current 64-bit frameworks.

**No game files are included or distributed.** You need to own the game (e.g. on
Steam) and point the loader at your installed copy.

## Status

Work in progress, but the game is playable:

- launcher (Feral options dialog with all tabs), intro and tutorial movies,
  loading screens, cutscenes and gameplay render correctly
- audio, keyboard/mouse input, windowed and fullscreen mode
- Steam: the 2014 `libsteam_api` is bridged to the current 64-bit Steam client
  (ownership check, achievements, cloud saves), or answered locally when Steam
  is not running (offline mode: saves stay in the Steam user folder,
  achievements are only logged)
- localization (e.g. German) via Steam's language setting
- runs natively on arm64 with the own JIT (`make native-dxcpu`), from the
  launcher through gameplay; the Rosetta build remains as reference

Known issues: frame drops while the game streams in new areas (driver stalls
on its worker GL contexts), rendering at the "looks like" resolution of a
Retina display (no native 4K yet), and antialiasing options unverified. x86 memory
ordering costs about 11% frame rate (without it the game crashes on level loads).

## How it works

| Part | Where |
| --- | --- |
| Guest memory (4 GB window), Mach-O loader, object-file linker | `src/host/gmem.c`, `src/host/macho*.c` |
| CPU backends: native JIT (`dxcpu`), Rosetta 2 (LDT 32-bit code segment), Unicorn | `src/cpu/` (Rust), `src/host/cpu_*.c` |
| API layer ("thunks"): libc/POSIX, CoreFoundation, Carbon on AppKit, ObjC bridge, OpenGL/CGL, audio, video, Steam | `src/host/api/` |
| Guest runtime built for i386: libstdc++ (GCC 4.2.1 ABI), libunwind, fast libc paths | `src/guest/` |
| Guest test programs (run on every backend) | `tests/guest/` |

More detail: [docs/THUNKS.md](docs/THUNKS.md), [docs/JIT.md](docs/JIT.md).

## Building

Requirements: Apple Silicon Mac, Xcode (command line tools), Rust (stable);
Homebrew `unicorn` only for the optional Unicorn backend. The first build
fetches the sources of the i386 guest runtime (GCC 4.2.1 libstdc++, LLVM
libunwind, see `src/guest/libstdcxx/README.md`).

```sh
make native-dxcpu   # native arm64 build with the own JIT  -> build/arm64-dxcpu/dxhost
make                # Rosetta 2 development build           -> build/x86_64/dxhost
```

## Running

Install the Mac version of the game with Steam (or `steamcmd` with
`+@sSteamCmdForcePlatformType macos`) and log in to Steam once, then:

```sh
build/arm64-dxcpu/dxhost "/path/to/Deus Ex Human Revolution - Directors Cut.app"
make run-hr         # the same for games/hr (HR_APP=... for another copy)
make run-md         # Mankind Divided (games/md, MD_APP=...)
```

### Launcher

`make run` builds and starts the launcher (`launcher/`, a SwiftUI app,
`build/launcher/DeusExLauncher.app`; `make launcher` only builds it). It lists
all Deus Ex games by year (GOTY, Invisible War, Human Revolution DC, The Fall,
Mankind Divided) with install state, loader state and ownership, starts them
and shows whether they are still running (also instances started elsewhere).

- Start: HR runs `make run-hr` with the chosen copy, MD
  `build/arm64-x64/dxhost64 <app> -ApplePersistenceIgnoreState YES` (after
  `make md`), DX GOTY `dxhost DeusEx.exe` in its `System` folder (after
  `make native-dxcpu`; building first can be turned off). Games run in their own
  session and keep running when the launcher quits. Output goes to
  `~/Library/Logs/DeusExLauncher/<game>-<time>.log`.
- Installs: Steam libraries (`steamapps/libraryfolders.vdf`,
  `appmanifest_<id>.acf`) and the copies under `games/`. MD starts from the
  Steam install when there is one (updates, language packs), HR from `games/hr`;
  both are settings.
- Ownership without a Web API key, from the local Steam files of the account in
  `config/loginusers.vdf`: an app ticket in `localconfig.vdf`, an appmanifest
  whose `LastOwner` is that account ("owned"), else the app list in
  `localconfig.vdf` or cached library artwork ("probably"), else "unknown".
- Download: Mac games through the Steam client (`steam://install/<id>`) or
  steamcmd; Windows games with steamcmd
  (`+@sSteamCmdForcePlatformType windows +force_install_dir <dir> +login <account> +app_update <id> validate +quit`)
  in Terminal, where steamcmd asks for password and Steam Guard. The launcher
  stores no login data.
- Settings (Cmd-,): repo, games folder, Steam folder, steamcmd, log folder.
- `make launcher-dry-run` prints the detection and every start and download
  command without running anything.

Useful environment variables:

| Variable | Effect |
| --- | --- |
| `DXH_STEAM=offline\|online` | offline: never use the Steam client (`make run-hr` default); online: always; unset: offline only if Steam is not running |
| `DXH_LOG=0..3`, `DXH_LOG_FILE=path` | log level (3 = trace every host call) and log file; `kill -USR1/-USR2 <pid>` toggles tracing at runtime |
| `DXH_LANGUAGE=german` | override the game language |
| `DXH_FPS=5` | frames/s, worst frame and frames over 33 ms every 5 s |
| `DXH_SPIKES=80` | for every presented frame slower than 80 ms, log where it went (`spike:` lines): the frame thread's guest / host / waiting time, its top host calls and longest call (for a condition wait: which thread signalled it), the busiest other guest threads, and texture/buffer uploads, shader compiles, GPU syncs, file access, inflate jobs and main-queue work in that frame (about 25 ns per host call while on) |
| `DXH_SLOW_MS=10` | log every host call slower than 10 ms (frame spikes), except calls that are meant to wait |
| `DXH_THUNK_STATS=10`, `DXH_GL_STATS=1` | periodic host call / buffer mapping statistics |
| `DXH_WATCHDOG=10` | if the main thread hangs for 10 s, log every guest thread's host call and guest frames |
| `DXH_GL_REALMAP=1` | map write-only GL buffers in the driver again (default: upload written ranges, no GPU wait) |
| `DXH_WINDUMP=1` | log all windows' visibility after window operations |
| `DXH_NO_PATCHES=1` | do not apply the game fixes in `src/host/patches.c` |
| `DXH_METAL=0` | draw with Apple's OpenGL instead of the Metal renderer (the default, see `docs/METAL.md`; `make run-gl`) |
| `DXH_METAL_CACHE=path\|0` | Metal shader cache, recorded programs and pipelines (default `~/Library/Caches/dxhost/mgl`; `0` = off); `make metal-precompile` compiles everything recorded into it |
| `DXH_METAL_WARM=0` | no background warm-up of the recorded programs and pipelines at start |
| `DXH_METAL_WAIT=1` | draws wait for shaders and pipelines still compiling (like OpenGL) instead of being skipped |
| `DXH_DEBUGMENU=1` | show the developers' map selector in the main menu and the debug menu entry in the pause menu (see below) |

Mankind Divided (`build/arm64-x64/dxhost64`, `src/host64/steam.c`):

| Variable | Effect |
| --- | --- |
| `DX64_STEAM=auto\|offline\|online` | auto (default): offline when the Steam client is not running; offline: never talk to Steam; online: always. Online sessions continue offline if Steam quits or restarts while the game runs |
| `DX64_STEAM_LANGUAGE=german` | game language (default: the Steam language setting of the game, from its app manifest) |
| `DX64_STEAMID=<SteamID64>`, `DX64_STEAM_PERSONA=<name>` | offline identity (default: the most recent Steam login of this Mac, `config/loginusers.vdf`) |
| `DX64_STEAM_TRACE=1\|2` | log the first call of each Steam method / every call |

Native CPU core (`build/arm64-dxcpu`):

| Variable | Effect |
| --- | --- |
| `DXCPU_TSO=0` | turn off x86 memory ordering (on by default: `dmb ishld` after guest loads except before an address-dependent load, stores as store-release `stlr` (16-byte vectors: `dmb ishst`); stack, `[ebp-x]` locals and `[ebp+x]` after `mov ebp, esp` excepted). Faster by ~11% (measured before the stlr stores), but HR then crashes in its job system on about every other level load; `tests/guest/litmus.c` shows the reordering. `DXCPU_TSO=rcpc` uses ldapr/stlr for loads too (not faster on M-series), `DXCPU_TSO_EBP=0` keeps barriers on `[ebp±x]`, `DXCPU_TSO_STLR=0` stores with `dmb ishst` + `str` again |
| `DXCPU_STATS=10` | every 10 s: dispatcher entries and the most interpreted instructions; `DXCPU_STATS_ADDR=Mnemonic` adds the addresses |
| `DXCPU_VERIFY=1` | run every block in the interpreter as well and report blocks whose results differ (slow; shared-memory races show up as noise) |
| `DXCPU_JIT_OFF=sse,fast,int,x87,all,m:Add+Shl` | interpret selected instruction groups (bisecting translation bugs) |
| `DXCPU_INTERP=1` | interpreter only |

### Map selector and debug menu

The game still contains the developers' map selector and debug menu; the
retail build only hides their menu entries. `DXH_DEBUGMENU=1` shows them
(`patch_hr_debug_menu` in `src/host/patches.c`). "MAP SELECTOR" then appears
below "Quit game" in the main menu. It lists the streams (chapters/levels,
e.g. "Sarif HQ2 - Detroit 1 (CH1)", "Lower Hengsha 1 (CH2)") and, per stream,
its units (areas, e.g. City Street, Industrial Area, Police Station of the
first Detroit hub). Keys: Left/Right choose, Return loads the stream (A), Down
shows the stream's units (B), then Left/Right and Return load one unit, Up goes
back to the streams. A map selector start is a fresh game state, so do not
save over your own saves from it. The pause menu's debug menu entry depends on
data the game may not ship and is not tested yet.

## Unattended play testing

`DXH_AUTOPLAY=<script>` lets a bot drive the game: synthetic keyboard/mouse
input (the real cursor is never grabbed, real input is ignored), screenshots of
the presented frames and a hang watchdog. Scripts are plain text, see
`src/host/api/autoplay.m` for the commands and `tools/autoplay/` for examples
(`play.txt`: into the game and play until the time limit).

The bot reads the screen: text recognition (Apple's Vision framework, offline) of
the presented frame tells the intro, main menu, loading screen, game, game over,
dialogs and pop-ups apart, so `start` gets from launch into the game without
blind waits and `play MINUTES` keeps playing: it heads for the objective marker,
uses doors ("E Benutzen"), takes detours when the distance stops shrinking (every
decision is logged as `bot: plan: ...`), loads the last save after a death and
writes a `report.txt` per run (time in game, deaths, stuck, lowest health,
objectives reached, closest distances, places seen).
`menu "TEXT"` clicks a menu entry by its text.

```sh
tools/autoplay.sh tools/autoplay/play.txt 10 30 autoplay-out/run1   # 10 runs, 30 min each
```

Save sets start the bot elsewhere in the game: `tools/savesets.sh save NAME`
copies the current saves into a set (kept outside the repository, in
`~/Library/Application Support/dxhost/savesets`), `SAVESET=NAME tools/autoplay.sh ...`
starts from it ("continue" loads its newest save), and
`tools/savesets.sh run tools/autoplay/play.txt 10` plays every set in turn.

`DXH_AUTOPLAY_RECORD=<file>` records the player's own keyboard and mouse input
(with or without a bot script); `replay FILE` in a script plays it back, e.g.
to walk a route to a spot that stutters.

`tools/autoplay.sh` sorts every run into ok / crash / hang / timeout, keeps the
log and screenshots per run and writes `summary.txt`. It backs up the Steam save
folder and the launcher preferences first and restores them after each run.
Further environment (e.g. `DXCPU_TSO=0`, `DXH_HOST=build/dev/dxhost`) is passed
through, which makes A/B comparisons a loop over two settings.
The launcher is skipped during bot runs.

`scan` commands search guest memory for game state the way a cheat tool does,
with the bot doing the moving (`src/host/api/memscan.c`;
`tools/autoplay/findpos.txt` is a first attempt at the player position).
The game does not need to be in front: it is never told that it lost the
focus, so the bot keeps playing while you work in other apps.

## Tests

```sh
tests/guest/build.sh tests/guest/libc_file.c build/t/libc_file.o
build/arm64-dxcpu/dxhost --test build/t/libc_file.o
```

Several tests print a hash of their results so the backends can be compared
with real x86 through the Rosetta build: `alu_ext`, `shift_flags`, `sse_nan`,
`x87_ops`. They must print the same hash on `build/x86_64` and
`build/arm64-dxcpu` (also with `DXCPU_INTERP=1`).

## Legal

This is an independent compatibility project, not affiliated with or endorsed by
Square Enix, Eidos-Montréal, Feral Interactive or Valve. "Deus Ex" is a trademark
of its respective owner. The repository contains no game code or assets; you
need a legitimately obtained copy of the game to use it.
