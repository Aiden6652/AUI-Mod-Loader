# AUI Mod Loader

> ## Development paused (2026-12)
>
> Development is paused. There is no usable build and no release plan. Progress stops at the state described in "What does not work yet" below.
>
> Why: on devices like iOS 18.6 / M4, installing a hook means writing to UnityFramework's signed code pages, which the app cannot do itself — it has to go through the debugger to write the bytes (brk). When that helper script stalls it freezes the whole device, and in practice it freezes more often than it gets into the game. Under the constraints we set — no IPA changes, no mod DLL changes, behavior identical to PC multiplayer — there is no way around the debugger. Pushing further just gambles with the device, so we are stopping here.
>
> The repo and CI stay as they are during the pause; no new features. The technical details and the dead ends we hit are in the research docs in this repo.

Runs the PC BepInEx mods for Among Us directly on iOS. Development is paused — there is no release build.

Formerly Nebula-iOS-Port. The target mod is Nebula on the Ship (NOS), a BepInEx 6 + HarmonyX mod for Among Us.

This is local client-side research only. It has no official connection to Innersloth or the Nebula on the Ship authors, and does not touch the official servers.

[简体中文](README.md) · [한국어](README.ko.md)

## What works now

- Builds the injection dylib; passes on GitHub Actions
- Injects the dylib into a decrypted IPA, signs it, sideloads it
- On game launch, attaches a debugger to enable JIT, loads the Mono runtime, and hands the stock `nebula.dll` to BepInEx

## What does not work yet

The full flow on a real device is not working end to end. It gets through BepInEx patching, but crashes natively before reaching the main menu, and the music bridge still hits a null-pointer exception.

There is no usable build right now. Every dylib in the repo and in CI is for debugging, not a release candidate.

## How it works

Nothing in the game logic is rewritten. Nebula is a BepInEx/Harmony mod, HarmonyX weaves patches at runtime, and iOS disallows JIT by default. So we inject a dylib into the game, embed a Mono runtime inside it, bridge the game's IL2CPP, and let the stock mod run on iOS as-is. The mod code is untouched; the goal is for behavior to match PC.

- **Embedded Mono**: the dylib carries its own Mono runtime to provide JIT for the mod
- **IL2CPP bridge**: resolves `libil2cpp` symbols at runtime, reads and writes fields, grabs method pointers to install hooks
- **Hooks**: Dobby inline hooks. Writable JIT pages are patched directly; UnityFramework's signed code pages can only be written through the debugger (brk). That path can freeze the whole device and is the main reason this project is paused
- **JIT**: relies on attaching a system debugger to the game process. Once attached, the system sets `CS_DEBUGGED` and iOS allows JIT. This is the normal path iOS provides for debugging
- **APRR / TXM**: as we understand it, this does not bypass system protections — it only opens up the interface Apple reserves for debugging

## Multiplayer

The early iPad-to-iPad self-contained multiplayer is dropped. It had its own protocol, broadcast actions, and each side recomputed state locally.

Now the loader runs the same mod as PC. If the mod version and plugins match, multiplayer with PC works natively. Multiplayer comes from the mod itself; the loader does not add a separate layer.

## History

- First three days: rewrote Nebula (NOS) in C, with our own gameplay and network layer
- From day four on: switched to the current embedded-Mono loader that runs the stock mod. The early C code has been removed from the repo; only the Mono path remains

## Repo layout

```
src/mono_host/      embedded Mono host: loads Mono, JIT probing, startup transition, GC watchdog
scripts/            build and package scripts
tools/              injection and re-signing
.github/workflows/  build-ios.yml builds the host dylib, build.yml runs smoke tests
```

## Building

CI runs `build-ios.yml` to produce the dylib and `build.yml` for smoke tests.

A local build needs macOS with the Xcode iPhoneOS SDK: run `scripts/build_mono_ios.sh`.

## Injection and signing

```
./tools/inject.sh <decryptedIPA>
```

Signing must include `com.apple.private.skip-library-validation`. Without it iOS refuses to load the injected dylib: the game opens but the mod does nothing.

## Third-party components

The host dylib is compiled with a few open-source components, each distributed under its own license:

- Mono runtime: MIT
- Dobby (inline hook): Apache-2.0

The mod-side BepInEx, HarmonyX, and Il2CppInterop are not distributed by this repo; see their respective upstreams for licenses.

## License

GPL-3.0-only, see [LICENSE](LICENSE).
