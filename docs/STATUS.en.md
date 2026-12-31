# On-device status and verification

[简体中文](STATUS.md) · [한국어](STATUS.ko.md)

> Last updated: 2026-12-31 / R272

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
| R268 | R267 on-device retest exposed a Cecil IL regression: `brtrue -> orig` skipped the R266 prefix, restoring `TryCast[Object]` `ArgumentException` and a 4096/4096 bad-branch cascade; injection order and final-IL stack verification fixed |
| R269 | R268 on-device `BUILD=eb68073b3ba4`: `Error loading [NebulaLoader]` gone, `mono_runtime_invoke` with no managed exception, `PatchAll seq=339 ok=330`, `Chainloader startup complete`, `sceneLoaded` launched the NOS coroutine; the same AOT `bl` swept a 1 MB anonymous data region in exact +0x790 steps 565/4096 times before PC landed on pointer data and leaked to UNKNOWN; added `(LR,target)` confirmation, pending retest |
| R272 | Equivalent redirect to the real `bl` target with zero skips/forgery (identical load path and multiplayer state to PC); global self-heal cap 65536 including confirmed pairs, per-LR drift-chain trace throttling, `pc_back` write-back and target-entry machine-code diagnostics every 1024 hits; pending retest |

## Current conclusion

- The BepInEx chainloader runs on device up to `Chainloader startup complete`.
- Instruction-fetch faults and bad branches all self-heal; no jetsam / `SIGKILL` in the logs — **not OOM**.
- Still not a release candidate: R272 needs an on-device retest to confirm no GB-scale logs and continued startup into the lobby without skipping any AOT call.

## Next steps

1. R272 on-device retest: confirm `[host][R272]` banner, `[R272] 坏跳转对确认`, whether `[R272] 收敛诊断` `pc_back == target`, no GB-scale logs, lobby entry and PC-consistent multiplayer.
2. If uncovered bad-branch patterns remain, extend criteria using `[R270] 坏跳转退回LR`, `PC_CTX` and `LR-4` evidence.
3. Cross-check with [iceInEx](https://github.com/Aiden6652/iceInEx), the native iOS port of the official full BepInEx 6 chain; once iceInEx passes on-device verification, replace Ice star's load chain with it.
