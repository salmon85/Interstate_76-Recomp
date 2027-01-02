# Interstate '76 — Static Recompilation

Static recompilation of **Interstate '76** (Activision, 1997, Windows 95) with
its **Nitro Pack / Nitro Riders** add-on, from the shipping 1998
Nitro-upgraded `I76.EXE` (and its DLLs) to native C, on the
[pcrecomp](https://github.com/sp00nznet/pcrecomp) toolchain and its
`runtime/win32hle` host. No emulator, no Wine.

You bring your own discs or GOG installers: nothing from the game is in this
repository or release downloads, and no generated source either (the lifted C
is written to the gitignored `src/recomp/gen/`).

On first start the executable's built-in importer looks for either:

- the three retail disc images: `I76_CD1.ISO`, `I76_CD2.BIN` + `I76_CD2.CUE`,
  and `Nitro_Pack_for_Interstate76.bin` + `Nitro_Pack_for_Interstate76.cue`
  (CD audio tracks are encoded to MP3), or
- the two GOG installers: `setup_interstate76_2.1.0.17.exe` and
  `setup_interstate76_nitro_pack_2.1.0.17.exe`.

It checks the current directory, the executable's directory and their
`Disc Images`/`discs` subfolders; if any needed source is missing it asks for
the folder/file path. Imported data is stored in
`~/.config/i76-recomp/game` on Linux (`$XDG_CONFIG_HOME/i76-recomp/game` if
`XDG_CONFIG_HOME` is set) or `%APPDATA%\i76-recomp\game` on Windows. Use
`--source DIR` to point at another folder, `--data-dir DIR` to choose another
config root, and `--import` to force a re-import. An existing folder can
still be used directly with `--game DIR`.

## Status

| Stage | State |
|---|---|
| Lift | `I76.EXE` + `I76SHELL.DLL` + `STRLKUP.DLL` + `ZDX5DRAW.DLL` + `ZGLIDE.DLL`: 7,667 functions, 0 lift errors |
| Boot | CRT, CD checks (CD1/CD2 volume labels), DirectDraw 640x480x8, DirectSound, GDI fonts |
| Movies | The opening intro (`INTROF01.SMK`) and credits (`CREDF01.SMK`) play on launch (and mission cutscenes use the same player) through a self-contained Smacker decoder with video, palette updates and packed audio; Esc/Enter/click skips, `I76_SKIP_MOVIES=1` skips all cutscenes for fast scripted tests |
| Display | Widescreen and high-resolution modes (1920x1080, 1920x1200, 1600x900, 1280x720, 1280x800, 1024x768, 640x480) and a Fullscreen On/Off option, selectable from the shell's and the in-game Graphic Detail menus. First start detects the desktop mode, sizes the window to its shape and sets graphics options to high. Hor+ widescreen FOV, scaled/centred HUD with HUD-sprite squeeze, a 2500 m rear-view mirror, and extended visual detail: 1500 m far clip, terrain shape detail x8, terrain/road textures x8, object LOD x8, shadows to 200 m, roads to 1500 m, and ground clutter to 300 m |
| Main menu | The game's own front end runs and draws: logo, OPTIONS / EXIT / TRIP / MELEE |
| OPTIONS + submenus | OPTIONS (the diner slip), TRIP and MELEE submenus draw and take mouse input |
| CD audio | `mciSendCommandA` answered by `src/host/mci.c` on the GOG version's `music/2..17.mp3` (minimp3 decode, with the four-file disc-track remap) or the `I76_CD2.CUE`/`BIN` Red Book image through pcrecomp's `cdda`; menu, mission and return-to-shell tracks play and pause/resume follows the game |
| Shell screens | AUTO MELEE driver entry form (`C024` / `send:C024:6:6`), CHASSIS CONFIGURATION FORM (`CONFIGURE CHASSIS`), PARTS CATALOG, post-mission CAR / VAN INVENTORY + FIELD SALVAGE (Tad's Auto Salvage), BUILD AND REPAIR FORM, and Save/Load Bookmark screens (save writes `savegame.dir` / `save*.cmp`; load restores the saved inventory/salvage state), with the real vehicle data (ABX LEPRECHAUN/GTA, PICARD PINANA, parts, weights) |
| 3D renderer | Default 3D path is the game's Glide renderer: lifted `ZGLIDE.DLL` on a host `glide2x` shim (Glide state, vertex/texture decode, batching, RGB565 LFB composition at the selected render size with 2D HUD/menus/FMVs) with OpenGL/GLES, Vulkan, build-gated Direct3D (Windows) and CPU software backends. The Graphics API setting selects the backend and falls back to software when unavailable |
| 3D in-game | TRIP -> TRAINING (`A01.MSN`, f20=2), TRIP -> NEW TRIP (`T01.MSN` trip mission, f20=2), and AUTO MELEE entry form -> scenario row (112,115) -> ENTER AREA (f20=4) all work. The mission frame loop renders the world and the in-game cockpit (50 CAL MG / BLOXDROPPER, radar, damage panel, gear) at the selected display mode (up to 1920x1080 / 1920x1200), and vanilla controls respond (numeric keypad arrows drive, dedicated arrows glance/look, Space or left mouse fires, WASD keeps its stock bindings) once the opening mission script finishes; `I76_AUTO` recipes in `docs/NOTES.md`. The simulation runs on a fixed 24 Hz physics step with render interpolation (including scripted/cutscene cameras) and 20 Hz AI/effect parity, so 30/60/120/165 FPS settings keep the same physics and AI timing as stock 20 FPS; failing a mission and choosing Resume restarts it cleanly, the B weapon-zoom/binocular mask also works in the widescreen modes without the near ground flickering away to sky, and pressing C plays the CB poetry routine with the hand-with-radio sprite raised in both the 3D cockpit and the 2D dash. The in-game Options Menu (Esc) draws its labels/prices and its rows, Graphic Detail settings and Done/Cancel buttons respond to the mouse in every widescreen mode; closing the pause menu no longer resets fullscreen/API/FPS, and T03 night headlights project soft twin-lobe beams ~200 m down the road instead of a flat white overlay. Render interpolation also smooths over presentation hitches so in-engine cutscene cars do not skip. Guest x87 rounding-mode sync removes the horizontal span seams in the 3D view |
| Campaign, missions | Full 17-trip campaign works end-to-end — TRIP -> NEW TRIP plays T01; mission success returns to post-mission salvage (with the Save Bookmark reminder modal after later trips), opens the BUILD AND REPAIR FORM, and DONE starts the next trip mission (T02 ... T17). The special T12 -> T13 "YOU ARE UNCONSCIOUS" transition is fixed, the T16 CHOOSE YOUR VEHICLE screen starts T17, and finishing T17 rolls the ending credits. Save Bookmark and Load Bookmark work (writes/reads `savegame.dir` + `saveNNN.cmp`). Natural MELEE -> AUTO MELEE -> SCENARIO/INSTANT MELEE opens the entry form (f20=4); the f20=5 promotion is the multiplayer/comm path, not yet verified; see `docs/NOTES.md` |

Scripted headless input for testing (`I76_SKIP_MOVIES=1` skips the launch
intro/credits; without it, press Esc or click once per movie to skip):

```sh
I76_SKIP_MOVIES=1 \
I76_AUTO="2500:move:218:310,3000:click:218:310,4200:move:122:350,4700:click:122:350" \
  ./build/i76 --game game --run --headless --watchdog 7
```

## Display modes

The Graphic Detail menu (in the front end and in the in-game Esc menu) cycles
through `1920x1080`, `1920x1200`, `1600x900`, `1280x720`, `1280x800`,
`1024x768` and `640x480`, and includes a `FULLSCREEN` On/Off toggle. Its
`ADVANCED` row opens a second page with `GRAPHICS API` (`software`, `opengl`,
`vulkan`, plus `direct3d` on Windows), `FPS LIMIT` (`20`, `30`, `60`, `120`,
`165`, `200`) and `BACK`; changes apply live and Done saves them in
`I76PLYR.DEF` (the Fullscreen On/Off state and F11 toggle also persist
immediately). The API selects both the SDL presenter and the Glide 3D
backend, and the FPS limit paces frames; the default is `opengl` at 60 FPS,
and an unavailable backend falls back to OpenGL/software (the Glide path
falls back to its CPU software backend). The Far Visibility Range far clip is
extended from 600 m to 1500 m; terrain shape detail, terrain/road textures,
object LOD, shadows (200 m), roads (1500 m) and ground clutter (300 m) are
raised so distant terrain, mountains, roads and scenery stay detailed.
The physics step is fixed at 24 Hz (the mean stock 20 FPS step) with render
interpolation, input latching and 20 Hz AI decision/effect parity at every
FPS Limit setting; collision sweeps cover the fixed step and repeated
contacts are applied once per step.

On first start (no `I76PLYR.DEF`) the port detects the desktop resolution and
picks the matching mode, sizes the window to the desktop's shape (capped at
1600x1000), and fills the graphics presets with high settings (Visibility
FAR, all texture/cloud options on, Terrain/Object/Shadow detail HIGH, Rear
Mirror HIGH). To test a first-start mode without changing the desktop, set
`I76_RES=1`..`7` (mode index) with `I76PLYR.DEF` absent.

The render surface is capped at 2048x1024, so the 1920x1080 mode renders at
1824x1024 and 1920x1200 renders at 1632x1020; the software path's own 8bpp
stretch blit (and the Glide path's host presenter) fills the display surface.
The default Glide renderer follows the selected mode for 3D, HUD and overlay
output on every backend. Widescreen modes use a Hor+ field of view, and the
HUD is scaled and centred.

## Known issues

- During the first ~20-25 s of mission time the opening mission script polls
  `isKeypress` and locks driving input; scripted key presses sent in that
  window are ignored.
- MULTI MELEE / the entry form's f20=5 network-session start is not yet
  supported (single-player TRAINING, NEW TRIP and AUTO MELEE work via f20=2
  and f20=4).
- The 2048x1024 render-surface cap limits the two largest modes to 1824x1024
  (1920x1080) and 1632x1020 (1920x1200) render sizes. 4K and ultrawide
  resolutions are not offered.

## Outside CD-ROM drives

The game checks drive volume labels at start-up: `I76_CD2` (CD 2) and
`I76_CD1` (CD 1). The host presents two virtual CD-ROM drives, `D:` (label
`I76_CD2`) and `E:` (`I76_CD1`), both backed by the `game/` folder, and
answers `GetLogicalDrives`, `GetDriveTypeA` and `GetVolumeInformationA`
accordingly (`src/host/shims.c`).

CD audio goes through MCI (`mciSendCommandA`), answered by `src/host/mci.c`.
The default source is the game's MP3 music folder (`<game>/music`, falling
back to `<game>/app/music`), decoded with the bundled CC0 minimp3 decoder.
The built-in importer copies the base GOG installer's `music/2..17.mp3` or
encodes the CD2 Red Book tracks to MP3 using the same filenames; the host
remaps engine disc track numbers to files (`3->16`, `15->17`, `16->15`,
`17->3`, identity otherwise) and derives the MCI track table from the file
durations. Do not copy the Nitro Pack installer's music into `game/music`:
those files belong to the separate `nitro.exe` expansion, not this lifted
`I76.EXE` (the disc importer puts Nitro's tracks in `nitro_music/`).
If no complete MP3 set is present, the host falls back to the original CD
audio in the `I76_CD2.CUE`/`I76_CD2.BIN` image (or the path in `I76_CD_CUE`).
`I76_MUSIC=gog|cd|off` forces a source, `I76_MUSIC_DIR` points at another
`music` folder, `I76_MUSIC_LOG=1` logs the resolved track/file playback, and
`I76_MUSIC_DUMP=FILE` writes the mixed 44.1 kHz stereo s16 PCM for tests.

## Building

Prerequisites: a C compiler, CMake + Ninja, Python 3 with `capstone`, `pefile`
and `unicorn`, and SDL2 + SDL2_ttf development packages.

```sh
# 1. the toolkit beside the project (either ../pcrecomp or ./pcrecomp)
git clone https://github.com/sp00nznet/pcrecomp pcrecomp

# 2. game files for analysis (the 1998 Nitro I76.EXE and its modules):
#    I76.EXE, I76SHELL.DLL, STRLKUP.DLL, ZDX5DRAW.DLL, ZGLIDE.DLL, I76.ZFS, I76.ZIX,
#    MISSIONS/, CUTSCENE/, MISS16/, MISS8/, ...; put them in ./game or use
#    --game DIR for testing. End users do not need this: the executable's
#    built-in importer creates the config-dir game data on first start.

# 3. analyse, lift, build
python3 tools/gen/analyse.py game work/analysis
python3 run_lift.py --work work/analysis --out src/recomp/gen
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build

# 4. run (imports on first start, or pass --game DIR)
./build/i76 --source "Disc Images" --run
./build/i76 --game game --run
```

Windows cross-build (mingw-w64 `x86_64-w64-mingw32` plus SDL2 and SDL2_ttf
MinGW development packages extracted into `work/win-deps` or passed with
`-DSDL2_MINGW_DIR=... -DSDL2_TTF_MINGW_DIR=...`):

```sh
cmake -S . -B build_win -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_TOOLCHAIN_FILE=tools/mingw-x86_64.cmake
cmake --build build_win
# copy SDL2.dll, SDL2_ttf.dll and libwinpthread-1.dll beside i76.exe
```

The Linux AppImage is built from `build/i76` with `linuxdeploy`/`appimagetool`
using `packaging/i76.desktop` and `packaging/i76.png`; the Windows zip
contains `i76.exe`, `SDL2.dll`, `SDL2_ttf.dll`, `libwinpthread-1.dll` and this
README.
```

`GEN_OPT` defaults to `-O1` for the lifted C (about 150 fps headless in
TRAINING); use `-DGEN_OPT=-O0` only when debugging, as it drops to ~20 fps.

Options: `--headless`, `--game DIR`, `--data-dir DIR`, `--source DIR`,
`--import`, `--fullscreen`, `--mute`, `--verbose`, `--frames N`,
`--shot FILE.bmp`, `--watchdog SECONDS`.

In a mission, drive with the numeric keypad arrows (8/2/4/6). The dedicated
arrow keys glance/look around, Space or the left mouse button fires, Enter
cycles weapons, `,`/`.` shift gears, Tab reverses and Z is the handbrake;
W/A/S/D keep their stock bindings (radar camera, ignition, etc.). Esc opens
the Options Menu.

## Layout

| path | what |
|---|---|
| `tools/gen/modules.py` | the lifted modules, their fixed bases and builds |
| `tools/gen/analyse.py` | PE analysis, RTTI, disassembly, data code-pointer seeds |
| `run_lift.py` | the multi-module lift driver (pcrecomp `tools/lift/generate.py` + `lift32`) |
| `src/host/loader.c` | maps each module at its base, binds imports to lifted exports, host shims or data |
| `src/host/msvcrt.c` | the MSVCRT.DLL the game imports, answered in C on libc |
| `src/host/mci.c` | the CD-audio MCI device: GOG MP3 tracks (minimp3, disc-order remap) and pcrecomp `cdda` BIN/CUE fallback |
| `third_party/minimp3/` | CC0 single-header MP3 decoder used by `mci.c` (`minimp3_impl.c`) |
| `src/host/shims.c` | virtual CD drives, anetdll shims, misc Win32 gaps |
| `src/host/smack.c` | self-contained Smacker cutscene decoder and smackw32 API shims (video, palette, packed audio, DirectDraw presentation) |
| `src/host/fpu.c` | `recomp_fldcw`: syncs guest x87 rounding mode to host `fesetround` |
| `src/host/keys.c` | SDL key hook: real PS/2 scan codes for keypad keys (vanilla controls) |
| `src/host/engine.c` | Fixed-step physics, render interpolation, 20 Hz AI/effect parity, collision timing/dedupe, detail distances and HUD squeeze |
| `src/host/main.c` | the host program, config-dir import at startup, guest command-line forwarding (`-glide` default), screenshots, frame pump |
| `src/host/importer.c`, `importer.h` | built-in game-data importer: CD ISO9660/BIN/CUE reader, CDDA->MP3 via bundled shine, Inno Setup 5.5.0 reader with bundled LZMA, config-dir source detection and prompts |
| `third_party/lzma/` | public-domain LZMA1/LZMA2 decoder (Inno Setup headers and data chunks) |
| `third_party/shine/` | bundled fixed-point MP3 encoder (CDDA track import) |
| `packaging/` | AppImage desktop entry and generated application icon |
| `src/host/display.c` | resolution mode table/labels, HUD layout rebuild, Hor+ FOV/aspect, first-start detection and high presets, Graphic Detail options (Fullscreen / Graphics API / FPS Limit), persistence and frame pacing |
| `src/host/glide.c` | host `glide2x` shim: Glide state, `GrVertex`/`GrTexInfo` decode, texture conversion/cache, batching, RGB565 LFB lock/unlock and swap/presentation |
| `src/host/glide_backend.h`, `glide_gl.c`, `glide_vk.c`, `glide_d3d.c`, `glide_soft.c` | backend-agnostic Glide render targets: OpenGL/GLES, Vulkan, Windows Direct3D 11, CPU software fallback |
| `tools/patch_gdidc.py` | build-dir 8bpp GDI text patch for pcrecomp `gdidc.c` |
| `tools/patch_screen.py` | build-dir SDL window sizing, live renderer API switching and FPS-limit pacing patch for pcrecomp `screen.c` |
| `tools/patch_user32.py` | build-dir mouse routing patch for pcrecomp `user32.c` so clicks in the full Glide picture reach the game even beyond the guest's 640x480 HWND |

Based on pcrecomp and the port layout of cncr-recomp / ts-recomp.
