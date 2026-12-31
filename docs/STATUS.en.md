# On-device status and verification

[简体中文](STATUS.md) · [한국어](STATUS.ko.md)

> Last updated: 2026-12-31 / R268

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
| R266 | Cap raised to 4096; added `TryCast` / `UnboxUnsafe` `NativeClassPtr` fallback patch; on-device cap no longer saturates; surfaced `TryCast[Object]` exception |
| R267 | On-device retest (Low Power Mode off): `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 283/4096 bad-branch redirects, `ArgumentException` gone; exposed null-`this` NRE in `UnityAction`2.op_Addition` and PC-on-UDF data-page crash |
| R268 | R267 on-device retest exposed a Cecil IL regression: `brtrue -> orig` skipped the R266 prefix, restoring `TryCast[Object]` `ArgumentException` and a 4096/4096 bad-branch cascade; injection order and final-IL stack verification fixed, pending retest |

## Current conclusion

- The BepInEx chainloader runs on device up to `Chainloader startup complete`.
- Instruction-fetch faults and bad branches all self-heal; no jetsam / `SIGKILL` in the logs — **not OOM**.
- Still not a release candidate: R268 needs an on-device retest to confirm `NebulaPlugin.LoadInternal` completes `sceneLoaded` registration and reaches the lobby.

## Next steps

1. R268 on-device retest: confirm `[host][R268]` banner, `[R268] 完成，patched=3`, `brtrue` targeting the R266 prefix entry in IL, no `Error loading [NebulaLoader]`, and continued startup after `PatchAll seq=339 ok=330`.
2. If uncovered bad-branch patterns remain, extend criteria using `[R262] 退回LR取证` and `[R264] LR-4直读` evidence.
3. Cross-check with [iceInEx](https://github.com/Aiden6652/iceInEx), the native iOS port of the official full BepInEx 6 chain; once iceInEx passes on-device verification, replace Ice star's load chain with it.
