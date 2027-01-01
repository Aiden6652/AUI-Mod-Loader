# Quick start

> For non-jailbroken iOS devices (iPad / iPhone) with JIT enabled, plus a macOS or Windows machine for injection and re-signing.
> This is a development build; artifacts are for debugging, not a release candidate.

[简体中文](QUICKSTART.md) · [한국어](QUICKSTART.ko.md)

## 1. Get the host dylib

Download artifact `nebula-il2cpp-host-ios` from the **iOS 交叉编译 (arm64)** workflow in GitHub Actions and unzip `libnebula_standard.dylib`.

Or build locally (requires macOS + Xcode iPhoneOS SDK):

```bash
bash scripts/build_mono_ios.sh
bash src/mono_host/build_ios.sh "$HOME/mono-installs"
```

## 2. Prepare a decrypted IPA

You need a **decrypted (unencrypted) IPA** of the target game without secondary encryption. Prepare `libnebula_standard.dylib` and the BepInEx directory (`BepInEx/core/`, `BepInEx/plugins/`, etc.).

## 3. Inject and re-sign

```bash
./tools/inject.sh <decryptedIPA>
```

Required signing entitlements:

- `com.apple.private.skip-library-validation`: without it iOS refuses to load the injected dylib (the game opens but the mod does nothing)
- `get-task-allow`: allows a debugger to attach and enable JIT

Install by sideloading with SideStore / Sideloadly / LiveContainer.

## 4. Enable JIT and launch

Attach a debugger at launch so the system sets `CS_DEBUGGED` and iOS allows JIT (use the preconfigured `scripts/StikDebug-Nebula.js` or an equivalent debugger attach flow).

## 5. Read the logs

Host logs go to syslog and to log files under `Documents/` on the device. Key markers for on-device verification:

| Marker | Meaning |
|---|---|
| `[host][R277]` | Current host version banner |
| `[R294] heartbeat` / `[R283-M]` / `[R283-IMG]` | Read-only vsync heartbeat; `[R283-M] WrapToIl2Cpp ENTER`, `IME ctor ENTER`, `MoveNext ENTER/RET=1/0` show whether Unity drives the loading coroutine; `[R283-IMG]` image base table and fp-chain `<image>+0x<offset>` pinpoint the stall |
| `[R294] ... method/byname/icall` | Host hlog diagnostics: `readable` / `methodPointer` / `pageProt,pageMax,share` pin down baked MethodInfo readability and by-name resolution; BUILD=2732157 is R294c |
| `[R295] il2cpp symbols` / `[R295] rebind` / `[R295] op_Inequality baked` | Generic MethodInfo rebinding and static operator fallback diagnostics; BUILD=e8d09e6 is R295 |
| `[R294/R295] GameObject/Object by-name rebind` | R296 cleaned CI log line (old `[R294] GameObject icall direct-call` is obsolete; the icall branch was removed) |
| `[R278] t0 pulse` | 125×8ms Unity main-thread PC pulse per round (unique_pc / top5) separating running vs halted frames |
| `[R277] 分组` | Groups waiting threads by `(pc,lr,x16)` and dumps AAPCS64 fp chains + 8 stack words per representative to identify the awaited lock/port |
| `PatchAll seq=... ok=...` | BepInEx patch progress (`seq=339 ok=330` on R265 device) |
| `Chainloader startup complete` | BepInEx chainloader finished |
| `[R261] 取指fault` | W^X instruction-fetch fault, self-healed by page flip |
| `[R270] 坏跳转重定向` / `[R264] LR-4直读` | Bad AOT branch redirected to the real target |
| `[R274] ... 16 字节 AOT 原指令` | Full 16-byte entry restored from IPA bytes; with `readback=OK` the real AOT function executes (no skip) |
| `[R276] ... 20 字节 AOT 原指令` | 20-byte restore including `target-4` (`adrp x17 → b 0x1a81de0`); `readback=OK` lets the original function execute completely |
| `[R276] 卡死采样 alive` | After restore, loops forever dumping all threads' `pc/lr/sp/fp/x16/x17` and 5 words from `target-4` every 1s |
| `[R268]` Cecil patch log | `TryCast` / `Cast` / `UnboxUnsafe` null-`this` guard + `NativeClassPtr` fallback active |

Instruction-fetch faults and bad-branch log lines by themselves do not mean a crash. See [Logs and troubleshooting](docs/TROUBLESHOOTING.en.md).

## Common pitfalls

- **Game opens, mod does nothing**: signature is missing `com.apple.private.skip-library-validation`
- **JIT not enabled**: debugger not attached, or `get-task-allow` missing
- **BepInEx directory not found**: confirm `Documents/BepInEx` or the matching path inside the IPA contains core / plugins
- **Not OOM**: without jetsam / `SIGKILL`, instruction-fetch faults and bad branches are self-healing — do not treat this as memory exhaustion

For the underlying mechanisms, see [Architecture](docs/ARCHITECTURE.en.md).
