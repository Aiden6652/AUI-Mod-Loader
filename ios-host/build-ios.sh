#!/usr/bin/env bash
# Build the iOS arm64 native host + complete BepInEx 6 core bundle.
#
# Usage:
#   bash ios-host/build-ios.sh <managed-dist-dir> <output-dir>
#
# <managed-dist-dir> must contain the DLLs produced by the managed build
# (BepInEx.Core, BepInEx.Preloader.Core, BepInEx.Unity.IL2CPP and dependencies).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MANAGED_DIR="${1:?usage: build-ios.sh <managed-dist-dir> <output-dir>}"
OUT="${2:?usage: build-ios.sh <managed-dist-dir> <output-dir>}"
CACHE="${CACHE_DIR:-$HOME/.cache/bepinex6-ios}"
MONO_VERSION="${MONO_VERSION:-8.0.32}"
MONO_INSTALL="${MONO_INSTALL:-$HOME/mono-installs}"
MIN_IOS="${MIN_IOS:-13.0}"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
CCBIN="$(xcrun --sdk iphoneos -f clang)"

mkdir -p "$CACHE" "$OUT"
rm -rf "$OUT/libBepInEx6IOS.dylib" "$OUT/BepInEx" "$OUT/native"
mkdir -p "$OUT/BepInEx/core" "$OUT/BepInEx/config" "$OUT/native"

echo "SDK: $SDK"
echo "CC : $CCBIN"
echo "MonoVM: $MONO_VERSION (patched source build)"

# ---------------------------------------------------------------------------
# 1. Build patched MonoVM from dotnet/runtime source (required on iOS)
#    Official libmonosgen-2.0.a asserts in mono_arch_init (sdb trampoline),
#    lacks iOS W^X JIT write-window flip and dllmap support.
# ---------------------------------------------------------------------------
if [ ! -f "$MONO_INSTALL/lib/libmonosgen-2.0.a" ] || [ ! -d "$MONO_INSTALL/include/mono-2.0" ]; then
    echo "compiling patched MonoVM from source -> $MONO_INSTALL"
    INSTALL="$MONO_INSTALL" bash "$ROOT/mono/build_mono_ios.sh"
fi
MONO_LIBS="$MONO_INSTALL/lib"
MONO_INC="$MONO_INSTALL/include/mono-2.0"

# Official .NET 8 MonoVM packages provide pure-IL BCL and iOS native shims.
fetch_nupkg() {
    local id="$1" lower dest
    lower="$(printf '%s' "$id" | tr '[:upper:]' '[:lower:]')"
    dest="$CACHE/${lower}.${MONO_VERSION}.nupkg"
    if [ ! -f "$dest" ]; then
        echo "downloading $id $MONO_VERSION ..." >&2
        curl -fsSL -o "$dest" \
            "https://api.nuget.org/v3-flatcontainer/${lower}/${MONO_VERSION}/${lower}.${MONO_VERSION}.nupkg"
    fi
    echo "$dest"
}

IOS_NUPKG="$(fetch_nupkg Microsoft.NETCore.App.Runtime.Mono.ios-arm64)"
OSX_NUPKG="$(fetch_nupkg Microsoft.NETCore.App.Runtime.Mono.osx-arm64)"

WORK="$CACHE/unpack-$MONO_VERSION"
rm -rf "$WORK"
mkdir -p "$WORK/ios" "$WORK/osx"
unzip -q -o "$IOS_NUPKG" 'runtimes/ios-arm64/native/*' -d "$WORK/ios"
unzip -q -o "$OSX_NUPKG" 'runtimes/osx-arm64/lib/net8.0/*' 'runtimes/osx-arm64/native/System.Private.CoreLib.dll' -d "$WORK/osx"

IOS_NATIVE="$WORK/ios/runtimes/ios-arm64/native"
BCL_DIR="$WORK/osx/runtimes/osx-arm64/lib/net8.0"

if [ ! -f "$MONO_LIBS/libmonosgen-2.0.a" ] || [ ! -f "$MONO_INC/mono/jit/jit.h" ]; then
    echo "FATAL: patched MonoVM native libs/headers missing in $MONO_INSTALL" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# 2. Collect static libraries (patched MonoVM + official CoreLib shims/ICU)
# ---------------------------------------------------------------------------
LIBS=()
FORCE_LOAD=()
while IFS= read -r line; do
    base="$(basename "$line")"
    case "$base" in
        libmono-component-debugger-static.a) continue ;;          # debugger is unused on iOS
        libmono-component-marshal-ilgen-stub-static.a) continue ;; # pure JIT needs full ilgen
        libSystem.Net.Security.Native.a) continue ;; # needs GSS (absent on iOS); official dylib used instead
        libSystem.*.a) FORCE_LOAD+=("$line"); continue ;;
        libicu*.a) FORCE_LOAD+=("$line"); continue ;;
    esac
    LIBS+=("$line")
done < <(find "$MONO_LIBS" -maxdepth 1 -name '*.a' | sort)

# CoreLib native shims + ICU come from the official iOS nupkg.
while IFS= read -r line; do
    base="$(basename "$line")"
    [ -f "$MONO_LIBS/$base" ] && continue
    case "$base" in
        libSystem.Net.Security.Native.a) continue ;;
        libSystem.*.a|libicu*.a) FORCE_LOAD+=("$line") ;;
    esac
done < <(find "$IOS_NATIVE" -maxdepth 1 -name '*.a' | sort)

MI_FULL=0; MI_STUB=0
for l in "${LIBS[@]}"; do
    case "$(basename "$l")" in
        libmono-component-marshal-ilgen-static.a) MI_FULL=1 ;;
        libmono-component-marshal-ilgen-stub-static.a) MI_STUB=1 ;;
    esac
done
if [ "$MI_STUB" -ne 0 ] || { [ -f "$MONO_LIBS/libmono-component-marshal-ilgen-static.a" ] && [ "$MI_FULL" -ne 1 ]; }; then
    echo "FATAL: marshal-ilgen must be full (got full=$MI_FULL stub=$MI_STUB)" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# 3. Rebuild Dobby (iOS execute-only flip, no brk) and strip upstream DobbyDestroy
# ---------------------------------------------------------------------------
DOBBY_A="$ROOT/dobby/libdobby.a"
if [ ! -f "$DOBBY_A" ] || [ ! -f "$ROOT/dobby/rebuild_dobby_ios.sh" ]; then
    echo "FATAL: ios-host/dobby/ incomplete" >&2
    exit 1
fi
echo "rebuilding Dobby iOS arm64 (vm_read / anonymous page / vm_write, no brk)..."
bash "$ROOT/dobby/rebuild_dobby_ios.sh"

AR_BIN="ar"
command -v llvm-ar >/dev/null 2>&1 && AR_BIN="llvm-ar"
NM_BIN="nm"
command -v llvm-nm >/dev/null 2>&1 && NM_BIN="llvm-nm"

# dobby.cpp.o defines upstream DobbyDestroy (writes back code page -> SIGSEGV on iOS).
# Our dobby_shim.c supplies the no-op DobbyDestroy + two-stage Prepare/Commit bridge.
DOBBY_A_CLEAN="$CACHE/libdobby_ios_clean.a"
cp -f "$DOBBY_A" "$DOBBY_A_CLEAN"
"$AR_BIN" d "$DOBBY_A_CLEAN" dobby.cpp.o
MEMBERS=$("$AR_BIN" t "$DOBBY_A_CLEAN" | wc -l | tr -d ' ')
if [ "$MEMBERS" -lt 50 ] || "$NM_BIN" -g "$DOBBY_A_CLEAN" 2>/dev/null | grep -q 'T _DobbyDestroy'; then
    echo "FATAL: Dobby archive cleanup failed (members=$MEMBERS)" >&2
    exit 1
fi
"$AR_BIN" t "$DOBBY_A_CLEAN" | grep -qx 'code-patch-tool-darwin.cc.o' || {
    echo "FATAL: patched code-patch-tool-darwin.cc.o missing" >&2; exit 1;
}
echo "Dobby ready: $DOBBY_A_CLEAN ($MEMBERS members)"

# ---------------------------------------------------------------------------
# 4. Compile the native host dylib
# ---------------------------------------------------------------------------
printf '*\n' > "$OUT/export_list.txt"

# shellcheck disable=SC2206
FORCE_ARGS=()
for a in "${FORCE_LOAD[@]}"; do
    FORCE_ARGS+=("-Wl,-force_load,$a")
done

echo "compiling ios-host/host.c -> libBepInEx6IOS.dylib"
"$CCBIN" -arch arm64 -isysroot "$SDK" -miphoneos-version-min="$MIN_IOS" \
    -O2 -fPIC -fno-exceptions \
    -I"$MONO_INC" \
    -dynamiclib \
    -Wl,-exported_symbols_list,"$OUT/export_list.txt" \
    "$ROOT/host.c" \
    "$ROOT/code_page.c" \
    "$ROOT/aapcs64_stub.S" \
    "$ROOT/dobby_shim.c" \
    "${LIBS[@]}" \
    "${FORCE_ARGS[@]}" \
    -Wl,-force_load,"$DOBBY_A_CLEAN" \
    -framework Foundation -framework CoreFoundation -framework Security \
    -lSystem -lc++ -lresolv -lz -liconv \
    -o "$OUT/libBepInEx6IOS.dylib"

# Verify critical exports are present in the final dylib.
# MonoVM symbols are statically linked and may be private extern (symbol table
# present via nm -g, not necessarily exported for dlsym); P/Invoke targets must
# appear in the exported (defined) symbol set (nm -gU on Darwin).
ALL_SYMS="$(nm -g "$OUT/libBepInEx6IOS.dylib" 2>/dev/null || true)"
for sym in _mono_jit_init_version _mono_domain_assembly_open _mono_runtime_invoke; do
    case "$ALL_SYMS" in
        *"$sym"*) ;;
        *) echo "FATAL: MonoVM symbol $sym missing from libBepInEx6IOS.dylib" >&2; exit 1 ;;
    esac
done
EXPORTED="$(nm -gU "$OUT/libBepInEx6IOS.dylib" 2>/dev/null || true)"
for sym in _SystemNative_GetEnv \
           _DobbyHook _DobbyPrepare _DobbyCommit _DobbyDestroy \
           _BepInEx6IOS_ReadCode _BepInEx6IOS_WriteCode \
           _BepInEx6IOS_MakeWritable _BepInEx6IOS_MakeExecutable \
           _BepInEx6IOS_WriteTrampoline _BepInEx6IOS_AllocTrampoline \
           _BepInEx6IOS_JitWriteRoute _BepInEx6IOS_CreateAapcs64Stub \
           _BepInEx6IOS_GetSret _BepInEx6IOS_Aapcs64Bridge; do
    case "$EXPORTED" in
        *"$sym"*) ;;
        *) echo "FATAL: exported symbol $sym missing from libBepInEx6IOS.dylib" >&2; exit 1 ;;
    esac
done
echo "verified: MonoVM + CoreLib shims + Dobby iOS flip + code-page exports present"

# ---------------------------------------------------------------------------
# 5. Assemble BepInEx/core (BCL + iOS-native BepInEx6 managed chain + deps)
#    Copy BCL first, then BepInEx DLLs so our assemblies win on name collisions.
# ---------------------------------------------------------------------------
cp "$IOS_NATIVE/System.Private.CoreLib.dll" "$OUT/BepInEx/core/" 2>/dev/null || \
    cp "$WORK/osx/runtimes/osx-arm64/native/System.Private.CoreLib.dll" "$OUT/BepInEx/core/"
cp "$BCL_DIR"/*.dll "$OUT/BepInEx/core/"
cp "$MANAGED_DIR"/*.dll "$OUT/BepInEx/core/"

if [ ! -f "$OUT/BepInEx/core/BepInEx.Unity.IL2CPP.dll" ]; then
    echo "FATAL: BepInEx.Unity.IL2CPP.dll missing from $MANAGED_DIR" >&2
    exit 1
fi

cat > "$OUT/BepInEx/config/BepInEx.cfg" <<'EOF'
[IL2CPP]
UpdateInteropAssemblies = false
ScanMethodRefs = false

[Logging]
LogLevel = Info
EOF

# Native shim fallback (host dllmaps them to itself when statically linked).
cp "$IOS_NATIVE"/libSystem.*.dylib "$OUT/native/" 2>/dev/null || true

echo "=== OUTPUT ==="
ls -lh "$OUT/libBepInEx6IOS.dylib"
echo "core dlls: $(find "$OUT/BepInEx/core" -name '*.dll' | wc -l)"
echo "OK: $OUT"
