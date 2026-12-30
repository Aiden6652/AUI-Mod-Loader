# Quick start

> For non-jailbroken iOS devices (iPad / iPhone) with debug JIT, plus a macOS or Windows machine for injection and re-signing.
> The current self-heal chain is R261/R265; CI packaging and on-device verification are in progress, no release candidate yet.

[简体中文](QUICKSTART.md) · [한국어](QUICKSTART.ko.md)

## 1. Get the artifact

Pushing the `iceinex` branch triggers the **Ice star (iceinex chain)** workflow; download the `iceinex` artifact and unzip:

```
libiceinex.dylib
iceinex/core/*.dll
iceinex/config/iceinex.cfg
native/libSystem.*.dylib
```

## 2. Prepare a decrypted IPA

You need a **decrypted (unencrypted) IPA** of the target game. Inject `libiceinex.dylib` into `*.app/` and copy `iceinex/core/` into `*.app/iceinex/core/` (read-only bundle; the host syncs to `Documents/iceinex/core` on first launch).

## 3. Re-sign

The signature must include:

- `com.apple.private.skip-library-validation`: otherwise iOS refuses to load the injected dylib
- `dynamic-codesigning`: required for debug JIT code-signing mappings

Install via SideStore / Sideloadly / LiveContainer.

## 4. Enable JIT and launch

Attach a debugger (StikDebug / debugserver) so the system sets `CS_DEBUGGED`, then launch the app. The host waits 60 seconds by default (`BEPINEX6_JIT_WAIT_MS` overrides); `BEPINEX6_IOS_UNITY_FRAMEWORK` can specify the UnityFramework path manually.

## 5. Plugins and logs

- Plugins: `$HOME/Documents/iceinex/plugins/`, configs: `$HOME/Documents/iceinex/config/`
- Host log: `$HOME/Documents/iceinex/iceinex-host.log` (`.prev` rotation keeps the previous crash scene)
- Exception logs go to `Documents/BepInEx`

Key log markers:

| Marker | Meaning |
|---|---|
| `chained crash handlers installed` | R261 W^X fetch-fault + R265 bad-branch redirect active |
| `[R261] 取指fault #N` | W^X page lacks X, flipped back to R-X and self-healed |
| `[R265] 坏跳转重定向 kind=...` | PC corrected to the real AOT target; `(n=%d/256)` is the current count |
| `[iceinex] ReadCode FAILED` | `vm_read` failed on an execute-only page; check page protection |

## Common pitfalls

- **Game opens, mod does nothing**: missing `com.apple.private.skip-library-validation`, or debugger not attached for JIT
- **Host stuck waiting for JIT**: `CS_DEBUGGED` not received within 60s; check sideload method and debugger attach timing
- **`global-metadata.dat` not found**: Unity layouts differ; `IOSNative.FindGlobalMetadata()` performs a multi-layout search
- **Not OOM**: without jetsam / `SIGKILL`, fetch faults and bad branches are self-healing — do not treat this as memory exhaustion

For mechanisms, see the [Porting checklist](PORTING.en.md).
