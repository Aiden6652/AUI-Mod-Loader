# On-device status and verification

[简体中文](STATUS.md) · [한국어](STATUS.ko.md)

> Last updated: 2026-12-31 / R266

## Test environment

| Item | Value |
|---|---|
| Device | iPad16,3 (M4) |
| OS | iOS 18.6 |
| JIT | Enabled (debugger attached) |
| Game | AOT IL2CPP, stock IPA (only the host dylib injected) |
| Mods | Stock BepInEx 6 / HarmonyX mod DLLs, untouched |

## Verification timeline

| Version | On-device result |
|---|---|
| R260 | `Error loading` gone; `PatchAll seq=339 ok=330`; identified hijacked `bl`, corrected PC to the real branch target |
| R261 | `PatchAll seq=339 ok=330`; 19 instruction-fetch faults all self-healed; tightened W^X fault fallback |
| R262 | `PatchAll seq=336 ok=328`; 10 instruction-fetch faults all self-healed; stopped misclassifying valid AOT prologues |
| R263 | Five consecutive `LR-4` reads returned 0; located `vm_read_overwrite` filling zeros on `__TEXT` in chained handlers |
| R264 | `PatchAll seq=339 ok=330`, `Chainloader startup complete`; CPU read of `LR-4` decoded `0x94011ea4`, 2 bad-branch redirects to real AOT targets |
| R265 | `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 13 instruction-fetch faults all self-healed, 256 bad-branch redirects succeeded but hit the 256 cap; expanded criteria to non-executable PC pages |
| R266 | Cap raised to 4096; added `TryCast` / `UnboxUnsafe` `NativeClassPtr` fallback patch; CI build and on-device retest in progress |

## Current conclusion

- The BepInEx chainloader runs on device up to `Chainloader startup complete`.
- Instruction-fetch faults and bad branches all self-heal; no jetsam / `SIGKILL` in the logs — **not OOM**.
- Still not a release candidate: R266 needs an on-device retest to confirm the full startup flow is no longer blocked by the bad-branch cap or `NativeClassPtr == 0`.

## Next steps

1. R266 on-device retest: confirm `[R266]` banner, `PatchAll seq=339 ok=330`, and `Chainloader startup complete` followed by continued game startup.
2. If uncovered bad-branch patterns remain, extend criteria using `[R262] 退回LR取证` and `[R264] LR-4直读` evidence.
3. Cross-check with [iceInEx](https://github.com/Aiden6652/iceInEx), the native iOS port of the official full BepInEx 6 chain; once iceInEx passes on-device verification, replace ice star's load chain with it.
