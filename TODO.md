# TODO

- [x] Fix msvcrt `floor()` / `_isnan()` cdecl stack-argument ABI (TRAINING crash fixed, cockpit renders)
- [x] Fix intermittent mission timer hang via zeroed `HeapAlloc` override
- [x] Correct arrow scan codes and add keypad key names in `I76_AUTO`
- [x] Verify TRIP/TRAINING (A01, f20=2) renders cockpit and drives (throttle/steer/fire)
- [x] Verify AUTO MELEE entry-form (f20=4) flow still works after relift
- [x] Verify TRIP -> NEW TRIP starts the T01 campaign mission and renders/drives
- [x] Trace mission script VM, mission result path (successAll -> 0x4C2164=1), and post-mission shell flow (T01 salvage -> BUILD AND REPAIR -> T02 starts)
- [x] Verify Save Bookmark (writes `savegame.dir` / `save000.cmp`) and Load Bookmark (restores saved salvage/inventory state)
- [x] Add `I76_CTX` script-context dump knob; remove temporary debug instrumentation
- [x] Update `docs/NOTES.md`, `README.md`, `TODO.md`; stage and commit
- [ ] Investigate f20=5 session start and full 16-trip campaign completion
