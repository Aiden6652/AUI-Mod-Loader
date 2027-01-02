#!/usr/bin/env bash
# 重新编译 IceInEx.AssetBundleFix.dll（[R302] AssetBundle Windows→iOS 平台标记加载期转换器）
#
# 依赖：dotnet 6 SDK（csc.dll） + 仓库内 src/mono_host/prebuilt-interop/（iOS 桥接 dll）
#       + src/mono_host/bepinex-core/（BepInEx 6 + HarmonyX）。
# 产出：纯 IL 托管 dll，由 scripts/package_ios.sh 自动植入 BepInEx/plugins/。
# LZMA 解码器来自 7-Zip LZMA SDK C# 版（公开领域，见 lzma/LICENSE.txt）。
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
MONO="$ROOT/src/mono_host"

CSC="$(find /usr/share/dotnet /usr/lib/dotnet -name csc.dll -path '*Roslyn/bincore*' 2>/dev/null | head -1 || true)"
if [ -z "$CSC" ]; then echo "!! 没找到 Roslyn csc.dll（需 dotnet 6 SDK）" >&2; exit 1; fi
REFDIR="$(ls -d /usr/share/dotnet/packs/Microsoft.NETCore.App.Ref/*/ref/net6.0 2>/dev/null | head -1 || true)"
if [ -z "$REFDIR" ]; then echo "!! 没找到 net6.0 参考程序集" >&2; exit 1; fi

REFS=()
# net6.0 参考程序集必须排在最前：prebuilt-interop 里有同名 System.Console.dll 等
# Il2CppInterop 桥接程序集，若先被 csc 命中会遮蔽 BCL 类型。
for f in "$REFDIR"/*.dll "$MONO"/prebuilt-interop/*.dll "$MONO"/bepinex-core/*.dll; do
  REFS+=("-r:$f")
done
echo "引用 ${#REFS[@]} 个程序集"
dotnet "$CSC" -nologo -target:library -langversion:latest \
  -out:"$HERE/IceInEx.AssetBundleFix.dll" "${REFS[@]}" \
  "$HERE/AssetBundleFix.cs" "$HERE/BundleCache.cs" "$HERE/UnityFSConverter.cs" \
  "$HERE/UnityFSTextureConverter.cs" "$HERE/UnityFSShaderConverter.cs" "$HERE/ShaderMslData.cs" "$HERE"/lzma/*.cs
echo "OK -> $HERE/IceInEx.AssetBundleFix.dll ($(wc -c < "$HERE/IceInEx.AssetBundleFix.dll") bytes)"
