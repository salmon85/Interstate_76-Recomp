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
table (count `[0x10581DC]` = 0), and `sub_010337B0(2, [0x10D1DAC])` returns
NULL, so the caller dereferences it at guest 0x00000000.

### sub_01016C80: the missing function (was unlifted)

The shipped `I76SHELL.DLL` has a screen proc at **0x01016C80** that the PE
analysis could not see: it has no static caller and no data pointer anywhere
in the image (the only reference is its own `push 0x10016C80` unregister call
at 0x01016E9E). It is listed in `tools/gen/extra_seeds.json` and injected by
`run_lift.py` (also in `work/analysis/shell/run_seeds.json` locally).

What it does (tick cmd `0xC004` on its first line):

1. builds a name-entry dialog (creates a control with `sub_01015680`, draws
   via `sub_01038A70`, reads text with `sub_0101C7B0`),
2. `sub_01017290` reads `I76DFLT.DEF` (player name defaults),
3. loops on `sub_0101C7B0(&buf,...)` while `buf[0] == [0x10CCA6C]` (0) -- it
   waits for a non-empty name in the edit field; the UI is not drawn to the
   640x480 front buffer in this state, but **keyboard input still reaches it**
   (`I76_AUTO` `key:a` etc.),
4. on Enter: `sub_01017360`, copies the two names into `0x10C5AE0` /
   `0x10C5B04`, `sub_01017050` (save player name -> `I76PLYR.DEF`),
   `sub_010177E0`, `sub_01017300` (creates `I76DFLT.DEF` / `I76CODE.DEF` when
   missing -- the files now exist in `game/`),
5. **`call 0x01001A90`** (the only call to it in the whole DLL) -- the
   "commit working vehicle table into the per-language block" routine,
6. posts message `0xC010` or `0xC020` (wParam `0xC022`; chosen by
   `[0x10D21BC]`) and unregisters itself (`sub_0101ECB0(0x1016C80)`).

Run: `I76_CALL_C80=1` (host calls `sub_01016C80` with
`{ [0x10CC53C], 0x10D2198, 0x10D2178, 0xC004 }` when `0xC022` arrives with an
empty table) then type letters + Enter. Result: the dialog runs, player files
are written (`I76PLYR.DEF` gets the typed name), then `sub_01001A90` crashes
in `sub_01002DB0` at guest 0x0000000C: it looks for a record with type 2 in
the *working* arrays (`0x104F860`/`0x104F87C`, count `[0x10CC4F8]` = 0) and
finds nothing (`sub_01001A90` first calls `sub_01002130` = load block ->
working arrays, and the block is empty too).

So the state machine circularity is: `sub_01001A90` (save working arrays ->
block) needs working arrays filled, which needs `sub_0102D650`/`sub_0102C850`
(register vehicle), whose callers are `sub_01003E70` (0xC00F screen proc, only
runs when `[0x10CC514]+0x10 == 1` and a widget is hovered), `sub_01007310`
(reads globals `0x105209C..0x10520AC` + flag `0x10520B8`; they stay 0 unless
something fills them) and the trio `sub_0100442C` / `sub_010044CD` /
`sub_0100451B`. The 0xC00F chain (`0xC017` -> `sub_01018AE0` ->
`sub_01018E90` posts `0xC00F` -> `sub_01003AC0` registers `sub_01003E70`) is
the missing link.

### After the msvcrt scanf fix (i76.zix parses)

**strncpy fix (the other half):** `m_strncpy` was `memmove(d, s, n)` — no stop at
the terminator and no zero padding. `sub_0046FFC0(name)` does
`strncpy(buf, name, 16); _strlwr(buf)` and then bsearches the pack db on all
16 bytes, so the key tail was stack junk and the lookup failed whenever the
stack slot was dirty (the shell's own call path), while the host probe path
happened to have zeros there. With `m_strncpy` doing real strncpy, the shell's
`services+0x14(0x10581A0, "vppa01.vcf", 0)` call returns success and the block
really fills: **count 12** (`vppa01.vcf`), names populated, `sub_01035250`
gets past the `sub_010337B0` lookups. Next crash is a game-side one:
`sub_00448940` (strncpy with arg 0x00B2302D as the source) from
`sub_004A45C0(1)` <- `sub_00463120` <- `sub_00461B80` <- `sub_00402B30` —
the sound/music start during the front end, right after the shell screen
change (a new, later problem).

`do_scanf` wrote numeric conversions to the vararg slot instead of the pointer
the slot held (`MEM32(args) = v` instead of `MEM32(MEM32(args)) = v`), so the
count of `i76.zix` was never stored and `sub_004B23E0` parsed 0 files; also
`m_qsort` was an insertion sort, hopeless for the 23k-entry pack db. Both fixed
in `src/host/msvcrt.c` (iterative median-of-three quicksort calling the guest
comparator).

Now at startup: archive listing 6200 entries, pack database 23507 records
(`hl1.m16`, `3x1.vqm`, ...; record: 16-byte key + `+0x10` pack idx + `+0x14`
offset + `+0x18` size). The vehicle service `services+0x14(0x10581A0, "vppa01.vcf", 0)`
returns with the shell block filled: count 4 for `vppa01.vcf` (3 for
`vppirna1.vcf`), entries field0 = 2,3,4, name slots still **empty**, and
`block+0x820` = "vppirnha.vdf". `sub_01002130` then copies it to the working
arrays (work 3/4).

TRAINING still faults in `sub_01035250` at the `sub_010337B0(2, 0x10D1DAC)`
lookup because the entry *names* are empty, so the name match against the list
never succeeds. Next: find who fills the block name slots (the VCF record's
name strings as `sub_0102C850` receives them from `sub_0102D650`).

**rand()**: `m_rand` returned the libc 31-bit `rand()`. The game scales `rand()` by
1/32767 (`fmul 3.05185e-5 * 5.0`) to pick one of 5 sound-name table entries; with
libc values the index overflowed and `sub_004A45C0` computed a garbage string
pointer (`sub_00448940` strncpy fault). Now `m_rand`/`m_srand` implement the
MSVCRT LCG (state = state*214013+2531011, result = (state>>16)&0x7FFF). With the
fix the TRAINING click no longer faults: the shell closes its screen, the game
opens `giddi\mouse.std` / `giddi\keyboard.std` (not found -> fine), then the
picture stays black and the main loop sits in `sub_00447D20` (a free-list /
allocator walker over 0x531B40..0x531CF4, last import HeapSize) - ~169 frames
then no progress. That allocator loop is the next thing to look at.

### The "pack database" the VCF load needs (game side)

`sub_0046FFC0(name)` = find record by name: 16-byte lowercase key -> bsearch in
the pack database `[0x58D91C]` / count `[0x58D928]` with comparator
`sub_00470CA0` (compares 16 bytes). The database is built by `sub_00470660`:
it scans the game's "archive listing" `[0x5DACC8]` (entries 0x30 bytes, count
`[0x5DACCC]`) for `*.pix` via `sub_004B2AC0` and registers the pack contents
(`BWD2` = 0x500328 record tag) into the db.

At runtime (host probe `I76_LOAD_VPP` prints both tables):
`pack database: count=0`, `archive listing: count=86` with mission names
(`m10.msn`, `a01.ter`, ... i.e. the `missions` entries of I76MAX.ZIX).
`sub_00471250` is the game's "load index + build pack db" routine: it checks
CD drives (`I76_CD`), calls `sub_004B23E0("i76.zix")` (the .ZIX parser that
fills the listing table; `I76.ZIX` has 6116 entries in `i76.zfs`), then
`sub_00470660`. It is called from `sub_00402B30` at 0x402FF7. gdb shows that
inside `sub_00471250`, right after `sub_00470660` returns, the listing is
already the 86-entry missions list and the db is empty (the .ZIX parser opens
`i76.zix` fine - `[msvcrt] fopen "i76.zix" -> I76.ZIX`). So the listing seen
by the pack-db scan is wrong (missions, not the root archive), which leaves
the db empty and makes the vehicle load fail. That listing/`i76.zix` parse is
the next thing to fix.

### The empty "vehicle scenario" block: where the data should come from
The per-language struct at `0x10581A0 + lang*0x8C4` (lang from `[[0x10C5AD8]+0x38]`)
holds the shell's vehicle scenario: `+0x38` occupied flag, `+0x3C` entry count,
`+0x40` entries (0x20 each: field0 = type), `+0x400` names (0x1E each),
`+0x784..` extra int arrays. `sub_01002130` copies it into the working arrays
(`0x104F860`, count `0x10CC4F8`). **Only reads of `+0x3C` exist anywhere in the
DLL, so on our run the count stays 0** and `sub_010337B0` always returns NULL.

The intended filler is `sub_01001A90` (called from the name dialog
`sub_01016C80`): `services+0` then `services+0x14(0x10581A0, "vppirna1.vcf", 0)`
(that is game `sub_004B58A0`), then `sub_01002130`. Host experiment
`I76_LOAD_VPP=<ms>` calls that same service from `i76_pump` and prints the
block: **the service returns 0 and nothing is parsed** (no file is opened at
all). `sub_004B58A0` starts with `sub_004AD8C0(0x10581A0, &buf)` ->
`sub_004B41E0`; if it returns 0 the whole load is abandoned (path at
0x4B58CE). So the game-side VCF load refuses because the shell struct handed
to it is empty — the remaining unknown is the fields `sub_004B41E0` wants.

`services+0x14` (game 0x004B58A0) reads the VCF into a shell struct through
`sub_00409726` (StrLookup) + `sub_0042D5D0`; its callers inside the game are
the message handlers, so the real init is: game -> shell 0xC01E
(`sub_01002750`, per-language `vehscn.vcf`) or the name dialog.

`sub_01016A20` (the TRAINING menu item handler) is the direct caller for the
crash: it resets the language to 0, calls
`services+0x14(0x10581A0, "vppa01.vcf")` (the training vehicle template, in
I76.ZIX/I76.ZFS), then `sub_01034F70`, then `sub_01035250("addon\\vehscn.vcf")`
which does the lookups in the still-empty block and faults, then would write
`addon\\vehscn.vsf` and start mission `a01.msn`. So TRAINING segfaults because
that service call returns 0. Game-side `sub_004B58A0` bails at 0x4B58CE when
`sub_004AD8C0(arg2)` is 0, and `sub_004AD8C0` -> `sub_004B41E0` returns 1 only
for the literal name `"null"` (`_strnicmp(p,"null",4)`) or when its database
lookup (`sub_0046FFC0`/`sub_0046FEE0`/`sub_004B3DB0` on `"0x500328"`) finds a
record; with `"vppirna1.vcf"`/`"vppa01.vcf"` it returned 0 without opening any
file. That database lookup is where to dig next.

### Other things learned

- Clicking LOAD BOOKMARK (285,350) works: the menu sets session=1 / screen=11
  (`sub_01012FE0`) and shows the "Load Bookmark" slip (`NO GAMES AVAILABLE`).
- Screen 1 (`sub_010145F0`) is the "Save Bookmark" screen (Joe's Fish Shack
  order slip: DARLA / Table No 13 / 1 guest / 7/4 / `SCENE 1.` + ruled list).
- `TRAINING` click goes `sub_01025A50` -> `sub_01016A20` -> `sub_01035250`
  (same empty-table crash).
- `I76PLYR.DEF` is 96 bytes: name fields at +2/+6 (`dara`), rest controls.
  `I76DFLT.DEF` 20 bytes, `I76CODE.DEF` 54 bytes (written by the dialog).
- Strings around 0x10431xx (`Carcnfg.cpp`): `vehA%s%d%s`, `%s\\%s`,
  `vehscn.vcf` / `vehscn.vsf` / `reconfig.spc`,
  `"All vehicle slots are used ! Overwriting previous vehicle"`,
  `Interstate '76 Gold Edition`.
- `sub_010337B0(key, list)` searches the per-language block for a record of
  that slot number and then matches against the list; types 2/3/4 use lists
  `[0x10D1DAC]` / `[0x10D1DC0]` / `[0x10D1DBC]`, all created (empty) by
  `sub_01034F70`.
- `sub_010147A0` (called from screen 1) opens the modal UI (`sub_0101C7B0`)
  before its 16 `sub_01007310` calls; calling it directly blocks in the
  dialog.

### The 0xC00F screen is the BUILD AND REPAIR FORM (interactive!)

Sending `0xC00F` (`send:0xC00F:0` in `I76_AUTO`) opens the shell's vehicle
screen: the Joe's Fish Shack **BUILD AND REPAIR FORM** (VEHICLE: ___, PARTS
Engine/Suspension/Brakes/Tire FR/FL/RR/RL, WEAPONS (Hand .45 CAL), SPECIAL 1-3
EMPTY, DEFENSE armor/chassis 0.0, REPAIR ORDER, `FIELD SALVAGE` /
`DONE` / `SAVE BOOKMARK` buttons at (240,459) / (400,459) / (560,459)).

- `DONE` with an empty vehicle pops the modal "CAN'T GET VERY FAR WITHOUT AN
  ENGINE" dialog (OK button at ~(320,265)).
- Clicking the arrow tab at the right of a PARTS row (~(258,y)) calls
  `sub_01003E70` -> `sub_0100A910` -> `sub_010094C0`, which crashes at guest
  0x00000004 (edi=0) — the part picker's data is NULL.
- The shell UI waits for clicks by polling `GetAsyncKeyState` / `GetCursorPos`
  without pumping messages, so the host shims for those two imports now run
  `i76_auto_tick()` first; otherwise a scripted `click` (which posts the
  button-up 80 ms after the down) deadlocks the scripted-input queue. The
  `GetAsyncKeyState` shim also reports bit 0 ("pressed since last call") as
  Windows does.
- The shell archive is `I76.ZFS` (`ZFSF` header, 0x24-byte directory entries:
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

- Debug hooks: `i76_dbg()` (host) is called from lines that `run_lift.py`'s
  `PATCHES` emits (survive a re-lift; silent unless `I76_DBG=1`): proc1 =
  parse callback `sub_01001800`, proc2 = `sub_0102D650` (add shell vehicle),
  proc3 = `sub_01007310`, proc4 = `sub_01001A90`, proc5 = `sub_010147A0`,
  proc6 = `sub_010145F0` (screen 1), proc7 = `sub_01003E70` (0xC00F screen
  proc). Envs: `I76_MSGS` (message trace + `PostMessageA`/`SendMessageA`),
  `I76_DBG` (screen proc / status / working-count transitions + fault-time
  glue dump), `I76_SESSION` (0xC022 session shim: flag=1/screen=1),
  `I76_CALL_C80` (call the unlifted dialog `sub_01016C80` on 0xC022),
  `I76_PRE_VEH` (call `sub_010147A0`), `I76_INIT_A90`, `I76_PRE_C00F`,
  `I76_MAKE_VEH`. `I76_AUTO` has a `send:MSG:W` op (SendMessage on the game
  window) and `key:NAME`.

- msvcrt `fopen` of a missing file logs `[msvcrt] fopen "x" (rb): not found`
  (unconditional).
- `I76_MSGS=1` logs every message delivered to a window proc via
  `hle_proc_hook`; `--verbose` also prints the shell's own `0xC0xx` messages.
- `hle_filetrace` is pcrecomp's own CreateFileA/FindFirstFileA trace
  (`HLE_FILETRACE=1`); the game also opens files through msvcrt.
- `-no-pie -rdynamic` + `backtrace` in the fault handler gives host addresses
  for `addr2line -e build/i76 -f -C`.
