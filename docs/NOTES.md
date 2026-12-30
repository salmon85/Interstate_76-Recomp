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

## Host notes

- msvcrt `fopen` of a missing file logs `[msvcrt] fopen "x" (rb): not found`
  (unconditional).
- `I76_MSGS=1` logs every message delivered to a window proc via
  `hle_proc_hook`; `--verbose` also prints the shell's own `0xC0xx` messages.
- `hle_filetrace` is pcrecomp's own CreateFileA/FindFirstFileA trace
  (`HLE_FILETRACE=1`); the game also opens files through msvcrt.
- `-no-pie -rdynamic` + `backtrace` in the fault handler gives host addresses
  for `addr2line -e build/i76 -f -C`.
