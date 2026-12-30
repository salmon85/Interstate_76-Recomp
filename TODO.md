# TODO

- [x] Fix msvcrt `floor()` / `_isnan()` cdecl stack-argument ABI (TRAINING crash fixed, cockpit renders)
- [x] Fix intermittent mission timer hang via zeroed `HeapAlloc` override
- [x] Correct arrow scan codes and add keypad key names in `I76_AUTO`
- [x] Verify TRIP/TRAINING (f20=2) renders cockpit and drives (throttle/steer/fire)
- [x] Verify AUTO MELEE entry-form (f20=4) flow still works after relift
- [x] Remove temporary debug instrumentation (`I76_INPUTDBG`/`CMDT`/`SCANDUMP`, direct gen hooks, timer dump)
- [x] Full relift (`src/recomp/gen/`), rebuild, re-verify both flows
- [x] Update `docs/NOTES.md`, `README.md`, `TODO.md`; stage and commit
- [ ] Continue campaign/mission bring-up: trip progression, mission completion, save/load, f20=5 session start
