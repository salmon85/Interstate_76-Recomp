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
| ZGLIDE.DLL | 0x01C00000 |

## What works

- `I76.EXE`, `I76SHELL.DLL`, `STRLKUP.DLL`, `ZDX5DRAW.DLL` and `ZGLIDE.DLL`
  lift with 0 errors, 7,667 functions in one dispatch table.
- MSVCRT answered in `src/host/msvcrt.c`; the rest of the imports answer from
  pcrecomp's `runtime/win32hle`, with host shims for the game's CD checks and
  CD audio.
- CD checks: the game scans the drive letters for volume labels. The host
  presents `D:` as `I76_CD2` and `E:` as `I76_CD1`, both pointing at the
  extracted `game/` folder, and answers `GetLogicalDrives`, `GetDriveTypeA` and
  `GetVolumeInformationA` from those labels.
- CD audio: `mciSendCommandA` is answered in `src/host/mci.c` from the GOG
  installer's `music/2..17.mp3` (minimp3 decode with the GOG disc-track remap)
  or pcrecomp's `runtime/cdda` on `Disc Images/I76_CD2.CUE`;
  `MCI_SYSINFO_QUANTITY` reports **2** devices (one per virtual CD drive),
  `MCI_SYSINFO_NAME` returns `cdaudio`, and `MCI_STATUS` answers
  `CURRENT_TRACK`, `NUMBER_OF_TRACKS` and `POSITION` per track (TMSF) in the
  form the game's own track-table builder accepts.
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

## The mission-start path (shell exit code in `[0x5DCEA0]`)

`sub_01016A20` (the TRAINING item, menu cmd 12 at 0x01026084) sets
`[0x10D217C] = -1`, fills the request block (`[0x10D2170]+0x5D = "a01.msn"`)
and `block+0x29 = "vehscn.vcf"`, sets the local exit state `[esp+0x7C] = 5`,
posts `0xC010` and unregisters itself. The `0xC010` arm (`sub_0101E0E9`):
`[0x10D217C] > 1`? no (`-1`); `services+0x44(0)` = game `sub_00470F90`, the CD
check — it returns **1** with the CD present (label found + CD audio start +
`int12f01.smk` played), so the arm goes straight to `PostQuitMessage(0xC001)`.
The alternative (`0`) is the modal "SUGAR, PUT DISC 2 IN NOW" box
(`sub_0100BAD0`, OK/CANCEL at ~(271,259)/(367,259)) — that is the missing-CD
path, not ours.

`ShellMain`'s exit state machine (`0x0101EAC9`): if `[0x5DCEA0] == 2` it
evaluates the local state (`== 1`: the save-bookmark path) and `sprintf`s
`t%2.2d.msn` into the request; otherwise if `[0x10D2174] == 0` (the form is
not active) it goes to `0x0101EB52` and **if `[0x5DCEA0]` is 0 or 1 it
becomes 2**. It never produces 5.

The game's switch at `0x004024DE`: `5` = mission start (`452D30(1)` ->
`[0x541030]=1`, `452DB0(request)`), `2` / `4` = copy `block+0x29` to
`0x5DD370`, `3` = copy + `401270(1)` (`[0x501818]=1`), default = nothing.
After the shell returns, the main loop runs the init block, and the state-5
loop (`0x40398F`) only runs the mission when `[0x541030] != 0`; otherwise it
sits in `0x40402F` polling messages (the black screen). So a TRAINING exit
with `[0x5DCEA0] = 2` dead-ends.

**The only writer of 5** in the whole shell is `sub_01028610` (the screen
proc that `sub_01027F20` installs, both at `0x01028662`/`0x01028C31`); those
are reached only by the `0xC021`/`0xC024`/`0xC026` message arms, which the
`0xC00F` BUILD AND REPAIR FORM (`sub_01003E70`) posts (0x01004345 /
0x010051A6 / 0x010044FB). `sub_01028610` also fills the rest of the request
block (+0x0E, +0x2E, +0x5D, +0x94 ...); the game never fills request+8/+0xC.
So the open question remains whether the shipped TRAINING button really goes
through the form, or whether the 2/3 exit path is the single-player one.

Bring-up knob: `I76_FORCE_F20=n` (host `i76_env_int`, patch at 0x0101EB52)
overrides the exit code the shell reports. Forced values so far:
- `2` (natural result): game case 2 copies `vehscn.vcf`, sits black in state
  5 (`[0x541030] == 0`).
- `3`: case 3 -> `401270(1)` -> `_splitpath("vehscn.vcf")` ->
  `fopen("MULTICAR.def")` (not found), then still black in state 5.
- `5`: case 5 -> `452D30(1)` -> `452DB0(request)` -> at 0x4032DE
  `452D40(request+8, request+0xC)` = `(0, 0)` -> `454090`, the anetdll
  session layer. `dpEnumGroups` is called with `h=0` and its **return value
  is ignored**: the loop waits for the callback `0x4554E0` to set
  `[0x541060]`. With anetdll stubbed as "no transports" that never happens.

### anetdll is __cdecl, and the host session shims

Host bugs found on the `I76_FORCE_F20=5` path (`src/host/shims.c`):

1. **anetdll exports are cdecl.** The game's own code pops the arguments
   (`call edi; add esp, 0x18`), so the stubs must pop only the RECOMP_ICALL
   return slot (`RET(err, 0)`), not their arguments. The old `a_fail_N`
   stubs popped both, drifting the guest stack by ~0x10 per net call until
   `sub_00454090` ran off the stack top (`signal 10 ... 0x10C70008`).
2. **GetTickCount must be small.** The game's clock is a float32 of
   seconds-since-boot (`GetTickCount() * 0.001`): with days of host uptime
   the float's 62 ms granularity made all per-frame deltas 0 (`[0x5A7E74]`
   frozen, `sub_00452F20`'s 5 s session timer never expired). The host now
   answers `GetTickCount`/`timeGetTime` with ms since its own first call.
3. The anetdll stubs now emulate a local session: `dpEnumGroups` invokes
   the callback with a group id (1), `dpEnumPlayers`/`dpEnumGroupPlayers`
   enumerate player id 2, `dpGetPlayerName` writes "Player", `dpReceive`
   returns `DPERR_NOMESSAGES`. With that the session lobby proceeds:
   `454090` returns, the 5 s timer expires, the join path (`0x4531A8`)
   runs, and then `456100(404C40(0), ...)` is called. `404C40` does
   `_splitpath(0x5DD370)` and returns the first 8 characters as two dwords;
   `456100` stores that pair in the local player's slot (`454750(0, a, b, 0)`
   -> `0x541070` slot 0, word 0 = "me") and `451180(0)` loads the vehicle
   file from the pair (`4AD640` + `4AD6F0`, else "cannot load vehicle %s",
   or `4572B0` -> "cannot create entity - The world is full!").

`0x5DD370` is only filled for `[0x5DCEA0] == 5`: `sprintf(0x5DD370, "%s%s",
   request+0x4E, ".vcf")` — the vehicle's file base name, which the real
   shell scenario screen (`sub_01028610`) writes into the request
   (`+0x0E`, `+0x2E`, `+0x4E`, `+0x5D`, `+0x94` ...). With a forced 5 but an
   otherwise empty request the name is "" and `451180` returns 0 ->
   `456100` faults at guest 0x40 (`fld [eax+0x40]`).

Experiment: `I76_FORCE_F20=5 I76_FORCE_VEH=vppirna1` (host `i76_seed_request`
writes the vehicle base name into `[0x10D2170]+0x4E` at the same hook) lets
`451180` load the vehicle pair (`vppi`/`rna1`, guest `0x69707076`/`0x31616E72`)
and the game runs on into the real mission code: next fault is in
`sub_00417B60` at guest 0x74 (`MEM32(eax + edi*8 + 0x6C)` walk of the entity
list, `eax=0x11049D04`, `edi=0`), from `sub_0040F1E0` <- `sub_00420D30` <-
`sub_00412830`. The rest of the request block is still empty there, so this
is likely a downstream symptom of the fabricated request rather than a new
host bug; the real flow to aim for is the shell's `0xC00F` form ->
`sub_01028610` filling the whole request and setting 5 itself.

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
  `I76_MAKE_VEH`, `I76_FORCE_F20` (override the shell exit code in
  `[0x5DCEA0]` at 0x0101EB52; see the mission-start section) and
  `I76_FORCE_VEH` (write that vehicle base name into the request block's
  +0x4E at the same hook). `I76_AUTO` has a `send:MSG:W` op (SendMessage on
  the game window), `key:NAME` and `stat:N` (write `[ui+0x10] = N`); env
  `I76_WIDGETS` dumps the active screen's widget table.  Movie knobs:
  `I76_SKIP_MOVIES=1` skips all cutscene movies; `I76_MOVIE_TRACE=1` logs
  SmackOpen/SmackClose/each decoded frame.
- Hooks 30-54 (silent unless `I76_DBG=1`): 30-34 the `0xC010` arm
  (`[0x10D217C]`, the `services+0x44` CD check result, the `sub_0100BAD0`
  dialog, the quit/post arms), 35-36 the exit machine and the TRAINING menu
  item, 37-38 the game's `[0x5DCEA0]` switch and `sub_00470F90`'s return,
  40-44 `sub_00452F20`'s session timer path and `sub_0049C920`'s clock,
  48-51/54 `sub_00451180`'s player-vehicle lookup, 52-53 the session
  callbacks and `454C10`'s `dpGetPlayerName`, 55 `sub_00417B60`'s list
  walker.

- msvcrt `fopen` of a missing file logs `[msvcrt] fopen "x" (rb): not found`
  (unconditional).
- `I76_MSGS=1` logs every message delivered to a window proc via
  `hle_proc_hook`; `--verbose` also prints the shell's own `0xC0xx` messages.
- `hle_filetrace` is pcrecomp's own CreateFileA/FindFirstFileA trace
  (`HLE_FILETRACE=1`); the game also opens files through msvcrt.
- `-no-pie -rdynamic` + `backtrace` in the fault handler gives host addresses
  for `addr2line -e build/i76 -f -C`.

## The shell's UI screen framework (widgets, status, click dispatch)

ShellMain's message loop drives every screen through one "screen proc" pointer
in `[0x10D219C]` and one ui-object pointer in `[0x10CC514]`. The proc is called
as `proc(ui_related, 0x10D2198, 0x10D2178, code)`:

- `code == 0xC002` at the bottom of every loop iteration (the *tick* call,
  built at `0x0101EAA5`).
- `code == [0x1049BBC]` (initially `0xC004`) on the *command* call at
  `0x0101EA27`. The command call only happens when `[0x10D21A0]` is 0; that
  path is what processes widget clicks.

`sub_01003E70` (the 0xC00F form proc) dispatches on the command code, then:

1. `sub_01027BA0([0x10520B8], [ui+0x2c], [ui+0x30])` -> hovered widget id
   (`-1` if none). Widget table: `[table]` = NULL, `[table+4]` = count,
   `[table+8]` = array of pointers; each widget struct: `[+0]` = id,
   `[+8]/[+C]` = x_lo/x_hi (strict), `[+10]/[+14]` = y_lo/y_hi.
2. `sub_0101FB10(ui)` returns `[ui+0x10]` -- the page's *status*. It must be
   `1` (the active page) for the switch on the widget id (0..11) to run;
   `sub_010092D0` is the page switcher (old page -> 2, new page -> 1).
   Sending `0xC00F` straight from the main menu leaves status 0, so every
   click is silently dropped.
3. The widget ids of the 0xC00F form (table dumped with `I76_WIDGETS=1`):
   0 = left panel, 1 = PARTS selector arrows, 3 = WEAPONS panel,
   4 = REPAIR ORDER (450-616, 48-263), 5 = PARTS panel (106-265, 353-436),
   6 = FIELD SALVAGE (9-148, 451-468), 7 = DONE (170-309, 451-468),
   9 = SAVE BOOKMARK (330-469, 451-468), 11 = SELECT REPAIRS.

With status forced to 1 via the new `I76_AUTO` op `stat:1` (sets
`[ui+0x10]`), clicking the Engine row's arrow (258,48) reaches the
parts-picker path `sub_01003E70` -> `sub_0100A910` -> `sub_010094C0` and
faults at guest 0x4: `sub_010094C0` was called with
`arg3 = [0x10D1DBC]` = NULL, and at `0x010096B6` it does `MEM32(edi + 4)`
(edi = arg3). `0x10D1DBC` is the shell's "current parts/vehicle list" global
(set by the vehicle-list screens, never populated when the form is opened
directly: `[0x10581DC]` vehicle table count is 0 and the PARTS arrow widgets
have empty rects).

ShellMain startup screen dispatch (before the message loop, `0x0101E4xx`):
`[esp+0x7C]` is the game state passed as arg11; `strcmp(request+0x5D,
"a01.msn") == 0` also resumes at the main menu. Otherwise `block->f20`
selects the resume screen: 2 -> switch on `[esp+0x7C]` (2 -> C00E, 8 -> C01E,
1 -> C008/C017/C01E); 4 -> `sub_01027C80` + C024 (`sub_01027F20` -> f20=3 +
screen `sub_01028610`); 3 -> `sub_01027C80` + C025 (`sub_0103F830`);
5 -> `sub_01027C80` + C025. Message table: C024 -> `0x0101E03B`,
C025 -> `0x0101DFFA`, C026 -> `0x0101E01A`, C021 -> `0x0101DFD3`.

New debug knobs: `I76_AUTO` op `stat:N` (write `[ui+0x10] = N`) and env
`I76_WIDGETS` (dump the current widget table once whenever it changes).
The forced-5 run with `I76_FORCE_VEH` reaches the mission frame loop
(`0x403DDF call 40A320`) and dies in `sub_00417B60` at guest 0x74: the
linked list at `[world+0x9CF0]` is empty (`proc55` shows the recursive walker
entering with `a2=0x11049D00`, `a3=1`; `[0x11049D00]` == 0 -> `eax=0`,
`MEM32(eax + edi*8 + 0x6C)` = guest 0x74) -- a downstream symptom of the
still-empty request block.

## The menu TRIP flyout, C022 (NEW TRIP) and the ShellMain state slot

Main menu item TRIP (219,309) opens a flyout; the items are TRAINING (121,353),
NEW TRIP (194,353), LOAD BOOKMARK (293,353). `sub_01025A50` (the main-menu
screen proc) turns a click/hover on a flyout item into a message:
`[esp+0x28] = msg` and it is posted at the end of the proc. TRAINING sets
`[esp+0x28] = 0xC010` (calls `sub_01016A20` first); the NEW TRIP item posts
`C022` with `wParam = 0xC00E`. Two `WM_MOUSEMOVE`s are needed over the item
(the first only updates the hover state).

C022 is handled by `sub_01016B50` (via `0x0101DF2B`), not `sub_01016A20`:
zeroes the `0x10C5AE0` state block, sets `[0x10C5B00] = 2` (copied into
`block->f20`), `[0x10C5AF8] = 1`, `[0x10C5AFC] = 0`; loads `vehscn.vcf`
(`services+0x14` into `0x10581A0, 0x10478C8, 0x10C5B18`) -> 12 vehicles
(`[0x10581DC]`), sets up the screen (`sub_01034F70`, `sub_01035250`,
`sub_01035930`, `sub_01034E60`); writes 5 into ShellMain's state slot through
`[0x10D2164]`; copies 16 dwords of `0x10C5AE0` into the game's block
`[0x10C5AD8]` and copies `"vehscn.vcf"` to `block+0x29`; finally posts
`C020` if `[0x10D21BC] != 0` else `C010` (`[0x10D21BC]` is never written in
the shell, dump reads 0) -> the C010 arm does the CD check and
`PostQuitMessage(0xC001)`.

`[0x10D2164]` is `&arg11` of ShellMain -- the shell's *state slot* (the
startup dispatch at `0x0101E4ED` tests it against 5 -> main menu). The exit
machine (`0x0101EAC9`): if the WM_QUIT code is `0xC001`: `block->f20 == 2` ->
`0x0101EAF0` (`state == 1` -> increment the trip number `[0x10D2180]` ->
`[0x4C2160]`, `0x10C5AF8/AFC`, `sub_01017050`); `state != 1` ->
`0x0101EB2E`: `sprintf(request+0x5D, "t%2.2d.msn", [0x4C2160])`; then
`0x0101EB52`: `block->f20` in {0,1} -> 2, values >= 2 kept, returns 3.
TRAINING leaves `block->f20 == 0` and `[0x10D2174] == 0` so it skips the
sprintf (keeps `a01.msn`).

After NEW TRIP: C022 -> block count 12 -> C010 -> quit -> game case 2 copies
`vehscn.vcf` to `0x5DD370` -> state 5 idle loop (`0x40398F`: `4471E0`,
`447D20`, `40C120`, `42DD00`, `49C920`, `44D9E0`, `49AEB0`; if
`452d20() == 0` and `[0x504C1C] == 0` -> `0x40402F` PeekMessageA /
DispatchMessageA pump; WM_QUIT(0x12,hwnd=0) sets `[0x5DCF98] = 1` and
`[0x504BF4] = wParam`). In that loop `49AEB0()` is `[0x5A7CD0] != 0`
(cleared by `49AED0`); when set the loop calls `49A070(hwnd, val)`, a modal
pump that drains mouse (`0x200..0x209`) and key (`0x100..0x108`) messages and
then builds an input struct at `0x5A7CD8` (via `sub_00426050`, `sub_00470D30`).
`49AEC0` sets `[0x5A7CD0]` and is called from `0x4135F9`.

Important: once ShellMain has returned, the shell's screen/window handlers no
longer run in the game's pump (a `C00F` sent in the state-5 loop is delivered
to the game window proc only, no screen proc change), so the shell flow has to
complete inside one ShellMain session. Sending C017 from the main menu to
populate the vehicle data tree crashes instead: `sub_010197C0` fault at guest
0 (the `sub_01019A70` tree wants the vehscn data that C022 loaded, which C022
only loads right before posting C010 to quit).

## The C024 vehicle-entry screen (sub_01028610) and the WM_ACTIVATEAPP gate

`I76_AUTO` `send:MSG:A:B` sends `wParam = B` (the parser stores `B` in `.b`
and `auto_run` passes it as wParam; use `send:MSG:1:1` for wParam 1).

Sending `C024` to the shell while the main menu is up runs handler
`0x0101E03B`: `[0x10D217C] = wParam`, then `sub_01027F20` (proc18) which
sets `[0x1051E60] = [0x1051CD0] = 0x11`, `[0x10D21A8] = 0x0102B5B0`,
`[0x1051DC0] = 1`, calls `sub_0102A3B0`, sets `block->f20 = 3`, and (for
`[0x10D217C] == 1` or 2..9) installs the screen proc **`sub_01028610`**
(`block count -> 9`). With `wParam = 6` that screen draws the real
**AUTO MELEE - DRIVER ENTRY FORM** (shots/c024b.bmp):

- left: LOCAL DRIVER + RENAME (197,41), SCENARIOS list (OIL WELL WELL /
  MONDO BURGER / SEMINOLE / PRETTY BUS / RACE NO SHOOT / TRAILER PK.
  MADNESS; first row ~(112,115), rows every ~15 px, arrows ~(20,138)/(20,229))
  and "Lightest car to win: ABX LEPRECHAUN";
- right: DRIVER name, car line drawings, WEAPONS (BLOX DROPPER, SOCAL PIG),
  PARTS (2SE12 6 CYL, STOCK, 4-WHEEL DRUM, 13IN STOCK x4), MAKE/MODEL
  ABX LEPRECHAUN, VARIANT GTA, CONFIGURE CHASSIS (510,428);
- bottom: ENTER AREA (290,463), CANCEL (525,463).

Clicking **ENTER AREA** (290,463) posts `C010` with `wParam = 0xC024`; the
exit machine then reports `block->f20 = 4` (proc35 `(4,0,5)`) and the game
takes case 4 (`proc37 (4,4,0)`): copies `block+0x29` to `0x5DD370`, then
the usual init and the state-5 idle loop.

`sub_01028610`'s two `block->f20 = 5` sites are `0x01028662` (when
`[0x10D217C]` in {6,7,8,9} and `sub_0102E3D0() == 1`) and `0x01028C31`
(`sub_0102E487(...) != ebp`) - both followed by `[esp+0x164] = 0xC010` and
`sub_01005680()` (the actual "start the mission" exit).

The game's `WM_ACTIVATEAPP` (0x1C) handler (`0x404A2C..0x404A9C`) is what
sets `[0x504C1C] = 1` (the "app active" gate); the headless host never
delivers that message, so `[0x504C1C]` stays 0. `send:0x1C:1:1` after the
shell has exited sets it (new `I76_DBG` print `504C1C active -> 1`; also
prints `4FE534 -> ...`). With `I76_FORCE_F20=3` + that message the
state-5 loop takes the mission branch `0x403A02`: with `[0x541030] == 0`
it skips the anetdll session block (`0x403A33..0x403D55`: `4532C0`,
`453AB0`, `451030`, `454E30`, ...) and runs `0x403D86` (`461C80` ->
`463800` -> `438FD0` -> `437230` -> `458D60` -> `494E20`, ~1100 frames/s,
still a black screen). Case 3 (`f20=3`) also calls `401270(1)` ->
`[0x501818] = 1` -> `0x403619` gate -> `_splitpath(0x5DD370)` ->
`451030` -> `4513c0` -> `401000` (the scenario loader). `401000` reads
`MULTICAR.def`; when absent the game writes `game/multicar.def` itself
(default car "Econo": valeprec.vdf / leprecn1.vtf / wauto_1a.wdf).

## From the entry form to the chassis form (C024 -> CONFIGURE CHASSIS)

On the C024 entry screen (after `send:0xC024:6:6`) clicking **CONFIGURE
CHASSIS** (510,428) clears the screen proc and installs **`sub_01003E70`**
(the C00F form proc) which now draws the real **CHASSIS CONFIGURATION
FORM** with a vehicle filled in (shots/cc1.bmp): ABX LEPRECHAUN / GTA,
engine `2SE12 6 CYL`, suspension STOCK, brakes 4-WHEEL DRUM, tires 13IN
STOCK x4, weapons 50CAL MG / BLOXDROPPER / hand .45 CAL, paint BLUE,
defense 200/200 x4, `LBS. AVAILABLE 0.0`, `total weight: 2105 LBS`, and
the buttons **PARTS CATALOG (234,461), DONE (402,461), CANCEL (568,461)**.

Its widget table (table `100F17C0`, 15 entries, `I76_WIDGETS=1`) shows the
button mapping: id 4 = CANCEL (492-630, 450-469), id 6 = x 9-148 / 451-468
(RENAME), id 7 = PARTS CATALOG (170-309, 451-468), id 9 = DONE
(330-469, 451-468); ids 0..3,5,10 keep the generic panel rectangles
(id 1/2: 106-266 x 165-182 / 182-199, id 5: 106-265 x 353-436 etc.).
The PARTS row selector arrows (x 285-302, Engine y 65, Suspension 85,
Brakes 105, tires 125/145/165/185) are **not** in that table: clicking
(294,65) with the form up does nothing (status goes 1 -> 2 -> 0, no
screen proc change, no fault) even with `stat:1`, because `sub_01027BA0`
finds no widget there - the arrows' hit zones must come from another
table/mechanism.

Clicking **PARTS CATALOG** (234,461) swaps to the parts-catalog screen
proc `sub_01025910` with the real item database (engines, suspension,
specials, weapons, tires, brakes; shots/cc4.bmp). Clicking **DONE**
(402,461) on the chassis form posts `C024` with `wParam = 0xC017` ->
`sub_01027F20` -> back to the entry form (`sub_01028610`).

## Entering the mission: f20=5, the case-5 session start and the 456100 crash

`sub_01028610` only promotes `block->f20 = 5` on the **command call**
(arg4 == 0xC004) and only when `[0x10D217C]` is 6..9 and
`sub_0102E3D0()` returns 1. `sub_0102E3D0()` returns 1 iff
**`[0x10F21CC] == 3`** (the entry-form comm state machine, normally driven
by `sub_0102FCD8`). The C024 handler sets `[0x10D217C]` to 1, not to the
wParam, so the promotion never happens on the raw C024 flow.

Working bring-up recipe (new `I76_AUTO` op `poke:ADDR:VAL`, hex ok):

    I76_DBG=1 I76_AUTO="3000:send:0xC024:6:6,5000:poke:0x10D217C:6,5200:poke:0x10F21CC:3" \
      ./build/i76 --game game --run --headless --watchdog 15

- 3.0 s: C024 (wParam 6) -> entry form screen proc `sub_01028610`.
- 5.0 s: `[0x10D217C] = 6` -> next command call enters the `{6..9}` arm
  (proc15 logs `sub_0102E3D0` call site, block pointer + f20).
- 5.2 s: `[0x10F21CC] = 3` -> next command call: `sub_0102E3D0() == 1` ->
  proc16: `block->f20 = 5` -> `C010` posted -> shell exit -> proc37
  `(5,5,0)`: the game takes **case 5** of `sub_004022E0`
  (`452D30(1)` session start, `452DB0(request)`, sprintf trip/msn name).
- Game then: `[ddraw] SetDisplayMode(640x480x8)` + new primary surface,
  `screen proc -> 0`, then the mission frame loop runs the session block
  (`proc43/44/40/42` = the `49C920`/`4510xx` tick hooks, ~800 ticks).
- Then **`fault: signal 11 at guest 0x40` in `sub_00456100`**
  (`0x00456166 fld qword [eax+0x40]`, eax = 0): `451180(playerid)` returned
  0. `451180` starts `454800(ebp)` which scans the player-slot table
  `0x541070..0x5414F0` (16 slots, stride 0x48) for `MEM16(slot+0) ==
  playerid` and returns the 64-bit "vehicle sent" record at `0x541090+i*0x48`;
  the arg is `454E30(...)`'s return and `[0x541064]`/`[0x541028]` are 0
  (proc54 `0 0 0`, proc53 `0 0 0`, proc48 `0 0 0`).
  The 0x541070 slots are only filled by the anetdll "player joined" handlers
  (`0x454251`, `0x4543B0`, ...) fed by `dpReceive`; our anetdll stub always
  answers `DPERR_NOMESSAGES`, so the table stays empty -> `454800` = 0 -> the
  0x4512F1 error path "Interstate '76 cannot load vehicle \"\"" (0x4F5948,
  vehicle name buffer at `esp+0x10` is empty; new `i76_dbg_str` prints it).
  **Next step is synthesizing the local anetdll session messages**
  (DPMSG_ADDPLAYER / vehicle-sent) instead of returning DPERR_NOMESSAGES.

Debug additions this session: `poke:ADDR:VAL` op; `i76_dbg_str(id, ptr)`;
`I76_DBG` watchers for `[0x504C1C]` (app active), `[0x4FE534]`,
`[0x10F21CC]` and `[0x10D217C]`; hook 49 also prints the vehicle-name
string.  `--frames N --shot F --watchdog S` gives a shot at mission time
when the auto ops can no longer fire (after the shell exits the game's
own loop stops calling the host pump).

## WORKING: entry form -> scenario select -> ENTER AREA -> 3D cockpit

The natural flow from the C024 entry screen reaches real in-game 3D
rendering.  Recipe (shots/sc3x.bmp, shots/sc4.bmp):

    I76_AUTO="3000:send:0xC024:6:6,\
      10000:move:112:115,10200:click:112:115,\
      12000:move:290:463,12200:click:290:463" \
      ./build/i76 --game game --run --watchdog 25 --frames 900 --shot shots/sc4.bmp

(The old recipe also had a 5th step `13000:send:0x1C:1:1`; that is no
longer needed — see the WM_ACTIVATEAPP note below.)

1. 3.0 s `C024` wParam 6 -> entry form screen `sub_01028610`.
2. The SCENARIOS list is populated asynchronously (still "NO GAMES
   FOUND" at 5 s, filled by ~8 s).  Click the first scenario row
   (112,115) -> the form writes the chosen scenario path into the
   request block, `block+0x29 = "vehscn.vcf"` (0x5DCEA9, watcher
   `block+29`).
3. Click ENTER AREA (290,463) -> C010 wParam 0xC024 -> exit with
   `block->f20 = 4` -> game case 4 copies `block+0x29` ->
   `0x5DD370 = "vehscn.vcf"` (watcher `5DD370`), then init and the
   state-5 loop.
4. Send WM_ACTIVATEAPP `send:0x1C:1:1` -> `[0x504C1C] = 1` -> the
   state-5 loop takes the mission branch `0x403A02` and the game enters
   the 3D loop: `[ddraw] SetDisplayMode(640x480x8)` (x2, new primary
   surface), ~29-60 fps (frame counter starts), 0x403D86 chain
   (`461C80`/`463800`/`438FD0`/`437230`/`458D60`), `49C920` tick hooks
   43/44/40/42, watchdog lands in `47F850`/`480B30` etc.  The screen
   shows the desert road world, then the **in-game cockpit**: 50 CAL MG
   2000 / BLOXDROPPER 0000, green radar, damage panel (WHEEL/ENGINE/
   SUSP./BRAKES), gear lever N, P R N D 2 1, blue hood with white
   stripe.

Note: the poke-f20=5 route (`poke:0x10D217C:6` + `poke:0x10F21CC:3`)
enters game **case 5** (452D30(1) session start) but then crashes in
`sub_00456100`: `454750` stores the 8-char vehicle name from
`sub_00404C40` (the filename part of `0x5DD370`) into the player slot
`0x541070`; with the vehicle name field `block+0x4E` empty the sprintf
`"%s%s"` (0x4C2250) gives `".vcf"` -> `454800` = 0 -> `"cannot load
vehicle"` -> `fld [eax+0x40]` fault.  With `I76_FORCE_F20=5
I76_FORCE_VEH=vppirna1` the name becomes `vppirna1.vcf`, 454800 finds
the slot (`proc48`), `451180` proceeds into `4572B0` (entity create)
and then `409850` (one of the 0x54A188 post-create hooks) calls
`4927B0` which faults at `MEM16(eax + ecx*2)` (eax = 0 from the tile
table `0x644380`) because the world/map data for the scenario is not
loaded (the scenario was never selected, `block+0x29` empty).  The
natural flow above avoids all of that.

New `I76_DBG` watchers: `5DD370` (scenario/vehicle path string),
`block+29` (`0x5DCEA9`), `541028`/`541024`/`541064`/`541060` (player id,
session handle) and `proc56` (args of `sub_00456100`, the 8-byte name).

### Black screen after ENTER AREA: WM_ACTIVATEAPP was never delivered

The game's WndProc keeps `[0x504C1C]` ("app active") from WM_ACTIVATEAPP
(0x1C, wParam != 0 -> 1, 0 -> the `0x404ABA` deactivate branch + 0).  The
state-5 loop only takes the mission branch `0x403A02` when `[0x504C1C]`
!= 0; with 0 the game just idles in `sub_004471E0` / `sub_00447D20`
(~171 frames, confirms the shell-exit path) and the screen stays solid
black.

The HLE never delivered 0x1C: `hle_create_window` (user32.c ~line 417)
set `g_active = hwnd` for a WS_VISIBLE top-level window without sending
the message, and the later `ShowWindow(hwnd, 9)` sees `g_active == hwnd`
and skips its own activation block.  Fixed in `user32.c`
(hle_create_window now sends WM_ACTIVATEAPP / WM_NCACTIVATE /
WM_ACTIVATE 1 to the newly active window), and `screen.c` now also turns
SDL_WINDOWEVENT_FOCUS_GAINED/LOST (plus a first-focus check in
hle_screen_pump) into a posted WM_ACTIVATEAPP, so a real windowed run
gets it back after alt-tab.  With the fix `[0x504C1C]` is 1 from the
start: the 3D flow works in headless and windowed runs with the recipe
above, and the scripted `send:0x1C:1:1` step is unnecessary.

Side note: the old TRIP/TRAINING click route (f20=2, never finished)
now also enters the mission branch and faults in `sub_00417B60` at
guest 0x74 (empty list at `world+0x9CF0`); before the fix it only
idled black there.  The TRAINING/trip route still needs its own
scenario data.

## TRAINING click route (f20=2) after the WM_ACTIVATEAPP fix: crash in sub_00417B60

With [0x504C1C]=1 from boot the old TRIP/TRAINING click route
(`I76_AUTO="2500:move:218:310,3000:click:218:310,4200:move:122:350,4700:click:122:350"`)
now enters the mission frame branch (was: black idle):
proc37 `(2,2,0)`, `0x5DD370 = "vehscn.vcf"`, then proc43/44 ticks and
~18 proc55 calls, then `fault: signal 11 at guest 0x74 in sub_00417B60`.

Stack: `sub_00402B30` (frame loop, line 9597 = after `L_00403DD5`) ->
`40A320(0x5DCEC0)` -> `4149F0` -> `414670` -> `412CE0` -> `412830` ->
`420D30(entity)` -> `40F1E0(world)` -> `417B60(&local, world+0x9CF0, 1)`:
`eax = MEM32(esi)` is 0 (empty binary tree) and the walker dereferences
`[eax + edi*8 + 0x6C]` (edi=1 -> guest 0x74).

- The world object is allocated/zeroed by `sub_00415640` (0xA9D8 bytes,
  `+0x9CF0` and `+0x9CF4` tree roots = 0; the only other writer
  `sub_0040C1A0` also just zeroes them).
- `40F1E0` fills the `world+0x9CF0` tree with `417A10` (tree insert,
  compare `40ED60`) while walking `[world+0xA0]` / `[world+0x88]` (stride
  12 array at `edx+0x54`); with nothing inserted it still calls the
  `417B60` walker -> crash.
- proc11 (hook at `0x40E97A`, in `sub_0040E900` - the pool allocator
  `[0x5DD778]`, nodes of 0x20 bytes at 0x5DD7E0 linked list) fires 130
  times in TRAINING and 0 times in the working MELEE flow: the TRAINING
  path spawns objects (`sub_0040E900` id at +4, coords at +0x20...) that
  never make it into the world tree.

Block layout note: the shell's request pointer `[0x10D2170]` is a stack
buffer (observed `0x104FF78C`), not the game's `0x5DCE80` block; the two
are synced by the game (block+0x20 = f20 at 0x5DCEA0, block+0x29 =
`0x5DCEA9` gets "vehscn.vcf").  New `I76_DBG` watchers print block+0E /
+4E / +5D / +70 strings and `[0x10D2170]` (block+0x4E in the *game* block
holds a small int 1..3, not a string).

### New hook 57 (0x417A13, tree insert) and what 417B60 really is

`sub_00417A10` is a binary-tree INSERT (arg1=node, arg2=&tree root, arg3=index;
compare `sub_0040ED60`), `sub_00417B60` is the matching POP/EXTRACT: it reads
`[esi]` (root), then `[root + edi*8 + 0x6C]`, and on the empty-child path
does `[esi] = [node + edi*8 + 0x70]` and returns 1 - so each call removes one
node and re-roots the tree. With an already-empty tree (`[esi]==0`) it
dereferences `0 + edi*8 + 0x6C` (edi=1 -> guest 0x74).

In the TRAINING run hook 57 shows 50 inserts from the node pool
(`0x5DD800`, `0x5DD880`, ... stride 0x80) into BOTH roots
`world+0x9CF0` (index 1) and `world+0x9CF4` (index 0), e.g.
`proc57 args 11019D00 005DD800 00000001`.  Then hook 55 (the pops) walks
them (`11019D00`, `5DD9F4`, `5DDAF4`, `5DDB74` ...) and after the last pop
the tree at `0x11019D00` is empty -> the next `417B60(&local, world+0x9CF0, 1)`
at `0x40F445` faults.  The caller then tests `[esi] == 0` only *after*
the pop (`0x40F44F je 0x40F741`), so the loop depends on the tree never
being popped while empty - i.e. somewhere in `sub_0040F1E0` (the
scenario/entity setup: spawn loop with `sub_0040EAF0` up to 0x64
iterations, `417B10(esi, node)` at 0x40F604, the insert loops, then the
pop loops) the spawn/consume balance is off for the TRAINING request.

Hook 57 added in run_lift.py: 0x00417A13 -> `i76_dbg(57, tree, node, idx)`.

### TRAINING crash, narrowed: 417B60 is an in-order iterator, and 40F1E0 runs twice

`sub_00417B60(out, tree, idx)` is NOT a pop but a coroutine-style in-order
walk over a threaded tree: children at `node + idx*8 + 0x6C/0x70`, per-node
visit state at `node + idx*4 + 0x64` (0 -> set 2 -> set 1 -> call
`sub_00417510(tree, idx, 1, 0)`).  It returns 1 with `*out = node` for each
yield and 0 when the walk finishes; `*tree` is re-rooted only in the
"no left child" case.  `sub_00417A10` inserts the same node into two
trees at once (`world+0x9CF0` with idx 1 and `world+0x9CF4` with idx 0).

Hooks 58/59/60/61/62 (0x40F445 exit-test, 0x40F730 loop test, 0x40F719
pop setup) show what actually happens in TRAINING:

- first entry of `sub_0040F1E0(world)`: `[world+0x9CF4] == 0`, so it
  computes the spawn counts, inserts 25 pool nodes (0x5DD800..0x5DDB80,
  stride 0x80) into both trees, then walks the 9CF0 tree through 7
  yields (proc58 + proc59 x7, edi = 0..6) - each yield processes the
  node, spawns (`40EAF0`), re-inserts into both trees.  The walk ends with
  `*[world+0x9CF0] == 0` (proc61 eax=0 edi=7) and returns.
- the 9CF4 tree is NEVER drained (no 417B60 call with idx=0 ever
  happens, and nothing in the game writes `world+0x9CF4` except the two
  zeroing init functions).  So on the next `sub_0040F1E0` call the
  `cmp MEM32(ebx+0x9CF4), 0 / jne 0x40F42D` check at 0x40F229 skips the
  rebuild and jumps straight to `417B60(&local, world+0x9CF0, 1)` with
  `*[world+0x9CF0] == 0` -> guest 0x74 fault at 0x40F445.

So the missing piece is whoever is meant to drain / reset the idx-0
(0x9CF4) tree between two `40F1E0` calls (417B60 idx=0 or 417510), or the
condition that is supposed to stop `sub_0040F1E0` from being called a
second time (called per frame via 402B30 -> 40A320 -> 4149F0 -> 414670
-> 412CE0 -> 412830 -> 420D30 -> 40F1E0).

### 40F1E0 geometry + keyboard mapping files

- Nodes yielded from the `world+0x9CF0` tree carry a grid cell at `[node]`
  and `[node+4]`: the 8 yields are (50,50) (40,50) (30,50) (50,40) (30,40)
  (50,30) (40,30) (30,30) - a 3x3 grid (step 10) around (40,40)
  (hooks 63/64 at 0x40F45B / 0x40F752).
- Squared-distance test uses constants from `I76.EXE` .rdata:
  `0x4BC700` = 121.0f (11^2) and `0x4BC6E0` = 5.0 (double).
- `sub_00420D30(entity)` (the only caller of `40F1E0`): `world =
  [[entity+0x70]+0x108]`, `ebp = 467440(entity)`; if `40AD40(entity) != 0`:
  if `[entity+0x6C] == 9` special case, else `ret = 40F1E0(world, &local,
  ebp+0xA4)`, `[world+0x84] = ret`; `ret == 1` -> `40AD80(entity)` else
  `40AD80(0)`.  So the entity keeps calling 40F1E0 every frame until it
  returns 1 - and 40F1E0 is not re-entrant (the 0x9CF4 tree stays built).
- Keyboard bindings: `game/GAMEKEY.DEF` and `game/GAMEKEY.MAP` are the
  text keyboard-mapping files (F1..F12 preset views, `TOGGLE_REARVIEW`,
  PAUSE, SELF_DESTRUCT, debug keys); driving keys are not in them or in
  `game/giddi/*.CPC` (those are only menu controls / custom device cfg).

## TRAINING works: msvcrt floor() ABI, zeroed HeapAlloc, and the input pipeline

### msvcrt floor() / _isnan() are cdecl (fixed the TRAINING 417B60 crash)

MSVCRT `floor` is cdecl: the double argument is on the guest stack at
`[esp+4]` (8 bytes) and the result is returned on the x87 stack (the caller
then calls `_ftol` at `0x4BA090`). `_isnan` likewise reads its double from
the guest stack and returns an int in `eax`. The host shims were reading and
writing `g_stp[0]` instead. `floor` is used by the scenario spawn/grid math
(`sub_0040EAF0` at `0x40EB03`/`0x40EB20`, and `0x40C221..0x40C2D1`): with the
wrong argument the spawned grid nodes and coordinates were wrong, which
surfaced as the duplicate `40F1E0` call / empty-tree crash at `417B60` on the
TRAINING (f20=2) route. With `m_floor` reading the stack double and pushing
its result (`fp_push_ring(floor(x), 0)`), and `m_isnan` reading the stack
double, TRAINING enters the mission, renders the 1024x768x8 cockpit and
keeps running. (The earlier 417B60 analysis above was the symptom, not a
missing tree drain.)

### HeapAlloc must be zeroed (intermittent timer hang)

The `.map` animation objects allocated by `sub_0044A3A6` (`HeapAlloc` 0x34)
read `+0x14` (interval) and `+0x18` (flags) without initialising them,
relying on fresh Windows heap blocks being zero. A recycled guest block with
stale data can set the flags bit and start a zero-interval timer that spins
forever in `sub_0044B2D0`/`sub_0049C8C0`. The host overrides `HeapAlloc`
(`k_HeapAlloc_zero` in `src/host/shims.c`) to always zero the allocation;
with that the mission loop runs >1000 frames without hanging.

### Driving input pipeline and the opening mission script

Both mission routes — TRIP/TRAINING (f20=2) and the AUTO MELEE entry form
(f20=4) — reach the cockpit and take driving input once the opening mission
script finishes. The keyboard path to the car controls:

- WndProc (`sub_0044E920`, `sub_0044EAB0`) records raw key bits in
  `0x6092D0` using the lParam scan code (bit index = scan-1 for non-extended
  keys; extended scans remap through `0x4F50A0`). Device key lists are at
  `0x4F4CA8`: index 71 = `UpArrow` (numpad 8, scan 0x48 with ext=0),
  index 94 = `GreyUpArrow` (arrow cluster, extended scan remapped to 0x5F).
- `sub_0044E670` copies the raw bits into the per-device buffer at
  `0x536658` (keyboard is device 1). Binding records are at
  `0x53AE88 + i*0x70`: `throttle_up` (index 2) tests term
  `{0x536660, 0x80, 0}` and writes `0x5367D0`, which `sub_0044F1C0` reads
  into the vehicle control state (throttle ramp at `0x53EB5C`).
- Holding `kp8` (host AUTO `keydown:kp8`, vk 0x68 scan 0x48) sets
  `0x5367D0=1`, ramps `0x53EB5C` from 0 to 3.0 (`0x40400000`), shifts the
  gear E -> 1 and accelerates the car; `kp4` steers left and `space` fires.
  `I76_AUTO` now uses the real PS/2 scan codes for `up/down/left/right` and
  adds keypad names `kp8/kp2/kp4/kp6/kp7/kp9/kp1/kp3/kp5/kp0/kpenter` plus
  `period`, `comma`, `pause`, `delete`, `insert`.
- The opening `A01.MSN` script polls `isKeypress` (script command 0x52,
  handler 0x3E = `sub_0044DE40`). `44DE40` sets `MEM32(0x53681C)=1`, which
  makes `sub_0044D9E0` skip device polling/binding evaluation and
  `sub_0044DEC0` return early, so driving is intentionally locked during
  the intro. The intro script contexts poll at pcs `0x10F49300`/`0x10F49930`
  for roughly the first 12 s of mission time, then at `0x10F493D0` through
  the `timeGreater(10, 15)` wait (~12-20 s), and finish around mission time
  20 s (~30 s wall-clock at the headless ~25 fps). `0x53681C` then clears to
  0 and normal input processing runs; the mission clock `0x5A7E14` advances
  normally. Scripted key tests timed before that window see no effect.

## Campaign mission loop works: T01 -> salvage -> BUILD AND REPAIR -> T02

The main-menu TRIP -> NEW TRIP item (194,353) runs the C022 handler
(`sub_01016B50`): it loads `vehscn.vcf` (12 vehicles), builds the request
and exits with f20=2. The game takes case 2 and starts the first trip
mission (`t01.msn`; 19 script threads, code base observed at 0x114C0010).
Its opening camera runs for ~25 s, then the cockpit appears and driving
input works as in TRAINING (10 script threads, A01 code base 0x10F44E30).
The training script thread at 0x10F411E0 plays radio callbacks (`cbPrior`
queues at 0x52457C) and waits on `isCBEmpty`; the queue drains over time,
and the final training path reaches `successAll(2)` after the 320 s timer
at 0x10F4A448.

### Mission result plumbing (successAll/failAll -> shell)

- `sub_00414A08` (in `sub_004149F0`, called from `sub_0040A320` every
  mission frame) checks mission time `[0x5A7E14]` against the float
  deadline `[0x5244E0]`; when reached it calls `sub_00402620([0x5244E4])`.
- `sub_00402620` writes the game state `[0x4C2164]` (5 = mission loop,
  1 = mission over/exit).
- Script `successAll(delay)` (handler 0x0F at 0x4136D4) sets deadline =
  now + delay and result `[0x5244E4] = 1`; `failAll(delay)` (handler 0x11
  at 0x413700) uses result 0. `success(id)`/`fail(id)` (0x4136A8/0x4136BE)
  set objective bits through `sub_0045E9E0`/`sub_0045EA90` (objective table
  0x6093C8, bit array 0x609420).
- Setting state 1 returns to the shell. After TRAINING this lands on the
  main menu; after the T01 trip mission the shell restarts with its state
  slot = 1 and opens the post-mission CAR / VAN INVENTORY + FIELD SALVAGE
  screen (`sub_01018E90`, C017 arm `sub_01018AE0`). The missing
  `user.rpr` repair record is handled gracefully (base inventory is used).

### Post-mission salvage and next trip (640x480 shell screens)

The post-mission screen `sub_01018E90` (Tad's Auto Salvage) shows:
- top: CAR / VAN INVENTORY (`(C)` in car, `(V)` in van, `(R)` in repair)
  with real vehicle data (PICARD PINANA, 26CI 6 CYL, 4-WHEEL DRUM,
  13IN STOCK tires, 30CAL MG / FIRE-RITE RKT / OIL SLICK, hand .45 CAL,
  STRUCTO BMPR, armor 600 / chassis 600, weight 3921 LBS);
- bottom: FIELD SALVAGE lists; ACCEPT SALVAGE at (400,461) and SAVE
  BOOKMARK at (558,461). With salvage items left, ACCEPT SALVAGE pops the
  "LEAVE WITHOUT TAKING SALVAGE?" modal: YES at (397,258), NO at (451,258).
- YES opens the BUILD AND REPAIR FORM (`sub_01003E70`) with the vehicle
  filled in; FIELD SALVAGE (240,459), DONE (400,459), SAVE BOOKMARK
  (558,459).
- DONE with field salvage populated pops "GROOVE, ANYTHING STILL IN FIELD
  SALVAGE GOTTA BE LEFT BEHIND. YOU OKAY WITH THAT?" (YES/NO); YES exits the
  shell and starts the next trip mission (observed T02: canyon and US 385
  road-sign intro, new script thread list/code base).

Full working `I76_AUTO` recipe from the main menu to the next trip:

    I76_AUTO="2500:move:218:310,3000:click:218:310,\
      4200:move:194:353,4700:click:194:353,\
      33000:poke:0x5244E4:1,33200:poke:0x5244E0:0,\
      39000:move:400:461,39500:click:400:461,\
      41500:move:397:258,42000:click:397:258,\
      47000:move:400:459,47500:click:400:459,\
      50000:move:397:258,50500:click:397:258"

The pokes simulate the mission-complete result at 33 s (they set the same
deadline/result that successAll sets; waiting out the 320 s tutorial timer
is impractical in every test). After the DONE/YES at 50.5 s the next trip
mission enters its 3D intro.

### Mission script VM (for future mission bring-up)

- `A01.MSN` file layout: command-name table at 0xc0f6 (95 names, stride
  0x28), script code at 0xf096; runtime code base 0x10F44E30 and runtime
  command table entry index 82 (`isKeypress`) at 0x10F2FFC8 (runtime
  entries stride 0x54, handler id at +0x50). T01 code base is 0x114C0010;
  T02 maps at a new heap base.
- Contexts are 0x1400-aligned heap blocks linked from `[0x51F628]` via
  +0x10B8; fields +0x10A0 condition flag, +0x10A4 code base, +0x10A8 pc,
  +0x10AC vars base, +0x10B0 expression stack, +0x10B4 arg stack
  (base+0x1000).
- Instructions are 8-byte records `{type, arg}`: 1 PUSH imm, 2 push &var,
  3 push var, 4 push &var to arg stack, 5 push var value to arg stack,
  6 ALLOC n slots, 7 POP n slots, 8 JMP target*8, 9 branch-if-false
  target*8, 10 YIELD target*8, 11 CALL, 12 RET, 13 CMD (command table
  index), 14 FLAGNOT. Handler dispatch jump table is at 0x4144E4 (handler
  0x0E=success, 0x0F=successAll, 0x10=fail, 0x11=failAll, 0x12=failAllObj,
  0x13=cb, 0x14=cbPrior, 0x15=cbFromPrior, 0x1B=isEqual, 0x26=timeGreater,
  0x28=isArrived, 0x3E=isKeypress, 0x4C=isCBEmpty, 0x53=setAvoid, ...).
- Command handlers dereference the pointers pushed to the arg stack; a
  constant is materialized with PUSH imm (landing in a stack temp slot
  `&vN`) and passed as ARG `&vN`. `startTimer(&v)` stores
  round(mission_time); `timeGreater(&v, delta)` checks now > *v + *delta.
  `isArrived`/`isDead`/`goto` are entity/AI navigation commands, not
  script branches.
- `I76_CTX=1` dumps the active context chain every 60 flipped frames (pc,
  code base, condition flag, v1..v4) plus mission time, state and callback
  queue head.

## Save / Load bookmarks work

The BUILD AND REPAIR FORM's SAVE BOOKMARK button (558,459) calls the shell's
Save Bookmark screen (`sub_010145F0` -> modal `sub_010147A0`): the Joe's
Fish Shack slip with an editable scene name field (default "SCENE 2." for the
current trip), selection arrows/list, SAVE (328-366,417-434) and CANCEL
(391-449,417-434) buttons. The text field is edited in a modal loop, so in
scripted headless input the first click on SAVE leaves the field/loop and a
second click activates SAVE. A successful save calls `sub_01032F80`, which
writes `savegame.dir` (64 bytes) and a `saveNNN.cmp` file (4804 bytes for one
slot, e.g. `save000.cmp`) into the game folder (the missing `user.rpr`
repair record is handled with base data). The cleaned test artifacts are not
kept in the tree.

Full `I76_AUTO` recipe from main menu through T01 -> salvage -> BRF ->
SAVE BOOKMARK (two SAVE clicks):

    I76_AUTO="2500:move:218:310,3000:click:218:310,\
      4200:move:194:353,4700:click:194:353,\
      33000:poke:0x5244E4:1,33200:poke:0x5244E0:0,\
      39000:move:400:461,39500:click:400:461,\
      41500:move:397:258,42000:click:397:258,\
      47000:move:558:459,47500:click:558:459,\
      51000:move:345:427,51500:click:345:427,54000:click:345:427"

Main menu TRIP -> LOAD BOOKMARK (293,353) opens screen 11
(`sub_01012FE0`); `sub_01033020` reads `savegame.dir` and lists the saved
"SCENE 2." entry (no longer "NO GAMES AVAILABLE"). Clicking the row
(250,193) and LOAD (345,427) reads `save000.cmp` and re-enters the
post-mission CAR / VAN INVENTORY + FIELD SALVAGE screen with the saved
inventory and salvage contents. Load recipe (requires the save files from
the recipe above):

    I76_AUTO="2500:move:218:310,3000:click:218:310,\
      4200:move:293:353,4700:click:293:353,\
      7000:move:250:193,7200:click:250:193,\
      8000:move:345:427,8200:click:345:427"

## Natural MELEE menu and multi-trip campaign progression

The natural main-menu MELEE path works without sending shell messages:
MELEE (446,311) opens the flyout with MULTI MELEE (393,350) and AUTO MELEE
(489,350); hovering/clicking AUTO MELEE opens a submenu with SCENARIO
(437,378) and INSTANT MELEE (531,378). Both SCENARIO and INSTANT MELEE
install the AUTO MELEE driver-entry screen proc `sub_01028610`; selecting a
scenario row (112,115) then ENTER AREA (290,463) exits with f20=4 (proc37
`(4,4,0)`), the same as the scripted `send:C024:6:6` route.

The entry form's f20=5 promotion sites (`0x01028662`/`0x01028C31`) are gated
on `[0x10D217C]` being in 6..9 and the comm/network state
`sub_0102E3D0() == 1` (`[0x10F21CC] == 3`). Every single-player route
(TRIP/TRAINING, TRIP/NEW TRIP, AUTO MELEE SCENARIO/INSTANT MELEE) exits with
f20=2 or f20=4, so the single-player campaign does not use the f20=5
session path (that path is the multiplayer/comm start).

After the first trip mission (T01) the post-mission salvage screen goes
straight to ACCEPT SALVAGE -> LEAVE WITHOUT TAKING SALVAGE? YES -> BUILD AND
REPAIR FORM -> DONE -> GROOVE/LEAVE FIELD SALVAGE? YES -> the next mission.
Starting with the second trip result, the CAR / VAN INVENTORY screen first
shows an extra reminder modal: "REMEMBER, USE THE \"SAVE BOOKMARK\" BUTTON TO
SAVE YOUR PLACE IN THE TRIP." with OK at (320,262); dismiss OK before the
ACCEPT SALVAGE / FIELD SALVAGE clicks. With this handled, the shell loop
advances T01 -> T02 -> T03 and beyond; three distinct mission worlds were
verified from the runtime code bases and screenshots (T01 highway with
Seagraves/Wellman/Brownfield/Lubbock sign, T02 canyon / US 385, T03
dusk/night mountain road).

## Campaign end-to-end and the T12 -> T13 "YOU ARE UNCONSCIOUS" transition

After T12 the shell enters the special C015 screen `sub_01023FC0` (proc
`sub_010246E0`; NEXT MISSION at (239,281), SAVE BOOKMARK at (377,281)).
Its init reparses the part catalog through the game service method0
(`sub_004B4C10`).  The catalog scan produces 19 wheel records named
"13in Stock", one per WDF variant; the canonical record at `0x10C65D0`
(index 10) defaults to `wbtck_1a.wdf`, while the class table at
`0x10581B4 + cls*0x8C4` keeps the selected wheel WDF (`wauto_1a.wdf`) at
`+0x826` (and the rear/spare fields at +0x833/+0x840).  Normal salvage and
config screens call `sub_010197C0`, which syncs each wheel part record's
`+0x3B` filename from the class-table field (`strncpy` of 7 chars, or 13
for `wm113_1*` records).  The C015 "unconscious" init skips that sync and
`sub_010246E0` at `0x010248BB` serialises the working part lists into
`addon\vehscn.vcf`; `sub_01035250`'s wheel filter compares record `+0x3B`
(`wbtck_1a.wdf`) with class-table `+0x826`/`+0x840` (`wauto_1a.wdf`),
matches nothing, and writes `null` for every wheel WDF.  T13's player
record `vppirna1` has entity flag 0x10, so `sub_004AD6F0` loads
`vehscn.vcf`; with no wheel pointers `sub_00467470` faults reading
`[ecx+0x70]` (guest 0x70).

Fix: `run_lift.py` PATCHES emits a call to host `i76_sync_wheel_records()`
at `0x010248BB`.  The helper repeats only the wheel-record filename sync
over the `[0x10CC500]` part-instance list (not `sub_010197C0`'s list
insertion, which would duplicate entries).

With that, the campaign runs T01 through T17 end-to-end: T12 advances to
T13, T13-T16 complete through salvage/BRF, and after T16 the CHOOSE YOUR
VEHICLE screen (`sub_01023B60`, proc `sub_01023C20`) offers three vehicle
hit boxes plus the small top-left helicopter box (ids 0..3 ->
`vcgcourf.vcf`, `vgoonf.vcf`, `vstankf.vcf`, `vhelif.vcf`; left car
8..198,195..294, truck 191..386,195..305, tank 304..590,160..282,
helicopter 23..57,60..79).  Clicking the left car at (100,240) starts
mission T17 (4C2160=17); completing T17 rolls the ending credits
("PRODUCTION TEAM / DIRECTED BY SEAN VESCE") with proc=0 in 640x480x8.
Temporary harness, debug hooks and generated test artifacts were removed
after verification.

## TRAINING rendering, Options Menu text and frame-rate fixes

User report on TRAINING: horizontal-line artifacts, low FPS, and the pause /
Options Menu drawing no text.

### Horizontal span seams: guest x87 rounding mode

The clipper/renderer (`sub_00472FD0` span builder, `0x00474380` and related
paths) switches the x87 control word's RC field between round-to-nearest,
floor and ceil with `fldcw` (e.g. CW `0x0A00`, RC=2 upward).  The lifted C
runs host `double` arithmetic, and the host rounding mode stayed at
FE_TONEAREST, so span edges landed one pixel off: a packed span at y=483 had
width 2046 (right edge x=-2 clipped to x=0), and `sub_00485CC0` then drew a
full-width two-row seam across the screen.

Fix: `run_lift.py` post-processes every lifted function's C
(`sync_x87_rounding`) so the lifter's control-word stores (`fldcw`,
`finit`/`fninit`, `fldenv`/`frstor`) call `recomp_fldcw()` instead of
assigning `_fpu_cw` directly.  Generated `recomp_funcs.h` declares it and
`src/host/fpu.c` sets `g_fpu_cw` plus the matching host `fesetround()`
mode.  The generated C is compiled with `-frounding-math` so optimisations
honour the dynamic mode.  Verified clean at `-O1` on the intro sign shot
(6.5 s), cockpit shots (15 s, 24 s) and the Options Menu.

### Options Menu missing text: 8bpp GDI TextOutA

Esc is the `MAIN_MENU` action (id `0x22`), not the `Pause` key (`PAUSE_GAME`,
id `0x33`, which only freezes state `[0x4FE534]=2`).  `sub_00495070` sets
state `0x10`; `sub_00403EBA` then calls `sub_00496870`, which draws the
Spanner's Cafe notepad into an 8bpp paletted DIB (`sub_00476DB0` creates the
DIB with the 6-bit VGA palette at `0x4FA170`, selects it into the memory DC
`[0x654B08]`) and renders each row through `sub_004994B0` -> `TextOutA`.
win32hle's `gdidc.c` rejected `d->bpp == 8` in `g_TextOutA`, so the form,
ruled lines and printed labels drew while all dynamic menu labels/prices
were skipped.

Fix: `tools/patch_gdidc.py` is run by CMake at configure time to produce
`build/gdidc_i76.c` from pcrecomp's `runtime/win32hle/gdidc.c`, adding an
8bpp path: `pack()` maps a COLORREF to the nearest DIB palette index and
`TextOutA` rasterises glyph coverage at 1-bit (threshold 64) into palette
indices (as GDI did on 8bpp surfaces).  pcrecomp itself stays untouched;
CMake excludes its `gdidc.c` and compiles the build-dir copy.  Verified the
Options Menu now shows "Abort Mission", "Play Options", "Graphic Detail",
"Audio Control", "Exit" and the right-column numbers.

### Low FPS

The previous README build line passed `-DGEN_OPT=-O0` for the 1.6M lines of
lifted C, yielding ~20 fps in TRAINING headless (120 frames per ~5.8 s).
The CMake default `-O1` yields ~150 fps headless (120 frames per ~0.8 s);
the README now uses the default and documents `-O0` as debug-only.  Verified
TRAINING, AUTO MELEE entry-form -> scenario -> ENTER AREA (f20=4) and the
T01 -> salvage -> BRF -> T02 campaign recipe after the relift/optimisation.



## Driving controls: keypad scan codes and mission key hook

The stock `INPUT.MAP` binds `throttle_up/down` and `steer_left/right` to
the plain `UpArrow`/`DownArrow`/`LeftArrow`/`RightArrow` tokens: PS/2 scan
codes 0x48/0x50/0x4B/0x4D with the extended bit clear (the numeric keypad's
8/2/4/6).  The dedicated arrow cluster sets lParam bit 24 and the game
remaps it through `0x4F50A0` to the `Grey*` tokens (look/glance).  The game's
WndProc (`sub_00404830` -> `sub_0044E920` -> `sub_0044EAB0`) reads the scan
code from lParam bits 16-23; a zero scan is ignored.

win32hle's `screen.c` maps SDL keypad scancodes to VKs but its `scan_of`
table has no keypad entries, so a real window delivered `KP_8` with scan 0
and the stock driving keys did nothing (`I76_AUTO` hid this because its
`kp8` entry passes scan 0x48 directly).  Fixed in tracked host code:
`src/host/keys.c` installs `i76_key_hook` as `hle_screen_key_hook` (runs
before screen.c's mapping).  It supplies the real PS/2 set-1 scan codes for
all keypad keys and Pause, and during mission gameplay (`[0x4C2164] == 5`
and `[0x4FE534] == 1`, no Shift/Ctrl/Alt) also maps the dedicated arrow keys
and W/A/S/D to the plain 0x48/0x50/0x4B/0x4D driving scans.  Held keys keep
the mapping chosen on key-down so a modifier or state change cannot leave a
key stuck.  Shell screens, text fields and menus keep the original mapping.

Verified in a real SDL/X11 window (Xvfb + xdotool): KP_8, Up and W each
accelerate the car in TRAINING; headless `kp8` + `kp4` + `space` test turns
the car and fires (30 CAL MG ammo 2000 -> 1951).  Driving via `I76_AUTO`
remains unchanged.

## Widescreen/high-resolution modes, first-start defaults and rear-view mirror

### Resolution table and labels

The EXE's resolution table is at `0x4F9E08`, stride `0x1C`, with 8 menu
entries (indices 1..7; entry 0 is unused/error).  Fields: `+0x00` available
flag, `+0x0C` display width, `+0x10` display height, `+0x14` render width,
`+0x18` render height.  Entries 8/9 (`0x4F9EE8`/`0x4F9F04`) are internal
640x480-display / 320x200-or-240-render templates.  Label pointers are at
`0x4FC790` (entries 1..7 static in the EXE; entry 0 is replaced at runtime by
`0x0049834C`).  `I76SHELL.DLL`'s front-end Graphic Detail menu has its own
label pointer array at `0x1046C50` (entry 0 "Error!!"), which the port points
at the same new labels.

`src/host/display.c` replaces entries 1..7 with:

| index | display | render | label |
|---|---|---|---|
| 1 | 1920x1080 | 1824x1024 | 1920x1080 |
| 2 | 1920x1200 | 1632x1020 | 1920x1200 |
| 3 | 1024x768 | 1024x768 | 1024x768 |
| 4 | 1600x900 | 1600x900 | 1600x900 |
| 5 | 640x480 | 640x480 | 640x480 |
| 6 | 1280x720 | 1280x720 | 1280x720 |
| 7 | 1280x800 | 1280x800 | 1280x800 |

The render surface is capped at 2048x1024 because the software rasteriser
packs a span into one dword (11-bit x, 11-bit length, 10-bit y); the two
largest display modes render at the largest 8-pixel-aligned size inside that
cap and the game's own 8bpp stretch blit fills the display surface.

Generated-code fixups in `run_lift.py` `i76_fixups()` make the new modes
selectable (including on the default Glide renderer path, whose `sub_00433DF0`
cleared the resolution table and hardcoded 640x480; see "Resolution modes on
the Glide renderer" below):

- `sub_00475350` (the `EnumDisplayModes` callback) rejects sizes above
  1024x768 (`0x400`/`0x300`) and requires the render size to equal the display
  size.  The fixup raises both limits to `0x1000` and matches the display
  width/height only; the callback marks the matching entry's `+0x00` flag.
- `sub_00475180` (display init) unconditionally clears index 6's availability
  (`mov dword ptr [0x4f9eb0], 0` at `0x00475312`, disabling the original
  480x360 mode).  The fixup removes that store so index 6 stays selectable
  for 1280x720.  `sub_004970F0` still falls back to the first available entry
  when the saved index is unavailable.

The HUD layout tables at `0x4F67D8..0x4F6FD8` (nine tables, 8 entries of
`0x20` bytes, indexed by the resolution index `[0x5DD360]`) are rebuilt for
the changed indices (1,2,4,6,7) from the 640x480 layout (index 5): positions
are scaled by `render_h / 480` and centred horizontally; sprite scale `sx` is
multiplied by `4H / (3W)` so the 4:3-authored HUD art keeps its proportions
in widescreen.

### Hor+ widescreen FOV

The 17 fixed 90-degree FOV pushes (`0x3FC90FDA`) and the hood-view 120-degree
push (`0x40060A92`) are routed through host `i76_fov_bits()` via `PATCHES` in
`run_lift.py`; it widens the base horizontal FOV for the current render aspect
with `2*atan(0.75*D*tan(base/2))`.  `i76_display_update_aspect()` (called
every pump) sets the aspect constant at `0x4BC510` to `4/D` and raises the
FOV clamp at `0x4BE5AC` to cover the widest 120-degree expanded FOV.

### First-start detection, presets and window sizing

`i76_display_setup()` runs after `hle_screen_open()`: it reads the desktop
mode via `hle_screen_desktop()` and picks 1920x1080 for 16:9 desktops
>=1600x900, 1280x720 for >=1280x720, 1920x1200 for 16:10 >=1600x1000,
1280x800 for >=1280x720, 1024x768 for 4:3 >=1024x768, else 640x480.
`I76_RES=1..7` overrides the first-start default for testing (it does not
override an existing `I76PLYR.DEF`).  On first start (no `I76PLYR.DEF`) the
four CPU presets at `0x4FE200` (4 x 16 bytes) are filled with high settings:
`[res, 1,1,1,1,1, 2,2, 1,1, 2, 1, 3,2, 1, 1]` (Visibility FAR, Clouds /
Horizon / Terrain Textures ON, Terrain Resolution/Detail HIGH, Object Detail
HIGH, Shadow Detail HIGH, Ext. Instrum Disp ON, Rear Mirror HIGH).  The game
saves `I76PLYR.DEF` (96 bytes, mode index at `+0x40`).  `tools/patch_screen.py`
produces a build-dir copy of pcrecomp's `screen.c` that sizes the initial SDL
window to the desktop's shape (80%, capped at 1600x1000).

### Rear-view mirror

Rear Mirror now defaults to HIGH (level 2: terrain, roads, clouds) via the
first-start preset, and the mirror's far clip plane is raised from 100 m to
1000 m (`0x447A0000`) at `0x0044553C` in `run_lift.py` `PATCHES`, so the
mirror shows distant terrain and scenery instead of a short 100 m band.

### Verification

- All seven modes tested via `I76_RES` first-start: each writes its index to
  `I76PLYR.DEF` `+0x40`, calls `SetDisplayMode` at the matching display size,
  and renders (`[frame]` lines at the expected dimensions).
- Shell Graphic Detail resolution list cycles through the new labels
  (1920X1080, 1920X1200, 1280X720, 1280X800 verified on screen), Done saves
  the index (`0x40` = 02/06/07) and the next start uses that mode.
- In-game Esc -> Graphic Detail shows `1920X1080` and cycles to `1920X1200`
  (the EXE menu reads the patched `0x4FC790` labels).
- Windowed Xvfb first start: 1920x1080 desktop -> `[display] ... default mode
  1`, window 1536x864; 1920x1200 desktop -> mode 2, window 1536x960.
- Headless 1920x1080 TRAINING runs ~50 fps; cockpit/HUD/mirror correct,
  driving/firing works (ammo 2000 -> 1980), and the mirror shows distant
  hills/terrain.  AUTO MELEE (f20=4) and T01 -> salvage -> BRF -> T02 smoke
  (two 1920x1080 mode sets) pass, as do Save/Load Bookmark and the existing
  controls.  Test-generated `I76PLYR.DEF`, save files and runtime artifacts
  were removed afterwards.

### Fullscreen option

The Graphic Detail menu in both the shell and the in-game Esc menu now has a
`FULLSCREEN` row (On/Off).  It toggles the host SDL window fullscreen
immediately via `hle_screen_fullscreen()` and is saved in the unused tail of
`I76PLYR.DEF`: byte `0x56` is the flag (`0` windowed, `1` fullscreen), `0x57`
is magic `0x5A`, and `0x5D` is magic `0xA5`; old files without the magic
default to windowed.  The shell and EXE config copies (`0x10477B6/7/BD` and
`0x654B96/97/9D`) are kept in sync by `pump_fullscreen()` in
`src/host/display.c`, which also picks up F11 / host toggles.  The shell menu
chain is rebuilt by the host with the extra row inserted at the blank visual
row 3; the EXE form row table is relocated with a new row id 3 whose handler
(`0x00496210`) delegates to `i76_fullscreen_row()`.  Cancel/Esc restores the
previous state; Done persists it.

### Extended terrain visibility and detail distance

- Far visibility far clip: the world sets `0x4C271C` to 600 m; the projection
  setup at `0x004059DE` is patched to call host `i76_extend_far_clip()`, which
  raises the Far clip to 1500 m.  Near visibility keeps its 150 m clip.
  Distant terrain ridges and mountains stay visible much further away instead
  of popping in at 600 m.
- Terrain Detail pass (`sub_0045C380`, gated by `0x654B82`) had a hard-coded
  120 m view-depth cutoff at `0x4BE0D0`; `i76_display_setup()` raises this
  constant to 2500 m, above the 1500 m far clip, so the high-detail terrain
  strips, mountain facets and road/off-road textures are used for everything
  in view and never switch LOD models while approaching.

Verified: Fullscreen On/Off from shell and in-game Graphic Detail, persistence
across restart (`I76PLYR.DEF` byte `0x56` = `01`, magic `5A`/`A5`), Esc cancel
restoring the previous window state, and 1500 m terrain view at 1920x1080
(~50 fps headless in TRAINING).  Comparing `0x4BE0D0` at 600 m vs 2500 m in
the same 1920x1080 TRAINING view shows the high-detail terrain/road strips
across the distant hills with ~50 fps unchanged.

### Fullscreen persistence and terrain-file truncation fixes

- `fs_apply()` now patches `I76PLYR.DEF` bytes `0x56/0x57/0x5D` immediately
  whenever the live fullscreen state changes (menu toggle or F11/host
  toggle), leaving the API/FPS bytes untouched.  The shell does not save the
  config on a plain EXIT, so this makes F11 toggles and any menu toggle
  survive a restart even without a separate Done; Cancel still restores the
  previous value and rewrites it.
- `game/another.sat` is a temporary copy of the mission `.TER` heightmap
  (`sub_004939D0` copies it with `CopyFileA`, then `sub_00471400` maps it
  read-only; `sub_00493150` unmaps/deletes it at mission end).  Reproducing
  the reported `signal 7 at guest 0x10F99208` in `sub_00493550` showed the
  cause: truncating `another.sat` while it is mapped makes the next height
  sample SIGBUS (the crash stack is the `sub_00440740` height-grid caller,
  first corner sample, with `_ftol` as the last import).  win32hle's
  `CopyFileA` opened the destination with `O_TRUNC`, so a second game
  instance or any reload of the shared file truncated the inode a running
  mission still had mapped.  `src/host/shims.c` now overrides `CopyFileA`
  with a temp-file + atomic `rename()` copy: existing mappings keep the old
  inode valid, and a failed copy never leaves a truncated destination.
  Verified concurrent T01 instances (the earlier instance's mapping shows
  `another.sat (deleted)` and keeps running), T01 map open, and the copied
  `another.sat` matches `MISS8/T01.TER` byte-for-byte.

### Opening movies (Smacker cutscenes)

The game plays `CUTSCENE/INTROF01.SMK` at launch from `sub_0049A070` (called
at `0x0040303C`) and `CREDF01.SMK` next (`0x004030EC`) before loading the
config and entering the main menu; mission briefings use the same player
(`sub_00499D60` / `sub_0049A670` drive the smackw32 API per frame).

- `src/host/smack.c` answers the 15 `smackw32.DLL` ordinals imported by
  `I76.EXE` (`2,3,5,6,7,14,17,18,19,21,23,25,28,32,38`) with a self-contained
  SMK2/SMK4 decoder: frame-size/type tables, four Huffman header trees
  (`mmap`, `mclr`, `full`, `type`), the 4x4 block video codec, RLE palette
  updates and packed audio (the 29 `CUTSCENE/*.SMK` files are all 640x480
  SMK2 at ~15 fps with one 22050 Hz 8-bit mono packed audio track).  Audio
  PCM is pushed to win32hle's DirectSound stream mixer (`hle_audio_stream_*`),
  so `--mute` and the game's mixer work normally.
- Guest structures match the offsets the game reads: `HSMACK` width/height at
  `+4/+8`, frame count `+0xC`, palette-dirty `+0x68`, palette RGB triplets
  `+0x6C`, current frame `+0x374`, blit rect `+0x380..+0x38C`; `HSMACKBUF`
  height `+0x14`, pitch `+0x18`, colours `+0x2C/+0x30`, palette slot `+0x43C`,
  pixel buffer `+0x448`.  `SmackToBufferRect` returns 0 so the game blits one
  rect; `SmackBufferBlit` writes the decoded 8bpp frame to the DirectDraw
  primary (setting and later restoring its palette, scaling 4:3 inside larger
  modes) and marks the primary changed.
- Frame pacing is 15 fps (`SmackWait` sleeps 1 ms while waiting).  Esc is
  handled by the game's own movie skip; Enter/Space/click are caught in
  `SmackWait` by jumping to the last frame so the game closes the movie and
  restores the display normally.  `I76_SKIP_MOVIES=1` makes `SmackOpen` fail
  (skips all cutscenes, matching the old test behavior); `I76_MOVIE_TRACE=1`
  logs open/close/frame lines.

Verified: `INTROF01.SMK` frames 0-9 and frame 120 match ffmpeg's decode
pixel-for-pixel at 640x480; decoded audio PCM matches ffmpeg bit-for-bit for
the first 1.2 s; launch plays intro then credits at 15.00 fps, Esc and click
skip both, and the main menu/TRAINING then run normally; windowed Xvfb run
draws the movie through the OpenGL renderer; `I76_SKIP_MOVIES=1` keeps the
existing headless TRAINING/AUTO MELEE recipes working unchanged.

### Mission-failure retry movie crash

After failing a mission, choosing Resume restarts the mission and plays its
intro movie again (e.g. `INT01F01.SMK`) through `sub_0049A070`. That routine
loads the HSMACK width/height with `mov cx`/`mov dx` and pushes the full
registers to `SmackBufferOpen`; on a retry the upper 16 bits carried stale
values (`0x10030280` x `0x005D01E0` for a 640x480 movie), so the shim tried
to allocate a huge buffer and faulted at address 0. `s_SmackBufferOpen` now
uses the low 16 bits of the width/height arguments (the game's actual
dimensions) with a 4096 cap and checks both allocations. Verified T01
failure -> Resume: the retry movie opens, plays and skips normally, and the
mission restarts into the cockpit with no fault.

### Graphics API and FPS limit options

The blank row 9 of both Graphic Detail menus is an `ADVANCED` row that opens
a second page (`Graphics API`, `FPS Limit`, `Back`, plus Reset/Done/Cancel in
the shell; Done/Cancel in the EXE).  The shell chain is rewritten in place
while keeping the widget text objects so the shell's own refresh pass swaps
the labels; the EXE form swaps its row table pointer/count between a 17-row
page 1 and a 5-row page 2, with rows using the patched `0x00496210` handler.
Old row labels in the EXE table are still filled at runtime by the game; the
host mirrors those label pointers into both copied tables.

- `Graphics API`: `software`, `opengl`, `vulkan`, and `direct3d` on Windows
  (`api_count()` hides Direct3D on Linux; an old Windows config selecting it
  falls back to OpenGL).  `tools/patch_screen.py` injects
  `hle_screen_set_api()` / `hle_screen_set_fps_limit()` into the build-dir
  `screen.c`; `hle_screen_set_api()` recreates the SDL renderer with the
  matching `SDL_HINT_RENDER_DRIVER` (and software fallback) live.  Renderers
  are created without vsync so limits above 60 Hz work.
- `FPS Limit`: `20`, `30`, `60`, `120`, `165`, `200` (default 60).  Since
  I76 draws straight to the DirectDraw primary surface (no Flip or vblank
  wait), `i76_fps_gate()` in `display.c` paces primary draws from
  `on_primary`; `screen.c`'s flip pacer uses the same limit for completeness.
  Measured headless frame rates match 20/30/60/120/200 exactly at 640x480.
- Persistence: `I76PLYR.DEF` bytes `0x5E` (`0xA0 | api id`) and `0x5F`
  (`0x50 | fps index`), validated by the high nibble; old files default to
  `opengl`/60.  The shell and EXE copies (`0x10477BE/BF` and `0x654B9E/9F`)
  stay in sync; the in-game Done button also patches those bytes in the file
  immediately so changes survive a restart without waiting for game exit.
  Cancel/Esc restores the previous API/FPS/fullscreen state live.

Verified: shell and in-game page 1/page 2 screenshots, persistence across
restart, Cancel/Esc restore, live opengl -> vulkan -> software switching in
windowed Xvfb (each renderer draws the game), Vulkan/OpenGL/software under
X11 Xvfb, FPS limits 20/30/60/120/200, TRAINING, AUTO MELEE (f20=4),
T01 -> T02 campaign smoke, and Save Bookmark; `I76_API` / `I76_FPS` env vars
override the saved values for testing when `I76PLYR.DEF` is absent.


## Frame-rate parity, controls and visual detail (latest pass)

### Save/popup freeze in a real SDL window

The shell's modal dialogs (`Save Bookmark`, overwrite YES/NO, the post-mission
"leave field salvage" YES/NO) poll `GetCursorPos` / `GetAsyncKeyState` in a
tight loop without pumping the window queue. In a real SDL window the host's
event queue therefore stopped draining while a modal was open: the mouse and
keyboard appeared dead and the game looked frozen (reloading the previous save
continued fine). `src/host/shims.c` now drains SDL events (`hle_screen_pump()`)
and the scripted input queue on every `GetCursorPos` / `GetAsyncKeyState` /
`GetKeyState` poll. Verified on X11/Xvfb: a real `xdotool` click on the
post-mission "GROOVE, ANYTHING STILL IN FIELD SALVAGE..." YES button dismisses
the modal and starts the next mission.

### 20 Hz physics/AI parity at 30/60/120/165/200 FPS

`src/host/engine.c` ports the frame-rate-independent simulation layer and
`run_lift.py` wires the lifted C to it:

- `simclock_StepperBegin` (0x49cc20) is replaced by a per-stepper fixed-step
  accumulator (default 24 steps/s = 41.67 ms, the mean stock 20 FPS step;
  `I76_FIXED_STEP` overrides or `0` disables). The frame hook at 0x4039b8
  computes exact monotonic frame dt and resets the stepper accumulator when a
  frame runs no step.
- Render interpolation wraps `entity_TickVehicle` (0x463800) and the render
  call (0x403e69), swapping drawn poses around rendering and the camera update
  calls (0x403e16 / 0x46391f / 0x403868) with linear blending for the
  cockpit/chase/free-look cameras and a B-spline for world/script cameras.
  The six FSM script-camera action call sites (0x413118, 0x41319a, 0x4131f1,
  0x413266, 0x4132ac, 0x413327) also run under the drawn poses, so in-engine
  cutscene cameras track interpolated cars smoothly instead of stepping at the
  24 Hz physics rate (measured on the T01 intro: camera per-frame delta was
  steady ~0.33 units/frame vs alternating 0 / ~0.71 without it).
  `I76_RENDER_INTERP=0` turns it off.
- Engine smoothing (`0x46a333`) gets the stock 20 FPS per-substep dt; the
  ignition/lights one-frame pulses in `input_ApplyToEntity` are latched with
  OR until the next physics step.
- Per-frame constants (cloud drift, free-look, zoom, keyboard throttle ramp)
  are scaled by `dt x 20`; flamers, smoke, missile trails, radar pings,
  dead-weapon clicks, ammo digit rolls, stationary hazards (oil/fire/wheel/
  canister), radar missile turns, AI throttle/steering gains, AI avoidance
  horizon, fire decisions, dodge checks, skid/horn/turret rolls, path-search
  slices, throttle ease, handbrake hold and the back-away ring are held to the
  20 Hz grid / fixed step.
- Collision sweeps use `max(sim_dt, fixed step)` and the final slab/mesh
  accepts are gated to the collision pass; repeated contacts on frames with no
  physics step are deduped for sound and damage (`I76_COLL_WINDOW=0` /
  `I76_COLL_DEDUPE=0` disable).
- Verified 20 FPS limit holds 20.0 fps, 120/165/200 settings run at the
  renderer's ceiling (~120 fps headless 640x480), TRAINING driving/firing at
  60/120 FPS and the full T01 -> salvage save -> salvage/BRF -> T02 flow.

### Post-attack dead car controls / won't start

After an enemy attack the player's car could lock its controls and refuse to
start. That state is the game's normal dead-vehicle path (`+0x454` bit `0x20`,
node flag `0x200`, menu-only input, death camera, mission fail after 5 s), but
the attack that triggered it was wrong. The 20 Hz `AI_ShouldFire` cache in
`run_lift.py` `_AIFIRE` keyed its record on `MEM32(esp + 0x1Cu)`, the 8th stack
argument, which is a pointer to the caller's stack-local frame, instead of
`MEM32(esp + 0x18u)`, the 7th argument and actual per-weapon facts pointer
that `sub_00418200` reads as `[ebp + 0x20]`. Every AI weapon at the same call
depth (`enemy1`..`enemy6` in T03, and artillery) therefore shared one cached
result: a true roll made every enemy weapon fire every render frame, bypassing
per-weapon aim/LOS/skill/friendly-fire checks and RNG, and shredding the
player's car and tyres into the dead state. `_AIFIRE` now keys the cache on
`esp + 0x18` at all three call sites (`sub_00414EF0` and `sub_00462A90`
paths), preserving per-weapon decisions. The OR-latch on `+0xEC`/`+0x100`
remains correct for one-frame ignition/lights pulses at high frame rates.

### Vanilla controls restored

`src/host/keys.c` still supplies the real PS/2 set-1 scan codes for keypad
keys and Pause (win32hle's SDL mapping leaves keypad scan codes 0), but the
mission-only remap of the dedicated arrow cluster and W/A/S/D to driving scans
has been removed. Keypad 8/2/4/6 drive, the arrow cluster glances/looks, WASD
keeps its stock bindings and mouse/Space fire work in a real window.

### Visual detail and HUD squeeze

`i76_engine_detail_setup()` applies the reference detail preset defaults:
terrain quadtree shape detail x8 (with the int16 terrain-vertex guard),
terrain texture distance x8, object LOD x8, shadow view distance 200 m, road
texture distance 480 m, road queue distance 1500 m (node pool x16 with an
overflow guard), ground clutter to 300 m with a widened sorted cell table,
scaled rise limit and record-pool guard, rear mirror far clip 2500 m. HUD
sprite squeeze wraps all three `DrawHudSprite` draw paths (Glide and the
software 0x47AA50 / 0x471FD0 / 0x47A220 paths) so 2D dash gauges, target
brackets and reticles keep their 4:3 proportions in widescreen
(`I76_HUD_SQUEEZE=0` disables). Environment overrides: `I76_TERRAIN_LOD`,
`I76_TERRAIN_TEX`, `I76_OBJECT_LOD`, `I76_SHADOW_DIST`, `I76_ROAD_TEX`,
`I76_ROAD_DIST`, `I76_CLUTTER_DIST`, `I76_CLUTTER_RISE`.

### B weapon zoom crash in widescreen modes

Pressing B enters the binocular/weapon zoom view. Its mask builder
(`sub_004621E0`) looks up a `bmaskNNN.msk` name per resolution index
(0x4F7C98, 13-byte stride) and dereferenced a null pointer when the file was
missing. The widescreen mode table replaced the stock 1600x1200 / 1280x1024
indices (whose `bmask160.msk` / `bmask128.msk` are not in the GOG archive),
so B crashed on 1920x1080 and 1920x1200. `patch_resolution_table` now points
all replaced widescreen indices at the shipped `bmask800.msk`. The mask
builder (`sub_004621E0`) decodes the mask RLE directly into a render-size
buffer and draws row spans into the 16bpp render surface, so it must be
built at the render size, not the display size. `run_lift.py` patches the
builder to use `i76_display_render_w()/h()` and calls the new
`i76_zoom_mask_rle()` (`src/host/display.c`), which scales the 800x600
`bmask800.msk` RLE to the active render size. Drawing display-sized spans
into the smaller widescreen render surface (1824x1024 vs 1920x1080, or
1632x1020 vs 1920x1200) sheared every row into a glitched black/striped band
at the top of the screen; the scaled render-size mask fixes it at 1920x1080,
1920x1200 and 640x480.

With the mask lookup fixed, B zoom in T01 still crashed in the terrain
renderer (`sub_00491A30`, corrupt leaf-list pointer) or in file lookup: the
1500 m far clip and x8 terrain LOD were added without enlarging the renderer's
draw-record arena (0x40000 bytes at 0x402F98) and transformed-vertex buffer
(0x1a5e0 bytes at 0x402F9D, split 0xd2f0 at 0x402FC5; two 0x80000 pools at
0x402FCA/0x402FCF). The 8x binocular zoom overflows those pools and corrupts
memory. `i76_fixups` now multiplies all five pool constants by 16 in the same
step as the far clip (4 MB arena, 1.6 MB vertex buffer, 8 MB pools), as the
far-clip patch requires. Verified B zoom in T01 at 1920x1080 (mask visible,
toggle off, no fault), plus the T01 -> salvage save -> salvage/BRF -> T02
flow; 640x480 zoom is unchanged.

### CB poetry hand-with-radio in the 3D cockpit

Pressing C runs the CB "poetry" routine (`sub_0049C4A0` queues the GDSGC /
POSTA voice lines and the CB queue toggles the hand animation flag
`0x54A414`, loading `zcbh3101`/`zcbh3102` hand-with-radio frames through
`sub_00459DA0`). Stock draws the 2D hand sprite only as part of the 2D dash
instrument overlay (`sub_0045BE20` at 0x45C314), so it appears after F1
switches from the 3D cockpit to the 2D dash. The 3D cockpit now also draws
the same bottom-centred hand sprite over the 3D view while the player's CB
line is active (`i76_poetry_hand_3d`, called from both render paths after
the 3D flush; the 2D dash still draws its own copy). Verified the hand
animation in both the 3D cockpit and 2D dash when pressing C in T01.

### B zoom ground flicker (terrain footprint hull)

In B weapon zoom the ground could flicker away for a frame, showing the blue
sky below the distant terrain. The terrain setup (`sub_004929B0`, called from
`sub_00490A00` at 0x490B1E) builds the view's ground footprint as the convex
hull of the eye and the four far-plane corners, then `sub_004911E0` culls
near quadtree nodes outside its planes. Its angle-sorted gift wrap drops a
hull vertex on near-degenerate point sets; the zoom's narrow FOV clusters all
four far corners along one ray, so the stock hull regularly omitted the eye
and culled the ground around the car. `i76_terrain_hull_fix` (patched after
the setup call) rebuilds the same five points with a monotone chain in
doubles and writes the planes in the exe's format. `I76_TERRAIN_HULL_FIX=0`
disables it. Verified B zoom driving in T01 at 1920x1080 and 1920x1200 with
no ground drop-outs, plus the T01 -> salvage save -> salvage/BRF -> T02 flow.

## Glide 3D renderer path: host glide2x shim and backends

Interstate '76 ships both a DirectDraw 8bpp software 3D rasteriser
(`ZDX5DRAW.DLL`) and a 3dfx Glide renderer plugin (`ZGLIDE.DLL`), selected by
the game's `-glide` command-line flag. The recompiler now lifts `ZGLIDE.DLL`
as a fifth module (`tools/gen/modules.py`: base `0x01C00000`, stamp
`0x34F77CBA`, on demand, 879 functions) and supplies the 39 `glide2x.dll`
exports directly from the host (`src/host/glide.c`) instead of chaining
through an external wrapper.

The host argument parser forwards guest arguments (`--` ends host options)
and the host appends `-glide` to the guest command line when absent, so the
hardware path is the default while `-glide` remains idempotent. `msvcrt.c`
builds the guest `argc`/`argv` from that real command line.

`glide.c` is backend-agnostic: it decodes ZGLIDE's 60-byte `GrVertex`
(screen x/y/z, iterated r/g/b, ooz, a, oow and TMU0 sow/tow/oow), subtracts
the 786432 px x/y bias, decodes the 20-byte `GrTexInfo`, maintains the Glide
state (combine, alpha combine, blend, chroma, fog, clamp/filter, render
buffer), converts `ARGB_1555`/`RGB_565`/`ARGB_4444`/`P_8` textures and caches
them by TMU address. Triangles are batched by state and drawn into two
offscreen RGBA targets sized to the selected render mode through a small
`glide_backend_t` interface:

- `glide_gl.c`: headless EGL/GLES2 backend (FBO targets, GLSL combine/blend
  shader, RGBA-to-RGB565 readback) as the OpenGL baseline.
- `glide_vk.c`: headless Vulkan 1.0 backend (dynamic `libvulkan.so.1`,
  SPIR-V shaders in `glide_vk_spv.h`, offscreen images, cached descriptor
  sets and pipelines, host-cached staging for fast readback/upload).
- `glide_d3d.c`: Direct3D 11 backend gated to Windows builds (MinGW
  cross-compile checked; runtime not tested on Linux).
- `glide_soft.c`: CPU rasteriser fallback (bilinear/point sampling, chroma
  and alpha discard, combine, blend, clear/read/upload).

`grLfbLock`/`grLfbUnlock` read the RGB565 front buffer into the guest LFB so
ZGLIDE's 2D HUD/menus/FMVs compose over 3D, then upload edited regions back.
`grBufferSwap` swaps the two offscreen targets, composes the front-buffer
RGB565 frame and hands it to the patched SDL presenter (and `--shot` /
`I76_AUTO` screenshots); the presenter skips duplicate pacing because the
Glide swap already paces through `i76_fps_gate()`. The Graphics API setting
(`software`/`opengl`/`vulkan`/`direct3d`) selects the Glide backend live via
`i76_glide_set_api`; a live switch preserves both targets via an RGB565
round-trip and lazily re-uploads cached textures, and an unavailable backend
falls back to software.

Verified headless T03 (night mission) with the save-load recipe: OpenGL
renders 2008 frames/7.3M triangles, Vulkan 936 frames/3.0M triangles at
~117 fps (readback ~0.8 ms, upload ~0.85 ms), software ~21 fps; all three
produce matching scene screenshots (sky, terrain, road, car, headlight beam,
cockpit) and clean 2D overlay. Live opengl -> vulkan -> software -> opengl
switching inside a running mission kept rendering and preserved the frame,
windowed SDL presentation works, and the software fallback runs the same
scene. The default T03 run exercises ZGLIDE's `ARGB_1555` textures and
`P_8`/`RGB_565` conversion paths; screenshots are in `/tmp/opencode/gl_t03`,
`/tmp/opencode/vk_t03`, `/tmp/opencode/soft_t03`.

### T03 night headlights

In Glide mode the game's light emitter `sub_00427370` calls `Render(5)` twice
with the light's vertex list and material descriptor. The game resolves the
descriptor texture through `sub_0042F6B0(2, arg4)` and draws two textured
passes in the 8bpp software renderer (multiplicative and additive flags).
ZGLIDE dispatches Render command 5/6 to `sub_01C01DDF`, which ignored the
material descriptor: it set a constant white colour, untextured combine and
`grAlphaBlendFunction(2,4,0,0)`, drawing flat hard-edged additive polygons
instead of the beam.

The light material is a palette-indexed 64x128 texture (`material+8` pixel
indices, `material+0xC` luma palette table, transparent index `0xFF`); ZGLIDE
converts it to an `ARGB_1555` buffer in `sub_01C01090` and fills `GrTexInfo`
in `sub_01C02B40`. Two `i76_fixups` changes in `run_lift.py` repair the path:

- `sub_01C01DDF` (the Render dispatcher's embedded command handler and its
  standalone entry) now binds the descriptor texture and draws it through
  ZGLIDE's textured emitter `sub_01C02720` (`0x01C1E300` vertex context)
  with additive `SRC_ALPHA`/`ONE` blending, matching the software light pass.
- `sub_01C02B40` computed the LOD from the material width only, so a 64x128
  aspect-1x2 texture was uploaded as LOD 2 (32x64 texels) while 8192 bytes of
  converted data were supplied; the shim read only a quarter of the texture.
  The LOD now uses the larger of width/height, uploading the full 64x128
  image.

Verified T03 save-load rendering on OpenGL, Vulkan and the software Glide
backend: the textured light pool reaches ahead of the car as in the software
renderer, with the 2D HUD overlay intact and save files unchanged.

### Resolution modes on the Glide renderer

Once `-glide` became the default 3D path, the shell Graphic Detail resolution
row stopped changing from `640X480`.  The Glide renderer initialization
(`sub_00433DF0`, reached via `sub_00476000` -> `sub_004314C0(1)` ->
`sub_00433DF0` -> `sub_00434100`) cleared the EXE resolution-table flags at
`0x4F9E08` entries 1..8 (`0x00433F80`) and re-enabled only the entry matching
its hardcoded 640x480 size (`0x00433F90` scan).  The shell resolution click
handler (`sub_01011F20`) cycles indices 1..7 while skipping entries whose
`+0x00` availability flag is zero, so it only ever saw index 5.

The Glide wrapper also hardcoded 640x480 in several places: `sub_00433DF0`
stored 640/480 into the render context (`[ebx]`, `[ebx+4]` packed height, and
the `[ebx+0x6C/0x70]` / `[ebx+0xCC/0xD0]` rects), `sub_00434100` wrote
`0x608400/0x608404` and the ZGLIDE device rect as `0x280`/`0x1E0` and
`0x27F`/`0x1DF`, and `sub_00434340` built its surface rect from the same
constants.  Separately, the per-frame frame-border draw `sub_0042CD90` drew
1px dark strips along x=639 and y=479 at fixed 640x480 coordinates, leaving
an L-shaped seam in the middle of every widescreen Glide frame.

Fix:

- `src/host/display.c` exposes the selected mode's render dimensions via
  `i76_display_render_w()`/`i76_display_render_h()` (and float-bit helpers
  for `sub_0042CD90`).
- `run_lift.py` `i76_fixups()` patches `sub_00433DF0` to use the selected
  render size and mark every resolution entry available, `sub_00434100` and
  `sub_00434340` to build the surface/device rects at the selected size, and
  `sub_0042CD90` to place its border strips at the selected render edges.
- `src/host/glide.c` sizes its RGB565 LFB/present buffers and targets from the
  selected render size; `grSstWinOpen` reinitializes the backend when the
  render size changes, and `grLfbLock`/`grLfbUnlock`/`grBufferSwap` use the
  current dimensions, so Vulkan, OpenGL and the CPU software backend all
  render at the selected size.

Verified: the shell Graphic Detail resolution row cycles all seven labels
(`1280X720 -> 1280X800 -> 1920X1080 -> 1920X1200 -> 1024X768 -> 1600X900 ->
640X480`) and Done persists the index in `I76PLYR.DEF` (`+0x40`); all seven
modes render on the Glide path at their expected render sizes (1824x1024,
1632x1020, 1024x768, 1600x900, 640x480, 1280x720, 1280x800) with no 640x480
seam; TRAINING HUD/mirror render correctly at 1280x720, 1824x1024 and
1632x1020, and T03 headlights/2D overlay work at 1280x720 on Vulkan, OpenGL
and the CPU software backend.  Save files were verified unchanged.

### In-game pause menu, Graphic Detail input and Esc reset fix

After the Glide resolution work, the in-game Options Menu (Esc) loaded the
stock 320x200 UI variant on our replacement modes 6/7: `0x4F8AAF` selects the
form set per resolution index and used `'3'` (tiny 128x180 notepad) for
indices 6/7 instead of `'6'` (the 640x480 forms).  The menu drawing/font/map
code also treated resolution indices >=6 as the tiny-asset path
(`base6x74.fnt`/`base6x7.fnt`, `zbk_320` maps, compressed rows).  Two fixes:

- `src/host/display.c` sets `0x4F8AAF` entries 1..7 to `'6'` in
  `patch_resolution_table()`.
- `run_lift.py` `i76_fixups()` raises the font branch thresholds (`cmp mode,
  6/7` -> `8/9`) in `sub_00402B30`, `sub_004031F5`, `sub_0040320B`,
  `sub_00404E00` and the `< 6` UI threshold to `< 8` in `sub_00459910`,
  `sub_0045E2B0`, `sub_0045E820`, `sub_004679A0`, `sub_004953E0`,
  `sub_00496870`, `sub_00496AB0`, `sub_004972D0`, `sub_004973CA`,
  `sub_004A45C0`, so modes 1..7 use the large UI/font/map path.

Mouse clicks in the full Glide picture were also dropped beyond the guest
HWND's 640x480 client rect by win32hle's `hle_input_mouse` (`hle_window_at`),
leaving the right side of rows and the Done/Cancel footer unreachable in
1280x720/1280x800/1920x1200 modes.  `tools/patch_user32.py` builds a patched
copy of `pcrecomp/runtime/win32hle/user32.c` in the build dir: points outside
all guest windows fall back to the main window with the picture coordinates
unchanged.  `CMakeLists.txt` compiles that copy.

Closing the pause menu also reset Fullscreen/API/FPS to the static defaults:
the EXE form Done/Cancel dispatcher hooks at `0x004979A0`/`0x00497A30` call
`i76_exe_done()`/`i76_exe_cancel()` for generic row actions, and pause-row
clicks/Esc fired them while no Graphic Detail form was active.
`src/host/display.c` now tracks an active Graphic Detail form
(`g_exe_gd_active`, set/cleared in `i76_exe_form_open`), and Done/Cancel only
act while it is set; Done persists `I76PLYR.DEF` and Cancel restores the
backed-up Fullscreen/API/FPS.

Verified at 1280x720 (mode 6) and Vulkan: the pause notepad renders at the
normal 296x425 centred size with clean labels; clicking Graphic Detail opens
its full 14-row page; toggling Fullscreen, Cancel (restores immediately and
returns to the pause menu) and Done (persists the change to `I76PLYR.DEF`)
all work; closing the pause menu with Esc no longer logs or writes any
fullscreen/API/FPS reset.  Save files were unchanged.

### T03 headlight beams (200 m soft twin-lobe throw)

The night-mission headlight pool is the shared `HEADLT.MAP` hlight root
(`sub_00490640`, eight 12-byte local vertices): local z runs from 0 to 20 m
ahead of the lamp with a rounded far cap (`z=20` centre, `z=19.2/17` sides).
`sub_00490640` transforms that shared pool through each object's matrix
(`sub_00494DA0`) and emits it through `sub_004260D0`/`sub_00427370`.

The earlier x1.4/z2.0 stretch still looked like a flat white decal: the
shipped 64x128 teardrop light texture is a uniform pale-blue slab with a
hard outline, so stretching it washed the road texture out to white.  The
headlight rendering is now:

- `src/host/display.c` `i76_hlight_stretch(root)` scales the shared vertex
  pool once per load by x2.0 (width) and z10.0 (forward reach), giving a
  200 m throw with a narrow cone (the unscaled `z0~=20`/`z4~=0` check still
  rescales on mission reload).
- `src/host/glide.c` detects the converted 64x128 `HEADLT.MAP` upload in
  `grTexDownloadMipMap` (corner black + centre/bottom palette signature) and
  replaces it with a generated 256x512 RGBA beam texture: two hot lobes
  that diverge from the car and merge into a wide warm-white cone, with
  smooth lateral/longitudinal falloff to black at every edge and the far
  tip.  RGB carries the falloff because ARGB_1555 has 1-bit alpha.  Light
  batches (the 30/255-alpha engine light pass) get a 2.2x vertex-alpha lift
  in `encode_vertex` so the gradient is readable at night without blowing
  out the road; all backends sample the same generated texture.

Verified T03 save-load at 1824x1024 (Vulkan) and 1280x720 (OpenGL) and
640x480 (software Glide backend): the beam leaves the car as a soft
twin-lobe cone reaching the horizon, the road/terrain texture remains
visible inside it, and the old flat white washout is gone.  T01 and
TRAINING (day) are unchanged.

### In-engine cutscene hitch smoothing

Render interpolation already tracks the 24 Hz vehicle stepper, but a single
long presentation frame (window/Vulkan hitches in the real fullscreen
window; 163 ms measured in a host run) gave `simclock_StepperBegin` 3+
catch-up steps at once.  The interpolated car then advanced a whole step (or
more) on the next frame, which looked like the car skipping/regressing in
in-engine cutscenes after switching to the Glide path.

`i76_stepper_begin()` in `src/host/engine.c` now caches the per-frame
stepper `sim_dt` against an EMA of recent normal frame times: an outlier
frame (>2.5x the recent average) advances at the recent normal dt instead
of the hitch dt, preserving the interpolation phase; a sustained change
(e.g. FPS limit switch) is adopted after four frames.  Verified with a
simulated 163 ms hitch on the T01 intro: the largest displayed position
delta stayed ~0.32 units vs the 2.3-unit jump before, and normal 120 FPS
T01/T03 intros remain smooth.

### Glide texture cache and combine-state hardening

Two edge cases that could turn mission textures white or stale were fixed:

- Texture cache tables in `src/host/glide.c` and all backends were 4096
  open-addressed slots with no eviction.  A 2 MB Voodoo TMU tightly packed
  with 8x8/32x16 textures can span up to 16384+ 64/128-byte-aligned
  addresses over a long multi-mission session; once the table filled, new
  downloads were dropped and draws fell back to the white texture.  All
  four backends now use 32768 slots.
- `grTexDownloadMipMap` now flushes the current triangle batch before
  replacing a texture slot, so in-flight geometry can never sample a newly
  downloaded replacement texture at the same TMU address.

The combine shaders also had two Glide-spec gaps that could produce opaque
white or mis-blended surfaces in less common material states:
`state_uses_texture()` now recognises alpha-combine `SCALE_OTHER_*`/`BLEND`
modes that sample the texture, and the fragment shaders (Vulkan SPIR-V
regenerated with `glslc -mfmt=c`, OpenGL, Direct3D, software) implement
factor `LOCAL` for alpha combine and `ONE_MINUS_LOCAL` per channel.  These
changes were verified with T03/T01/TRAINING renders on Vulkan, OpenGL and
the software backend.

### Glide frame freezes (FPS 0 with the simulation still running)

On the Glide renderer, mission scenes could stall presentation for one or
more seconds while game logic (and audio) kept advancing; the screen stayed
on the last presented frame, so Esc changed the pause state but the pause
menu could not appear, and when presentation resumed the car had kept
moving and crashed.  The freeze was specific to the Glide path.

The lifted `ZGLIDE.DLL` manages the TMU texture heap itself with a bump
allocator (`[0x1C24210]`).  Our `glide2x` shim reported a 2 MB TMU
(`grTexMaxAddress` 0x1FFFF8), and ZGLIDE's texture builder `sub_01C02B40`
also carries a legacy Voodoo 1 "no texture across 2 MB" rule: once the next
allocation passes `[0x1C23D88] << 20` (initialized to 2 MB), it rewinds the
heap pointer to hardcoded 0x200000 and advances that boundary by 2 MB.
At a 2 MB TMU this makes allocations fail whenever a scene's new textures
push the bump heap past 2 MB: ZGLIDE requests a texture-cache reset
(`[0x1D7D278] = 1`), and `RefreshDisplay` (`sub_01C02EE0`) calls
`sub_01C017E0` to flush the whole texture cache **without calling
`grBufferSwap`**, then its 20-frame rewind counter (`[0x1D7D274]`) keeps
suppressing swaps while further texture allocations miss.  In a busy
mission the working set exceeds 2 MB, so consecutive flushes leave frames
unpresented for seconds while the simulation loop keeps running.  This also
matches the 0 FPS symptom: only `grBufferSwap`/presentation stops, not the
simulation.  (The MCI/CD-audio path was checked too: our host MCI shim
always accepts the cdaudio open/status queries and never blocks or retries,
so the Wine/GStreamer MCI retry loop is not involved.)

Fix:

- `src/host/glide.c`: `GLIDE_TMU_BYTES` is now 8 MB (0x800000; the
  `GrSstQueryHardware` tmuRam field reports 8 MB and `grTexMaxAddress` is
  0x7FFFF8).  The host texture cache already keys 24-bit TMU addresses and
  holds 32768 slots, so the larger address range needs no other shim change.
- `run_lift.py` `i76_fixups()`: skips ZGLIDE's hardcoded 2 MB texture-heap
  rewind in `sub_01C02B40` (`jne +0x26` at 0x1C02C9A -> unconditional jump
  to the post-rule block at 0x1C02CC2), so the heap uses the full 8 MB
  instead of rewinding over resident textures.

Verified with a campaign save (save002) loaded through the shell and driven
with firing: with temporary instrumentation the heap peaked at 0x373780
(3.6 MB, above the old 2 MB limit) with zero ZGLIDE cache-reset flags and
zero skipped refreshes, steady ~120 fps at 1824x1024 Vulkan; before the
change the same scene hit the boundary rewind at frame 701 and flushed the
cache.  The pause menu still draws and the cockpit roof renders in the same
mission.

### Missing 3D cockpit roof/top band on Glide

The cockpit frame (A-pillar, roof/headliner band, lower frame) is emitted as
ZGLIDE Render command 0xF 2D colour-indexed polygons (`sub_004260D0` ->
`0x4282E0`, flags 0x001, palette indices 0xFA/0xFC).  ZGLIDE's command 0xF
handler sets `grColorCombine(LOCAL, ...)` for those polygons but leaves the
alpha combine state and bound texture from the previously drawn textured HUD
polygon (`SCALE_OTHER, ONE, CONSTANT, TEXTURE`).  Our backends' batch state
set `chroma_enable = has_texture && chroma_mode == ENABLE`; because
`state_uses_texture()` also looks at the alpha combine, the coloured roof
triangles sampled whatever stale texture happened to be bound (the mirror
texture 0x165380, damage/ammo panel 0x18D380, etc.) at UV (0,0), and the
fragment shaders discarded fragments whose alpha was < 0.5 or whose RGB
matched the chroma key.  Which texture was left bound before the roof
polygons varied by frame/scene, so the roof band was missing or corrupted
while the A-pillar survived when the stale texture happened to be the 8x8
solid 0x0E1280.  Logging `grDrawTriangle` at swap 2080 showed the roof
triangles were being submitted (with the stale texture) and dropped by the
chroma/alpha test.

Fix: `src/host/glide.c` now computes `combine_uses_texture()` for both RGB
and alpha combine states and `blend_uses_alpha()` for the blend factors, then
enables chroma/alpha discard only when the texture actually contributes to
the output: the RGB combine reads the texture, or the alpha combine reads
the texture and blending uses alpha.  Coloured 2D polygons whose RGB combine
is `LOCAL` with blending off ignore the stale texture; textured HUD/light
draws keep their chroma cutout.  Verified in TRAINING and a loaded mission at
1824x1024 Vulkan: the full dark roof band renders across the top behind the
HUD instruments, the A-pillar and gauges are unchanged, and the pause menu
still renders.

### In-game pause/options mouse alignment on 16bpp Glide modes

The in-game Esc pause menu and its Play Options / Graphic Detail / Audio
Control pages are EXE UI forms (`0x654A20`, rows at `0x4FC7B0`) drawn at 1:1
form pixels centered in the active render rect (`0x5DCEDC..0x5DCEE8`), which
in Glide mode is the render size (1824x1024 for mode 1, 1632x1020 for mode 2).
Their hit-testing entry `sub_004972D0` receives the WndProc mouse `lParam` and,
because `-glide` leaves both `[0x4F9F20]` and `[0x504BF8]` non-zero, scales
the coordinates from display-mode space to render space using the resolution
table (`x * renderW / displayW`, `y * renderH / displayH` at
`0x00497320..0x0049736A`). That is correct for a real DirectDraw game, whose
mouse messages arrive in display-mode coordinates.

In the old 8bpp DirectDraw path, `hle_dd_frame` is the display-sized primary
surface, so win32hle's `screen.c` `to_game` already mapped the window mouse to
display coordinates. With the 16bpp Glide path, `i76_glide_get_frame` returns
the render-sized RGB565 LFB; `screen.c` mapped the window mouse to those
render pixels and the game then scaled them a second time by
render/display (~0.95 on 1920x1080, ~0.85 on 1920x1200). Modes where display
and render sizes match (640x480, 1024x768, 1600x900, 1280x720, 1280x800) had a
ratio of 1 and were unaffected. At 1920x1080, clicking the visible
"Graphic Detail" row at render (850,462) was treated as (~807,438), activating
the row above ("Play Options").

Fix: `tools/patch_screen.py` detects when `present()` got its frame from
`i76_glide_get_frame` and then calls the new `i76_mouse_display_size()` in
`src/host/display.c`, which sets the presenter's mouse coordinate space
(`g_src_w/g_src_h`, also used by `to_game` and the inverse `SetCursorPos`
warp) from the game's active resolution index (`[0x5DD360]` in the EXE's
resolution table: mode 1 = 1920x1080, mode 2 = 1920x1200, etc.). Presentation
and aspect scaling still use the local Glide render dimensions, and
DirectDraw/GDI frames are unchanged.

Verified at 1920x1080 (render 1824x1024): clicking the visible Graphic Detail
table cell in a scripted T01 run with raw render coords (850,462) opened Play
Options before the fix; after the fix the corresponding display-mode click
(895,487) opens the Graphic Detail form (screenshot checked), and the real
SDL-window mouse clicks on the pause menu/options work. For scripted
`I76_AUTO` clicks in modes where display != render, pass display-mode
coordinates (e.g. 895,487 for render 850,462 at 1920x1080). User saves/config
were restored and hash-checked afterwards.

## In-game music: GOG MP3s, BIN/CUE CDDA and the MCI track table

The host's MCI CD-audio device never played anything before this fix. The
game builds its track table in `sub_004249A0` from
`MCI_STATUS_POSITION` queries with `MCI_STATUS_ITEM|MCI_TRACK` (item 2, flags
`0x110`, track 1..17) and stores each answer as that track's TMSF start
position. `src/host/mci.c` ignored `MCI_TRACK` and returned the current
playback position instead: at startup that was lba 0, which `cur_fmt()` turned
into TMSF track 1 / 0:00:00 (`0x01000000`) for every track. `sub_00424670`
then asked `MCI_PLAY from=0x01000000 to=0x01000000`, which decoded to lba 0..1
(one data sector, silence), so menu/mission music requests always played
nothing. The fix answers per-track `MCI_STATUS_POSITION` with the track start
in the active time format (`track << 24` for TMSF), and unifies the track
table/TMSF/MSF/millisecond conversions for both music sources. `MCI_PAUSE`
now reports `MCI_MODE_PAUSE` (529) instead of STOP and `MCI_STOP` clears
`cdda`'s pause state, so the game's pause/resume state machine sees the right
mode.

Two sources are supported:

- **GOG MP3 music** (`src/host/mci.c`): reads `<game>/music/2..17.mp3` (or
  `<game>/app/music`), decoded by the CC0 `third_party/minimp3` headers in a
  stream queue inside the SDL audio callback, with linear resampling to the
  device rate. The GOG files are rips of the original Red Book disc, but
  GOG's `3.mp3`/`15.mp3`/`16.mp3`/`17.mp3` are disc tracks 17/16/3/15 (lengths
  match `I76_CD2.BIN`: 60.05 s, 62.24 s, 127.45 s, 59.21 s). The backend maps
  engine disc track `N` to the matching file (`3->16`, `15->17`, `16->15`,
  `17->3`, identity for 2, 4..14), keeps a virtual 17-track TOC (track 1 is
  the data track, 171390 silent sectors) using each MP3's decoded duration,
  and seeks/seams across track boundaries for multi-track runs. It is the
  default when a complete MP3 set exists.
- **BIN/CUE CDDA fallback** (pcrecomp `runtime/cdda` on
  `Disc Images/I76_CD2.CUE`): used when no GOG music is present or when
  forced with `I76_MUSIC=cd`/`I76_CD_CUE`. `I76_MUSIC=gog|cd|off` and
  `I76_MUSIC_DIR` override selection; `I76_MUSIC_LOG=1` logs lifecycle/track
  choices and `I76_MUSIC_DUMP=FILE` dumps the mixed 44.1 kHz stereo s16 PCM.

Verified:

- Menu: GOG track 13 resolved to `game/music/13.mp3` (tracks 13..13, lba
  284130..294549); 8 s PCM dump matched the minimp3/ffmpeg decode of
  `13.mp3` sample-for-sample (maxdiff 0). With `I76_MUSIC=cd`, menu track 13
  resolved to lba 284085..294501 and its PCM matched raw `I76_CD2.BIN` track
  13 sample-for-sample (maxdiff 0).
- Campaign T01 -> salvage -> T02 recipe with `I76_MUSIC_LOG=1`: shell menu
  `track 13 -> 13.mp3`, T01 `track 2 -> 2.mp3`, return-to-shell
  `track 13 -> 13.mp3`, and T02 `track 3 -> 16.mp3` (Skeeter Gettin'
  Medieval, not GOG's rotated `3.mp3` Theme). The T02 tail of the PCM dump
  matched `16.mp3` from its first sample for 8.8 s (maxdiff 0).
- Pause/resume: sending the game's `WM_ACTIVATEAPP` deactivate/activate
  messages (`send:0x1C:0:0`, `send:0x1C:0:1`; the same path the Smacker movie
  player uses through `sub_004234A0`/`sub_004234E0`) logged `PAUSE`/`RESUME`;
  the GOG dump repeated T01's `2.mp3` with a 3.529 s silent gap and resumed at
  the exact next sample (maxdiff 0 after resume). CDDA pause/resume logged
  `PAUSE`/`RESUME`. (Esc's 0x10 Options Menu toggles normally in this Nitro
  1998 build without calling the CD pause path; focus loss and movies do.)
- `I76_MUSIC=off` still boots the front end; user saves/config (`I76PLYR.DEF`,
  `reconfig.spc`, `save002.cmp`, `savegame.dir`) were restored from the
  snapshot and hash-checked after testing. `game/music/` holds the base GOG
  installer's `2..17.mp3` files for the default GOG path.

## Built-in game-data importer

`src/host/importer.c` (wired into `src/host/main.c` before module loading)
imports the user's own game data into the per-user config directory:

- Linux: `$XDG_CONFIG_HOME/i76-recomp/game`, or
  `~/.config/i76-recomp/game` when `XDG_CONFIG_HOME` is unset.
- Windows: `%APPDATA%/i76-recomp/game` (falling back to
  `%USERPROFILE%/i76-recomp/game`).

When no data is present, the host auto-detects either source set in the
current directory, the executable directory, or their `Disc Images`/`discs`
subfolders (override with `--source DIR`):

- the three retail images: `I76_CD1.ISO` (ISO9660), `I76_CD2.BIN` with
  `I76_CD2.CUE` (MODE1/2352 track 1 data plus 16 audio tracks), and
  `Nitro_Pack_for_Interstate76.bin` with its `.cue` (MODE1/2352 track 1
  `UPGRADE/` overlay plus audio). CD1 base files are overlaid with Nitro's
  `UPGRADE/`, CD2 supplies `CUTSCENE/` and `MISSIONS/`, and the CDDA audio
  tracks are encoded to MP3 with the bundled fixed-point shine encoder into
  `music/` (CD2 track -> GOG filename remap `3->16`, `15->17`, `16->15`,
  `17->3`) and `nitro_music/` for the Nitro disc.
- the two GOG Inno Setup installers
  (`setup_interstate76_2.1.0.17.exe` and
  `setup_interstate76_nitro_pack_2.1.0.17.exe`): an in-process Inno Setup
  5.5.0 (unicode) reader walks the PE loader header resource, decompresses
  the LZMA1 header blocks (CRC32-chunked), parses the 5.5.0 headers and data
  entries, decodes LZMA2 chunks, reverses Inno's CALL/JMP executable filter,
  and writes the base `app/` files (movies renamed `smk/` -> `CUTSCENE/`) plus
  the Nitro installer's `zglide.dll` (matching the lifted ZGLIDE build; GOG's
  base installer ships an older ZGLIDE). Case-variant overlays overwrite the
  existing file.

If neither set is complete, the importer prints what is missing and prompts
for a folder or file path on stdin. `--data-dir DIR` overrides the config
root, `--import` forces a re-import, and `--game DIR` / existing test setups
bypass the importer. Nothing from the game is shipped in the repository or
release artifacts. Verified both import paths into clean config directories:
the built files/hashes match the source installers/discs, CD2 MP3 durations
match the disc tracks, the main menu and T01 mission render (at 640x480 and
widescreen modes), and MCI plays the imported music.

## Windows cross-build and Linux AppImage

`CMakeLists.txt` supports a mingw-w64 `x86_64-w64-mingw32` cross-build with
SDL2/SDL2_ttf mingw development packages (`-DSDL2_MINGW_DIR=...` and
`-DSDL2_TTF_MINGW_DIR=...`) and pcrecomp's `runtime/win32hle/win` POSIX
shim; the Windows executable links SDL2, SDL2_ttf, D3D11 and D3DCompiler
and is packaged with `SDL2.dll`, `SDL2_ttf.dll` and `libwinpthread-1.dll`.
The Linux release is packaged as an AppImage with SDL2, SDL2_ttf,
FreeType/HarfBuzz and their dependencies. The Windows build's built-in
importer, module loading and T01 mission rendering (software Glide backend)
were exercised under Wine; the AppImage was verified headless.
