# Logs and troubleshooting

[简体中文](TROUBLESHOOTING.md) · [한국어](TROUBLESHOOTING.ko.md)

## Rule out OOM first

**Do not treat this as memory exhaustion.** If the crash log has no jetsam event and no `SIGKILL`, instruction-fetch faults (`SIGSEGV` / `SIGBUS`) and bad-branch redirects are self-healing runtime exceptions from instruction fetch and W^X races, not OOM. Watching videos while sideloading is not evidence of OOM.

## Key log markers

| Marker | Meaning | Action |
|---|---|---|
| `[host][R294]` | Host version banner | Confirm you are testing the current build |
| `[R294] ... readable=0` | Legacy false negative before R294c; on `BUILD=2732157` trust `pageProt/pageMax/share`; by-name resolution takes effect only when `byname` appears with `readable=1` |
| `[R295] rebind failed` | IL2CPP name-based export unavailable or class pointer is 0; check the four pointers in `[R295] il2cpp symbols` |
| `[R294] ... icall` tags gone | R296 removed the never-taken icall dead branch; check `[R294] ... byname/method` and `[R295] ... baked` instead |
| `[R288] heartbeat` / `[R288] UnityDL` / `[R288] NebulaPump resolved` / `[R288] NebulaPump calls` / `[R288-M] NebulaPump drove managed coroutine frames` | Read-only 100ms main-queue heartbeat + 120Hz vsync probe; no Unity resume notifications posted |
| `[R278] t0 pulse` | `unique_pc` 高→Unity 在跑帧，问题在 NOS 协程/渲染；单一 PC→主循环停帧 |
| `PatchAll seq=339 ok=330` | BepInEx patch progress reached the end | Normal |
| `Chainloader startup complete` | BepInEx chainloader finished | Normal |
| `[R261] 取指fault ... prot=0x3 max=0x7` | Instruction fetch on a non-executable W^X page | Self-healed by page flip; low counts are normal |
| `[R270] 坏跳转重定向 kind=bl-target` | PC corrected to the real AOT target | Normal |
| `[R274] ... 16 字节 AOT 原指令` | Full 16 bytes restored from IPA with all four words verified; then the AOT function executes and the livelock disappears | `readback=NG` means dual-map write-back failed; if restored but no further logs, use `[R276] 卡死采样 alive` all-thread `pc/lr/sp/fp/x16/x17` dump and 5 words from `target-4` to locate the deadlock |
| `[R262] 退回LR取证` | Redirect conditions not met, fell back to LR | Inspect `lr-4` and PC page protection |
| `[R264] LR-4直读 cpu=... vm_kr=... vm=...` | CPU read of `LR-4` decoded BL | `cpu` differing from `vm` means `vm_read` filled zeros, the exact issue R264 fixes |
| `[R266]` Cecil patch log | `NativeClassPtr` fallback active | Normal |
| `ArgumentException: Il2CppSystem.Object is not an Il2Cpp reference type` | Proxy class `NativeClassPtr == 0` | Covered by R266 `TryCast` / `UnboxUnsafe` fallback |
| `Error loading [NebulaLoader]` | Mod loader failed to start | Read earlier PatchAll and bad-branch lines, not this line alone |

## Common symptoms

| Symptom | Cause | Fix |
|---|---|---|
| Game opens, mod does nothing | Signature missing `com.apple.private.skip-library-validation` | Re-sign with the entitlement |
| `DllNotFoundException: dobby` | Dobby not statically linked into main dylib | Rebuild with `build_ios.sh`, verify `DobbyHook` export |
| `EntryPointNotFoundException: DobbyPrepare` | `nebula_dobby_shim.c` not linked | Verify `DobbyPrepare` / `DobbyCommit` exports |
| `UndoImpl` write-back `SIGSEGV` | Upstream `DobbyDestroy` used instead of shim no-op | Verify `DobbyDestroy` export and absence of `DobbyGetVersion` |
| `EntryPointNotFoundException: IsATty` | `_SystemNative_IsATty` not exported | Force export in `build_ios.sh` |
| `GetModuleHandleW` not found | `kernel32` no-op stubs not exported | Verify all `R85` symbols |
| Stall after hitting bad-branch cap | 256 cap too low | Upgrade to R266 (cap 4096) |
| Valid AOT prologue misclassified | `vm_read` failure treated as all-zero | Upgrade to R262 or later (both PC and `pc-4` readable and all zero) |

## What to include when reporting logs

1. Full host log (including `[host][R266]` banner and `PatchAll` lines)
2. Last 50 `[R261]` / `[R260]` / `[R262]` / `[R264]` lines before the crash
3. Device model and iOS version (e.g. `iPad16,3 / iOS 18.6`)
4. Package / commit ID (e.g. `BUILD=5539fd131e3b`)
5. Whether JIT is enabled, sideload method, and whether the IPA was re-encrypted

## Build-time self-checks

`src/mono_host/build_ios.sh` enforces the following; failure aborts `.dylib` output:

- `mono_jit_init` / `mono_domain_assembly_open` / `mono_runtime_invoke` / `mono_gc_collect`
- `DobbyHook` / `DobbyPrepare` / `DobbyDestroy`
- `_SystemNative_IsATty`
- Full `kernel32` no-op stub symbol set
- `BEPINEX_CORE_DIR`, `dotnet`, and Cecil patch tooling present
- Exactly one `.dylib` in the output directory
| `[R284-M]` (tag stays `[R283-M]`) | `WrapToIl2Cpp ENTER` / `IME ctor ENTER` / `MoveNext ENTER` / `MoveNext RET=1/0`: ENTER without MoveNext = Unity is not driving the coroutine; RET=0/1 = coroutine runs, inspect `PreloadManager` |
| `[R283-IMG]` | Startup dyld image base table, paired with `[R277] fp#... [R283] <image>+0x<offset>` to attribute the t0 stall |
