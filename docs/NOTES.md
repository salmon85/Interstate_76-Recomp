# Bring-up notes

What the recomp does today and what is known about the road from the main menu
to the campaign. Addresses are the rebased module bases this repo lifts with
(`tools/gen/modules.py`):

| module | base |
|---|---|
| I76.EXE | 0x00400000 |
| I76SHELL.DLL | 0x01000000 |
| STRLKUP.DLL | 0x01400000 |
| ZDX5DRAW.DLL | 0x01800000 |

## What works

- `I76.EXE`, `I76SHELL.DLL`, `STRLKUP.DLL`, `ZDX5DRAW.DLL` lift with 0 errors,
  6,787 functions in one dispatch table.
- MSVCRT answered in `src/host/msvcrt.c`; the rest of the imports answer from
  pcrecomp's `runtime/win32hle`, with host shims for the game's CD checks and
  CD audio.
- CD checks: the game scans the drive letters for volume labels. The host
  presents `D:` as `I76_CD2` and `E:` as `I76_CD1`, both pointing at the
  extracted `game/` folder, and answers `GetLogicalDrives`, `GetDriveTypeA` and
  `GetVolumeInformationA` from those labels.
- CD audio: `mciSendCommandA` is answered in `src/host/mci.c` on pcrecomp's
  `runtime/cdda` from `Disc Images/I76_CD2.CUE`; `MCI_SYSINFO_QUANTITY` has to
  report **2** devices (one per virtual CD drive), `MCI_SYSINFO_NAME` returns
  `cdaudio`, and `MCI_STATUS` has to answer `CURRENT_TRACK`,
  `NUMBER_OF_TRACKS`, `POSITION` per track (TMSF) in a form the game's own
  track-table builder accepts.
- The front end runs: title, main menu, OPTIONS (the Joe's Fish Shack slip),
  TRIP and MELEE submenus. Scripted input in headless mode works
  (`I76_AUTO="ms:move:x:y,ms:click:x:y,ms:key:enter,ms:shot:file.bmp"`), and
  screenshots can be taken with `--shot` or `I76_AUTO`'s `shot` op.
- `I76SHELL.DLL` is attached through `DllMain` by the host loader
  (`i76_attach`) and receives the game's 27-entry services table at
  `[0x1058198]` (`ShellMain` arg 9): entry +0 `0x4B4C10` returns the archive
  handle, +0x14 `0x4B58A0` loads a "shell vehicle" `.vcf` from `I76.ZFS`,
  +0x44 `0x470F90` is the CD check.

## The shell's message protocol

`I76SHELL.DLL` runs its own screen session inside the game's window proc
(`ShellWindowProc` at 0x0101DA10):

- `0xC00E` opens the menu screen; `0xC00F` prepares the vehicle table
  (handler 0x0101E062 -> `sub_01003AC0`), which registers screen proc
  `sub_01003E70`; `0xC022` opens the vehicle-scenario screen
  (handler -> `sub_01016B50`); `0xC017` calls `sub_01018AE0`.
- Screen procedures are registered at `[0x10D219C]` with
  `sub_0101ECA0` / `sub_0101ECB0` ("Register/UnregisterScreenFunction") and
  called from the `ShellMain` loop with
  `(0x10CC53C, &0x10D2178, &0x10D2198, [0x1049BBC])`.
- `sub_01016B50` (0xC022) loads `vppt01.vcf` from the archive through
  services+0x14, then parses `addon\vehscn.vcf` (`sub_01035250`) and
  `addon\vehscn.vsf` (`sub_01035930`). Those two files are written by the
  game on first use of the vehicle screen and are not in a fresh install
  (CD 1 ships `ADDON/DUMMY.TXT` only).
- `sub_01035250` looks up entries with `sub_010337B0(2, [0x10D1DAC])` in the
  vehicle table at `0x10581DC`/`0x10581E0`/`0x10585A0` (block stride 0x8C4,
  name field `"EMPTY"` when free). That table is filled by the `0xC00F`
  chain, which calls `sub_01007310` -> `sub_0102D650`.

## Open issue: TRAINING / NEW TRIP

Clicking TRAINING or NEW TRIP posts the `0xC022` shell message directly; the
`sub_01016B50` screen init then reaches `sub_01035250` with an empty vehicle
table (only `sub_01001A90` ever fills the table's head/tail copies, and it has
no static caller in the shipped DLL — it is reached only by whatever registers
the `0xC00F` load screen). `sub_01035250` dereferences the NULL lookup result
at guest 0x00000000.

Next things to try:

- find how the shipped flow posts `0xC00F` before `0xC022` (the menu screen
  proc `sub_01025A50` posts `0xC022` with wParam `0xC00E` from its item
  handler and unregisters itself); maybe the game is supposed to send a
  command (`0xC004`) to the dialog object at `[0x10CC514]` first, or the
  `vehscn.vcf`/`vehscn.vsf` pair is expected to exist and be created from
  `vppt01.vcf` on a clean save;
- `addon\vehscn.vcf` does not exist in our extraction; the write path is
  around `sub_01035930` / `"Could not save a new van/repair file%d\n"`;
- the shell archive is `I76.ZFS` (`ZFSF` header, 0x24-byte directory entries:
  name[16] + u64 offset + u32 size + u32 stamp + u32 crc) indexed by
  `I76.ZIX` / `I76MAX.ZIX` / `I76MIN.ZIX` text indexes (`1 vppirna1.vcf`).

## The shell screen framework (found by tracing)

The shell has two state variables that gate screen procs:

- `obj = [0x10CC514]` is the shell UI object; `obj+0x10` is a status byte
  (0/1/2) that flips while the shell swaps screens.
- `[0x10D21AC]` = "screen session active" flag and `[0x10D2194]` = screen id
  (0..11, jump table at 0x0101E1C8 in ShellWindowProc: 0 `sub_0100E2E0`,
  1 `sub_010145F0`, 2 `sub_01011CB0`, 3 `sub_01013950`, 4 `sub_01014270`,
  5 `sub_01011FD0`, 6 `sub_0100DAE0`, 7 `sub_0100EB80`, 8/10 `sub_01039960`,
  9 `sub_01007930`, 11 `sub_01012FE0`). When the flag is set, every window
  proc message first runs the screen's tick proc from that table.
- Screen procs live in `[0x10D219C]` (set by `sub_0101ECA0`, cleared by
  `sub_0101ECB0`) and are called from the `ShellMain` loop with
  `( [0x10CC53C], 0x10D2185/0x10D2198, [0x1049BBC] )` where the first arg is
  the command id (`0xC004` = tick).

The shell window protocol (message -> handler arm in ShellWindowProc):

| msg | arm | what it does |
|---|---|---|
| 0xC00E | 0x0101DF00 | main menu: `sub_01025980` registers screen proc `sub_01025A50` |
| 0xC00F | 0x0101E062 | `sub_01003AC0` -> registers `sub_01003E70` (vehicle/vehscn screen proc) |
| 0xC015 | 0x0101E15A | `sub_01023FC0` -> registers `sub_010246E0` (sets session=1/screen=1) |
| 0xC017 | 0x0101E0A8 | `sub_01018AE0` -> registers `sub_01018E90` (posts C00F) |
| 0xC01E | 0x0101E082 | `sub_01002750` (new vehicle scenario: resets table, loads `vehscn.vcf`, posts C015) |
| 0xC022 | 0x0101DF2B | `sub_01016B50` (vehscn screen init: loads `vppt01.vcf`, `addon\vehscn.vcf/.vsf`) |
| 0xC024 | 0x0101E0... | (see 0x101E1C8 table / 0x101E1F8 byte table) |

Click TRAINING/NEW TRIP on the main menu (screen proc `sub_01025A50`):
the menu item handler sets `[0x10D217C] = -1`, builds the "next screen"
message = 0xC022, posts it with `wParam = 0xC00E`, unregisters itself, and
the window proc then calls `sub_01016B50` with the session flag still 0.

### I76_SESSION=1 experiment (gets past the crash)

If the host sets `[0x10D21AC]=1` and `[0x10D2194]=1` just before the 0xC022
message is dispatched (env `I76_SESSION=1`), ShellWindowProc runs the screen-1
tick (`sub_010145F0`, which calls `sub_010147A0` -> 16x `sub_01007310` ->
`sub_0102D650`, filling the *working* vehicle arrays 0x104F860/0x104F87C)
before `sub_01016B50`, and the NULL lookup crash disappears. The shell then
shows a "Save Bookmark" form screen (`SCENE 1.` name box, SAVE/CANCEL at
~347,427 / ~418,428) and tries `fopen("savegame.dir","rb")` (not found).
Clicks and keys on that form don't register yet - that's the next lead.

Notes on the vehicle data structures:
- `0x10581D8` .. `0x10C5AF8`: 200 blocks of 0x8C4 bytes, one per language
  index (`[0x10C5AD8+0x38]`), block+0 = count (`0x10581DC` for index 0),
  entries follow (stride 0x20 at +8, 0x1E at ..., "EMPTY" = free slot).
- Only `sub_01001A90` writes the block (commits the working arrays);
  `sub_01002130` loads block -> working arrays (`0x104F860`/`0x104F87C`,
  count at `[0x10CC4F8]`); `sub_0102D650`/`sub_0102C850` register entries in
  the working arrays (via `sub_01007310`).
- `sub_01001A90` has no static reference in I76SHELL.DLL; calling it early
  crashes in `sub_01002DB0` (the working arrays must be filled first).
- `sub_01003E70` only acts when `[0x10CC514]+0x10 == 1` and switches on the
  hovered-widget index from `sub_01027BA0` (0..11); with no hover it bails.
- The vehicle tables live in `I76.ZFS` (`ZFSF` v1: 0x20 byte header, then
  0x24-byte entries `name[16] + u32 offset + u32 size + u32 aux + u32 stamp +
  u32 crc` per 100-entry directory block; `vppirna1.vcf` = a stock car
  ("Jade's Car"), `vppt01.vcf` = "Stock (Orange)" template).

## Host notes

- Debug hooks: `i76_dbg()` (host) is called from three injected lines in
  `src/recomp/gen/recomp_shell_0100_0.c` / `_0102_0.c` (`proc1` = screen proc
  `sub_01025A50`, `proc2`/`proc22` = `sub_01003E70`); re-lifting removes
  them. `--` envs: `I76_MSGS` (message trace + post/send), `I76_DBG`
  (screen proc / status / working-count transitions), `I76_SESSION` (the
  0xC022 session shim), `I76_INIT_A90` (experimental early `sub_01001A90`
  call), `I76_PRE_C00F` (experimental 0xC00F drive). `I76_AUTO` also has a
  `send:MSG:W` op that calls SendMessage on the game window.

- msvcrt `fopen` of a missing file logs `[msvcrt] fopen "x" (rb): not found`
  (unconditional).
- `I76_MSGS=1` logs every message delivered to a window proc via
  `hle_proc_hook`; `--verbose` also prints the shell's own `0xC0xx` messages.
- `hle_filetrace` is pcrecomp's own CreateFileA/FindFirstFileA trace
  (`HLE_FILETRACE=1`); the game also opens files through msvcrt.
- `-no-pie -rdynamic` + `backtrace` in the fault handler gives host addresses
  for `addr2line -e build/i76 -f -C`.
