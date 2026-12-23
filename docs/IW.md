# Deus Ex: Invisible War (Steam 6920, Windows)

State: playable from the menu into the first level. Picture (Direct3D 8 on
Metal, shaders included), sound (DirectSound mixer), mouse (DirectInput) and
keyboard work; a new game, the map change (the game restarts itself) and
walking and looking around in the first level were run by script. Not played
through; see "Open" below.

    cd games/iw/System && ../../../build/arm64-dxcpu/dxhost dx2.exe

## The program

- `dx2.exe` (21 KB) is a starter: it checks Steam and runs
  `DX2Main.exe -NoIMeanItReally` through `ShellExecuteExA`. The host starts
  itself again with that program as a new process and ends (not `exec`: the
  window server then keeps the old application, which cannot become active
  again) (`DXH_WIN_CMDLINE_TAIL`
  carries the parameters, `DXH_WIN_GEN` counts the program starts).
- `DX2Main.exe` (1.8 MB packed, 6.9 MB image) holds the whole engine, a
  modified Unreal engine with its own renderer, linked statically. The only
  game DLL is `binkw32.dll` (movies).
- Start check: the command line must be exactly `-NoIMeanItReally` or contain
  a space, or the game shows "Please run DX2, not DX2Main!" and ends.
- Both executables are packed with PECompact 2. Their code sections are
  writable and the unpacked code replaces the packed code in place: all
  translations of the image are dropped when the unpacker calls
  `VirtualProtect` on the headers.
- The loader hook of the packer does the old Steam check (`Steam.dll`:
  `SteamStartup`, `SteamIsAppSubscribed(6920)`, `SteamCleanup`).
- The executable uses static TLS (`__declspec(thread)`, `fs:[0x2c]`).
- Content paths are relative to the drive root (`\Content\DX2\...`).
- **Map changes restart the game**: `Ion Launcher.exe DX2MAIN.exe <display>
  "<title>" <map>?-LoadTravel `. The launcher synchronizes with the running
  game through two named mutexes and a process handle and would then start
  the game again. Here the old process ends when the new one starts, so
  `ShellExecuteExA` starts the game directly with the arguments after the
  title (`misc.c`). The state travels in `System/SaveGames/Current Save`.
- The window procedure enables input on `WM_ACTIVATE`: these messages are
  sent (not posted), as on Windows. The game empties its queue while it
  starts; a posted activation was lost at random and the game then ignored
  mouse and keyboard.
- Movies can be skipped with Escape or Return (key up).

## DirectX

Imports beyond the Win32 core: `d3d8.dll!Direct3DCreate8` (SDK version 220,
DirectX 8.1), `dinput8.dll!DirectInput8Create`, `dsound.dll` ordinal 11
(`DirectSoundCreate8`). D3DX is linked statically and calls
`d3d8.dll!DebugSetMute` (cdecl).

`src/host/win/com.c` builds COM objects from method tables (vtables of thunks
in guest memory). `DXH_COM_LOG=1` logs the first call of every method and call
counts every 10 s.

### Direct3D 8 (`d3d8.c`, `d3d8_mtl.m`, `d3d8_shader.c`)

The device is created as HAL with software vertex processing (behavior 0x40),
fullscreen A8R8G8B8 in the resolution of the game's settings, depth D24S8.
The adapter is reported as a GeForce FX 5900 with vertex shaders 1.1 and
pixel shaders 1.4.

`d3d8.c` holds the objects and the state, `d3d8_mtl.m` draws:

- All draws go into an off-screen back buffer of the size the game asked for
  (or into a render target texture). `Present` scales the back buffer into
  the window (aspect kept) and applies the gamma ramp.
- Fullscreen: the guest sees a window of the display mode's size at 0,0;
  on the host it covers the screen (`DXH_D3D_WINDOW=960x720`: a window of
  that size instead). Mouse positions are converted (`user32.m`).
- Vertices: the used range of every stream is copied into per-frame memory
  and read through a vertex descriptor made from the vertex declaration or
  FVF code. Registers without data read defaults.
- Shaders: byte code (vs 1.0/1.1, ps 1.0-1.3) is translated to MSL
  (`d3d8_shader.c`) and compiled at its first draw; pixel shaders once per
  combination of texture types (2D, cube). The game has 42 vertex and 50
  pixel shaders; all translate. The fixed function pipeline is one vertex
  function (transform, no lighting) and one fragment function that evaluates
  up to 4 texture stages from uniforms; fixed and programmable stages can be
  mixed (the shadow volumes are a vertex shader without a pixel shader).
- State: blending, color write mask, depth and stencil test (the shadow
  volumes count in the stencil buffer), depth bias, culling, fill mode,
  viewport, samplers, alpha test, `Clear`.
- Textures are uploaded from guest memory when a locked level is used by a
  draw (A8R8G8B8, X8R8G8B8, 16 bit formats, A8, L8, A8L8, V8U8, Q8W8V8U8,
  DXT1 to DXT5; 2D and cube).

How a frame of a level is built (about 500 to 700 draws): depth and ambient
pass, then per light an additive pass (normal map and a normalization cube
map for N.L, two attenuation textures, light color in c0), for lights with
shadows the stencil shadow volumes first, at the end the surface colors
multiplied in (blend DESTCOLOR, SRCCOLOR).

Debugging:

- `DXH_WIN_SHOT=<dir>`: the back buffer as PNG every `DXH_WIN_SHOT_SECS` s.
- `DXH_D3D_SHADER_DUMP=<dir>`: byte code listings (`<handle>.txt`) and the
  MSL text (`vs<uid>.metal`, `ps<uid>.metal`).
- `DXH_D3D_FRAME_DUMP=<frame>:<dir>[:<n>]`: every draw of that frame with its
  state in `draws.txt`, a snapshot of the target after every n-th draw.
- `DXH_D3D_PS_RETURN="<uid>=<MSL expression>;..."`: replace the result of
  pixel shaders (look at a texture or an intermediate value).

### DirectSound (`dsound.c`)

A software mixer: an AudioQueue asks for 44.1 kHz stereo; its callback mixes
every playing buffer (8/16 bit, mono/stereo, any rate) with volume and pan and
moves the play cursors. Bink streams its sound into a looping buffer; game
sounds are software buffers with volume and frequency control (no 3D
buffers: the game positions sounds itself). The 3D listener and buffer
interfaces accept everything and do nothing. `DXH_DSOUND_DUMP=<file>` writes
the mix, `DXH_DSOUND_MUTE=1` keeps it off the speakers (tests).

### DirectInput (`dinput.c`)

The system mouse: buffered events and state (movement, buttons, wheel) from
the Cocoa events in `user32.m`. The game reads mouse buttons and movement
only through DirectInput (menus too; the position in menus comes from the
window messages). The mouse is captured (cursor hidden, movement not bound to
the screen) while the device is acquired and Direct3D's cursor is hidden.
The keyboard comes through window messages.

## Tests without a person

- `DXH_WIN_BACKGROUND=1`: the window does not take the focus and the game is
  told it is active.
- `DXH_WIN_INPUT="<sec>:<action>,..."`: scripted input (`key`, `down`, `up`,
  `click`, `text`, and for DirectInput `move:<dx>:<dy>`,
  `button:<n>:<0|1>`). A menu click is `click` followed by `button`. The
  third and later program starts read `DXH_WIN_INPUT_<n>`.
- `DXH_PIDFILE=<file>`: every program start writes its process id there (the
  game is a new process after every map change).
- While its window is not active the game waits in `GetMessage` and draws
  nothing; the log says "deactivated" and "GetMessage waits".
- A level directly: `DXH_WIN_CMDLINE_TAIL="M1_Seattle_Acorp_Lab.gmp?-LoadTravel "`
  with `DX2Main.exe` (needs the travel data of an earlier new game).

## German

Steam has the English version only. The German language files (texts,
speech, movies, loading screens) can be put over it; the Steam executable has
no language setting, so `Default.ini` selects them: `Language=det`
(`[Engine.Engine]`), `Language=German` (`[Conversations]`, `[Cadence]`),
`TextFilePath` and `CompiledFiles` on the `german` folders. The path of the
loading screen texts (`AquiredDataText\English`) is fixed in the executable.

The textures with text (menu buttons, HUD labels) are not read from
`Textures\DynamicallyLoaded\<language>`: they are part of the map block files
(`Maps\*.ibd`, uncompressed DXT data). To get the German ones, their pixel
data is replaced inside the block files (same size and format; 21 textures).

## Open

- The 8x8 render targets the game copies every frame (`CopyRects`, probably
  how lit the player is for the AI) are not drawn or read back.
- Fog, fixed function lighting, texture coordinate transforms, volume
  textures, `UpdateTexture`, `GetFrontBuffer`: not implemented (not used up
  to the first level).
- The game's own mouse cursor is not drawn; the system cursor stands in.
- The brightness of the levels was not compared with the original.
- Saving and loading, conversations and later levels were not tested.
