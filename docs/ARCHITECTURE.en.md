# Architecture

[简体中文](ARCHITECTURE.md) · [한국어](ARCHITECTURE.ko.md)

## Boundaries

- The game is **AOT IL2CPP**, not Mono. The host never recompiles AOT code or replaces `GameAssembly` / `UnityFramework`.
- The source-built arm64 MonoVM provides JIT only for mod IL, bridged to the game IL2CPP domain through runtime symbols and interop assemblies.
- No IPA rewriting beyond injecting the dylib, no mod DLL changes, no changes to PC native multiplayer.
- No jailbreak: no bypass of OS protections; only the `CS_DEBUGGED` / `MAP_JIT` paths Apple reserves for debugging.

## Startup and load chain

```
Inject libnebula_standard.dylib
  ├─ Host constructor: symbol resolution, MonoVM init, dllmap, P/Invoke shims
  ├─ W^X page flipping and Dobby shim ready
  ├─ Register chained SIGSEGV / SIGBUS handlers (instruction-fetch fault + bad-branch redirect)
  ├─ Load BepInEx managed assemblies (core / prebuilt-interop / Cecil-patched output)
  └─ Enter BepInEx chainloader → PatchAll → Chainloader startup complete
```

## W^X and code page self-write

iOS enforces W^X on executable pages; UnityFramework `__TEXT` is a signed R-X page. The host combines:

- **Whole-page anonymization + thread freezing**: prevents other threads from fetching instructions mid-patch; `sys_icache_invalidate` keeps the instruction cache coherent.
- **`MAP_JIT` flipping**: segments switch between `vm_protect`, `prot=0x3 max=0x7 share=0`, and other states using a window page to reduce concurrency races.
- **Handler fallback**: on instruction-fetch faults, checks page protection to decide whether to flip back to RX, up to 4096 times; logs `[R261] 取指fault` for path tracing.

## Unified bad-branch dispatch (R260 – R294)
On device, AOT code can be hijacked and fetch instructions from zeroed or garbage data pages. The criteria converged to:

| Condition | Meaning |
|---|---|
| `x16/x17 == PC` | Typical bad-branch register signature |
| `pc_bad260` | PC and `pc-4` both readable and all zero; a read failure is handed to R261 instruction-fetch fault instead of hijacking valid prologues |
| `pc_noexec265` | PC page `max_protection` lacks `VM_PROT_EXECUTE`, covering both all-zero and non-zero garbage landing pages |
| `pc_udf267` | PC page is readable and the upper 16 bits of `*(volatile uint32_t *)PC` are 0 (ARM64 `UDF` undefined-instruction space), covering string/ASCII data pages whose `max` still includes X |
| `r269_pair` (64 slots in R270) | The `(LR, target)` pair is confirmed at ≥2 hits and never evicted; legitimate JIT W^X instruction-fetch faults never have `x16/x17 == PC` |
| Restore full 16-byte AOT entry + equivalent redirect + hang sampling (R274) | Only when `bl=0x94011ea4` and the target entry matches the `add x17,x17,#imm; br x17` bad stub, restores all 16 verified IPA `0x1a8e4b8` original bytes (`a9be4ff4 / a9017bfd / 910043fd / aa0003f3`) via dual-map RW alias with per-word readback and icache flush (zero file I/O / malloc in handler), fixing residual hook stub tails left by R273's 8-byte restore; then redirects PC only to the real `bl` target decoded from `LR-4`, leaving LR/sp/registers untouched and never skipping an AOT call, keeping load path and multiplayer state identical to PC; R276 additionally restores the `adrp x17` at `target-4` (`0x9025f551` → IPA `0x17ffce4b`), 20 bytes total with per-word readback, fixing R274's hang from leaving `4B4` unrestored; on restore a pure-mach background thread loops forever dumping all threads' `pc/lr/sp/fp/x16/x17` plus the current 5 words from `target-4` every 1s (fixes R274's sampler expiring after 30s; no mono attach/dladdr, works under deadlock); retains global 65536 cap, drift throttling and convergence diagnostics |
| `pc_unmapped270` / target spin (R270) | Unmapped PC pages also count as bad jumps; no image/shared restriction on LR or target (R-X + non-zero/non-UDF instruction only); if the target is transiently inside a W^X window, spin 512×100µs and recheck, falling back to LR only when decoding or the target persistently fails |
| Zeroed stack / RW data page garbage | Supporting scene evidence |
| `LR` in UnityFramework R-X page | Ensures `LR-4` evidence is trustworthy |
| CPU read of `LR-4` | In chained handlers `vm_read_overwrite` on `__TEXT(share=1/prot=5)` succeeds but fills zeros; must use `*(volatile uint32_t *)(lr-4)` |
| Decode `bl imm26` / `blr Xn` | Correct `ucontext` PC to the real target, leave `LR` untouched; no page flip, no hook change, no AOT or mod modification |

R266 raised the bad-branch cap from 256 to **4096**, matching the R261 instruction-fetch fault cap to avoid stalling when the cap is reached.

## Dobby shim

- `R60`: Dobby is statically linked into the main dylib; otherwise chainloader throws `DllNotFoundException`.
- `R61`: BepInEx6 IL2CPP `DobbyDetour` uses two-phase `DobbyPrepare` / `DobbyCommit`, provided by `nebula_dobby_shim.c` over `DobbyHook`.
- `R96b`: `DobbyDestroy` must be the shim no-op version with upstream `dobby.cpp.o` excluded; otherwise `UndoImpl` calls upstream `DobbyDestroy` → `DobbyCodePatch` and writes back to signed code pages, causing `SIGSEGV`.
- `R85`: `kernel32.dll` is dllmapped to the main dylib itself; `GetModuleHandle*` / `GetProcAddress` no-op stubs are force-exported.
- `R64c`: `_SystemNative_IsATty` is force-exported so CoreLib P/Invoke resolves.

`build_ios.sh` checks every symbol above and refuses to produce an artifact if any is missing.

## Cecil IL patch (R266 – R268)

`tools/patch_trycast_classptr` applies an idempotent build-time IL patch to `Il2CppInterop.Runtime.dll`:

- In `Il2CppObjectBase.TryCast<T>()` and `UnboxUnsafe<T>()`, when `Il2CppClassPointerStore<T>.NativeClassPtr == 0`, fall back to `GetNativeClassPointer(typeof(T))` and write back the class pointer.
- All three of `TryCast<T>()` / `Cast<T>()` / `UnboxUnsafe<T>()` guard `this == null -> return default(T)` at entry, fixing the NRE when `UnityAction`2.op_Addition` calls `Cast` on a null delegate; matches PC semantics for null operands.
- **R268 injection order**: the R266 prefix must be inserted before the null-`this` guard, with the guard `brtrue` targeting the prefix entry (not `orig`); otherwise non-null `this` skips the `NativeClassPtr` fallback, which caused the R267 `TryCast[Object]` `ArgumentException` regression. Verification runs on the final IL layout.
- The normal path branches directly to the original entry via `brtrue` with zero extra cost.
- The patch includes IL stack self-checks; the build refuses to output if `dotnet`, `BEPINEX_CORE_DIR`, or the tooling is missing.

## Known limitations

- Still no release candidate. On-device verification past `Chainloader startup complete` into the full game startup flow is ongoing.
- Emulation and desktop smoke tests cannot replace on-device verification; AOT bad branches and W^X races only appear on device.

## MethodInfo readability guard (R125 → R294c)

`vm_region_64` returns the first region start at or above the queried address, so the check must be `a <= page < a+sz` (not `a == page`), plus a 16-byte `vm_read_overwrite` probe covering `methodPointer@+8`; before R294c this misclassification made `il2cpp_runtime_invoke` always return 0.
On top of this guard, R295 adds `nebula_method_resolve`: when `methodPointer==0`, rebind via `il2cpp_method_get_name` / `il2cpp_method_get_declaring_type` / `il2cpp_method_get_param_count` + `il2cpp_class_get_method_from_name`; normal path returns the original pointer.
R296 removed the disabled `il2cpp_resolve_icall` dead branches from R291–R293 and unified the rebind logic into `EmitBynameRebind`; build-side `run_patch` keeps all 40 patch calls and args identical.
