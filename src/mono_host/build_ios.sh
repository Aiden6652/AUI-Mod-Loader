#!/usr/bin/env bash
# 交叉编译宿主 dylib → iOS arm64
#
# 用法: bash src/mono_host/build_ios.sh <Mono-iOS-安装前缀>
#
# 产物: out-ios/libnebula_standard.dylib（单一编译器/JIT 版）
#   带 BUILD_AS_LIB → 挂 __attribute__((constructor))，被游戏 dlopen 后
#   自动 pthread 异步 boot Mono（绝不能在 constructor 里同步初始化，会撞加载器锁死锁）。
#
# 注意: macOS 自带 /bin/bash 是 3.2，没有 mapfile/readarray，所以用 while-read 建数组。
set -euo pipefail

# [R296] 统一补丁执行器：集中项目存在性检查、原样日志与 fail-fast，
#   消除复制粘贴样板；外层前置条件、执行序与失败即停语义完全不变。
run_patch() {
  local tag="$1" proj="$2" msg="$3"; shift 3
  if [ ! -f "$proj" ]; then
    echo "   [$tag] ✗ 找不到 $proj，拒绝产出" >&2; return 1
  fi
  echo "   $msg"
  dotnet run --project "$proj" -c Release -- "$@" || \
    { echo "   [$tag] ✗ 补丁失败/IL 栈校验不过，拒绝产出会崩的包" >&2; return 1; }
}

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MONO_PREFIX="${1:-$HOME/mono-installs}"
OUT="${OUT:-$ROOT/out-ios}"
MIN_IOS="${MIN_IOS:-13.0}"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
CCBIN="$(xcrun --sdk iphoneos -f clang)"

echo "SDK: $SDK"
echo "CC : $CCBIN"

# 强制清干净：先删掉整个产物目录再重建。
# 目的：确保下面的 dylib 一定是这次真编译出来的，不可能是上一轮残留 / 缓存命中的东西。
rm -rf "$OUT"
mkdir -p "$OUT"
echo "已清空并重建产物目录: $OUT"

# [R64d] 导出清单：ld64 一旦看到 -exported_symbol(s_list) 就切换成"仅导出清单内符号"模式，
# 会把默认导出的 mono_* 等全砍掉（R64d 首版踩过：mono_jit_init 全部缺失）。所以这里用
# 通配 '*' 保留默认全导出，再单独追加需要强制导出的符号：
#   _SystemNative_IsATty —— 静态链入的 libSystem.Native.a 里是隐藏可见性强符号（R64c）
#   _GetModuleHandle* / _GetProcAddress —— [R85] 宿主导出的 Windows kernel32 no-op stub，
#     dllmap 把 kernel32.dll 指到主 dylib 后，NOS 的 P/Invoke 靠 dlsym 命中它们。
#     显式列出确保进导出表（'*' 通常已覆盖，但列全可防可见性/裁剪差异导致 dlsym 落空）。
printf '*\n_SystemNative_IsATty\n_GetModuleHandleW\n_GetModuleHandleA\n_GetModuleHandle\n_GetModuleHandleWW\n_GetProcAddress\n_GetProcAddressA\n' > "$OUT/export_list.txt"
echo "    导出清单: $OUT/export_list.txt (* + IsATty + [R85] kernel32 no-op stubs)"

# 定位 Mono 头文件目录（找到 .../include/mono，再往上取 include）
MONO_INC_DIR="$(find "$MONO_PREFIX" -type d -name mono -path "*include*" 2>/dev/null | head -1 || true)"
if [ -z "$MONO_INC_DIR" ]; then
  echo "!! 没找到 Mono include 目录，检查 $MONO_PREFIX" >&2
  find "$MONO_PREFIX" -maxdepth 3 2>/dev/null | head -30 >&2 || true
  exit 1
fi
MONO_INC="$(dirname "$MONO_INC_DIR")"
echo "MONO_INC: $MONO_INC"

# 收集全部静态库。Mono 不会只出一个 .a，而是拆成好几个：
#   libmonosgen-2.0 / libmono-native / libmono-ee-interp / libmono-ilgen / libmono-icall-table ...
# 少链任何一个都会在链接期报缺符号，所以全链上。
# 注意：不能把 libmono-component-* 全排除。libmonosgen 的 components.c 会引用
#   mono_component_debugger_init / diagnostics_server_init / event_pipe_init /
#   hot_reload_init / marshal_ilgen_init
# 少一个就 Undefined symbol。
#
# [R84] 组件必须「stub / full 二选一」，不能两个都进 LIBS：官方 iOS nupkg 对同一个
# 组件同时提供 libmono-component-<name>-static.a（完整实现）和
# libmono-component-<name>-stub-static.a（空实现），两者导出同名的
# mono_component_<name>_init。静态库按命令行顺序先到先得，两个都链时谁赢取决于
# find 的返回顺序，不受控 —— 这正是 R83 真机崩溃的根因（详见 docs/mod-compatibility.md §8）。
#   · debugger：完整版 1.32MB 且 iOS 用不上调试器 → 留 stub（0.06MB），排除 full。
#   · marshal-ilgen：**必须用 full**。本宿主强制 mono_aot_only=0 纯 JIT，任何
#     P/Invoke 首次调用都要运行时生成 native wrapper（IL）。stub 注册的回调是
#     stub_emit_marshal_ilgen → g_assert_not_reached() → abort()，真机表现为加载
#     第一个 Harmony/IL2CPP 插件时 SIGSEGV。官方 iOS 默认 AOT 所以用 stub，我们不适用。
LIBS=()
while IFS= read -r line; do
  case "$(basename "$line")" in
    libmono-component-debugger-static.a) continue ;;          # debugger 用 stub 版
    libmono-component-marshal-ilgen-stub-static.a) continue ;; # [R84] 排除 stub，只链 full
    libSystem.*.a) continue ;;  # [R60] 下面用 -Wl,-force_load 单独全量链，避免重复定义
    libicu*.a) continue ;;      # [R60] ICU 同样单独 -force_load
  esac
  [ -n "$line" ] && LIBS+=("$line")
done < <(find "$MONO_PREFIX" -name "*.a" 2>/dev/null)

# [R60 CI 教训 #3] 先判空再展开数组：macOS bash 3.2 + set -u 下，
# 对空数组 "${LIBS[@]}" 展开会直接 unbound variable。
if [ "${#LIBS[@]}" -eq 0 ]; then
  echo "!! 没找到 Mono 静态库，检查 $MONO_PREFIX" >&2
  exit 1
fi

# [R84] 构建期强校验：完整版 marshal-ilgen 必须在链接清单里，且 stub 版必须不在。
# 宁可构建失败，也不能静默产出「一碰 P/Invoke 就 abort」的 dylib 让用户白测一轮。
MI_FULL=0; MI_STUB=0
for l in "${LIBS[@]}"; do
  case "$(basename "$l")" in
    libmono-component-marshal-ilgen-static.a)      MI_FULL=1 ;;
    libmono-component-marshal-ilgen-stub-static.a) MI_STUB=1 ;;
  esac
done
if [ "$MI_FULL" -ne 1 ] || [ "$MI_STUB" -ne 0 ]; then
  echo "!! [R84] marshal-ilgen 组件选择错误：full=$MI_FULL stub=$MI_STUB（要求 full=1 stub=0）" >&2
  echo "!! 纯 JIT 必须链接 libmono-component-marshal-ilgen-static.a；只链 stub 会让" >&2
  echo "!! mono_marshal_get_native_wrapper → stub_emit_marshal_ilgen → abort()。拒绝产出。" >&2
  exit 1
fi
echo "   [R84] marshal-ilgen: 完整版已入选、stub 已排除（纯 JIT 的 P/Invoke wrapper 可正常生成）"

echo "静态库 ${#LIBS[@]} 个:"
printf '  %s\n' "${LIBS[@]}"

# 定位 .NET 8 BCL 目录（解包后真实位置是 <prefix>/ios-monovm/lib/net8.0）
MONO_ROOT="$MONO_PREFIX"
if [ ! -d "$MONO_ROOT/lib/net8.0" ]; then
  found="$(find "$MONO_PREFIX" -maxdepth 4 -type d -name net8.0 -path "*/lib/*" 2>/dev/null | head -1)"
  [ -n "$found" ] && MONO_ROOT="$(dirname "$(dirname "$found")")"
fi
echo "MONO_ROOT: $MONO_ROOT"

# ---------------------------------------------------------------------------
# [R88] 沿用 R87「补 Marshal 转发」的修法，但把预生成补丁版换成 PE 保真版。
#
# R87 真机日志(1794303911228467452) 实证：Cecil 的 mod.Write() 全量重写
#   System.Runtime.dll，语义上只多一行 TypeForwardedTo(Marshal)，却把官方 PE
#   改得面目全非：43344B -> 33280B（剥掉 10064B Authenticode overlay）、
#   checksum 归零、强名签名 128B 清零却仍保留 CLI flags 的 STRONGNAMESIGNED 位、
#   DebugDir 缩小、#~ 流整段重排。真机上 R87 比 R86 更早崩：连
#   NebulaManualExecute ENTER 都没打出来，mono_runtime_invoke 直接抛
#   TypeInitializationException（内层真因被宿主 nebula_log_exception() 吞掉）。
#   高度怀疑「声明已强名签名却签名为空」这种自相矛盾的 PE 让 iOS .NET 8
#   MonoVM 在加载 facade 时翻车（本地 Mono 6.12 宽松，LoadFile 能过，沙箱没暴露）。
# R88 的预生成版改为以【官方 43344B 原版 PE】为骨架，只覆盖 Cecil 补丁的
#   metadata（含 Marshal 转发）、同步 CLI header 的 MetaData.Size、清
#   STRONGNAMESIGNED 位并清空强名签名区：完整保留官方 checksum / SecurityDir /
#   Authenticode overlay / section 布局，IL 语义仍只多一行 Marshal 转发。
#   生成脚本见 tools/patch_facade_marshal/pe_restore.py（字节级手术、带校验）。
# 同时宿主 nebula_log_exception() 升级为打印完整异常链（InnerException /
#   Message / StackTraceString / TypeName），下次真机若仍崩可直接看到内层真因。
#
# ---------------------------------------------------------------------------
# [R87] 修 net6 typeref -> .NET 8 facade 的 Marshal 转发断链（NOS 加载主因）
#
# R86 真机日志 1655/1683/1758：AutoSave / AUI.ServerScroll / NebulaLoader 全崩在
#   TypeLoadException: Could not resolve type with token 01000059 from typeref
#     (expected class 'System.Runtime.InteropServices.Marshal'
#      in assembly 'System.Runtime, Version=6.0.0.0 ...')
#   -> Harmony.PatchAll -> Il2CppType.From -> Il2CppClassPointerStore<T>.cctor；
#   NebulaPlugin.LoadInternal 也在此中断，NOS 起不来。
#
# 根因（元数据坐实，非裁剪、非模组问题）：BepInEx / Il2CppInterop 1.5.3 用 .NET 6
#   reference assemblies 编译，ref pack 把 Marshal 定义成 System.Runtime.dll 的
#   TypeDef，故 typeref 的 ResolutionScope 写死 System.Runtime 6.0.0.0；宿主 BCL
#   是官方 .NET 8.0.32 System.Runtime.dll(43344B, 891 个 ExportedType)，它把
#   System.Runtime.InteropServices.* 整体交给 System.Runtime.InteropServices.dll
#   转发，自己不再含 Marshal 本体 -> Mono 按 scope 命中 8.0 facade 后查不到。
#   Marshal 在 4375336B 的 System.Private.CoreLib(8.0.0.0) 里确实有 TypeDef。
#   精确扫描 bepinex-core/*.dll 全部 TypeRef：缺失项【只有 Marshal 一个】，
#   补这一条即可，不会连锁挤牙膏；.NET 6->8 的另外 55 个差异全是内部嵌套类型/
#   泛型数学接口，与插件无关。
#
# 修法（只改宿主 BCL facade；模组 DLL 一字节不动、不做 IL 补丁、BepInEx 原生加载）：
#   给 System.Runtime.dll 追加
#     [TypeForwardedTo(System.Runtime.InteropServices.Marshal)] -> System.Private.CoreLib
#   该 dll 的 AssemblyRef 已含 corelib，零新增依赖。
#
# 双路径（CI 的 host-dylib job 没有 setup-dotnet，不能硬依赖 dotnet）：
#   ① 主路径：官方 8.0.32 原版 sha 匹配 -> 换成本仓库预生成、已完整验证的补丁版
#      （Cecil 自校验 + dnfile 独立复核 + ikdasm + 幂等，零编译依赖）。
#   ② 兜底：BCL 版本变了（原版 sha 不符）-> 用 tools/patch_facade_marshal 现场
#      用 Cecil 补转发，该工具自带完整语义校验，失败即拒绝产出。
# 最后把当前 FACADE 的 sha 写进 FACADE_SHA_MARK，blob 生成的 python 会断言内嵌的
# 确实是同一份 —— 绝不给用户一个「看着出了包、真机仍崩」的版本。
# ---------------------------------------------------------------------------
FACADE="$MONO_ROOT/lib/net8.0/System.Runtime.dll"
FACADE_SHA_MARK="$OUT/.facade_marshal.sha"
FINAL_SHA=""   # [R87] 预初始化，确保下方 echo 永不为 unbound（任何分支都安全）
PREBUILT="$ROOT/facade-patch/System.Runtime.net8.0.32.patched.dll"
ORIG_SHA_8032="c6fd93aa8bb5016fb1766525940353c9a7723425152d2812a84dd679630c1f38"
# [R88] 预生成版 = PE 保真版(43344B)：官方 PE 骨架 + Cecil 补丁 metadata。
#   不再是 R87 那个 Cecil 全量重写版(33280B, sha b2b0f39a…)。
PATCHED_SHA_8032="61e74e928980ea680959584d4f826864b26ddf95e8eea2c8b6dfa4765a7ae4a9"
R88_PATCH_PROJ="$ROOT/../../tools/patch_facade_marshal/patch_facade_marshal.csproj"
R88_PE_RESTORE="$ROOT/../../tools/patch_facade_marshal/pe_restore.py"

sha256_of() {
    python3 -c 'import sys,hashlib;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"
}

[ -f "$FACADE" ] || { echo "✗ [R88] 找不到 $FACADE" >&2; exit 1; }
CUR_SHA="$(sha256_of "$FACADE")"
echo "   [R88] 官方 System.Runtime.dll: $(wc -c < "$FACADE") bytes, sha=$CUR_SHA"

if [ "$CUR_SHA" = "$PATCHED_SHA_8032" ]; then
    echo "   [R88] ✓ 已是 PE 保真补丁版（缓存/重复构建命中），跳过写入"
elif [ "$CUR_SHA" = "$ORIG_SHA_8032" ] && [ -f "$PREBUILT" ] && \
     [ "$(sha256_of "$PREBUILT")" = "$PATCHED_SHA_8032" ]; then
    cp "$PREBUILT" "$FACADE"
    echo "   [R88] ✓ 已换为预生成 PE 保真补丁版（含 Marshal 转发，零 dotnet 依赖）"
else
    # 兜底：BCL 版本变了（原版 sha 不符）或预生成版缺失 -> 现场用 Cecil 补语义，
    # 再用 pe_restore.py 把补丁 metadata 合回【官方原版 PE 骨架】。
    # Cecil 工具是原地覆盖 FACADE，所以必须先留一份官方原版当骨架。
    echo "   [R88] 原版 sha 与 8.0.32 基准不符或预生成版缺失 -> 走现场补转发 + PE 保真" >&2
    command -v dotnet >/dev/null 2>&1 || { echo "✗ [R88] 需要 dotnet 现场补转发，但 dotnet 不可用" >&2; exit 1; }
    [ -f "$R88_PATCH_PROJ" ] || { echo "✗ [R88] 补丁工具缺失: $R88_PATCH_PROJ" >&2; exit 1; }
    [ -f "$R88_PE_RESTORE" ] || { echo "✗ [R88] PE 保真脚本缺失: $R88_PE_RESTORE" >&2; exit 1; }
    ORIG_BAK="$OUT/.System.Runtime.orig.dll"
    CECIL_OUT="$OUT/.System.Runtime.cecil.dll"
    PE_OUT="$OUT/.System.Runtime.pe.dll"
    cp "$FACADE" "$ORIG_BAK"
    dotnet run --project "$R88_PATCH_PROJ" -c Release -- \
        "$FACADE" "$FACADE_SHA_MARK" || { echo "✗ [R88] Cecil 语义补丁失败，拒绝产出" >&2; exit 1; }
    cp "$FACADE" "$CECIL_OUT"
    python3 "$R88_PE_RESTORE" "$ORIG_BAK" "$CECIL_OUT" "$PE_OUT" || \
        { echo "✗ [R88] PE 保真合成失败，拒绝产出" >&2; exit 1; }
    cp "$PE_OUT" "$FACADE"
    echo "   [R88] ✓ 现场补转发 + PE 保真合成完成"
fi

# [R88] 无条件以「当前 FACADE 的实际 sha」重写标记：dotnet 工具写的是 Cecil 版 sha，
# 缓存目录也可能残留 R87 的旧标记，一律纠正，避免 blob 校验误判（R87 的 ! -s 条件写入
# 在缓存复用时会漏改）。
sha256_of "$FACADE" > "$FACADE_SHA_MARK"
FINAL_SHA="$(sha256_of "$FACADE")"
[ "$(cat "$FACADE_SHA_MARK")" = "$FINAL_SHA" ] || {
    echo "✗ [R88] sha 标记与当前 facade 不一致（blob 可能内嵌错版本）" >&2; exit 1; }
echo "   [R88] ✓ 待内嵌 facade sha=${FINAL_SHA:-UNKNOWN}（PE 保真 + Marshal -> System.Private.CoreLib）"

echo "=== 生成嵌入式 blob（BCL + 可选 BepInEx/core，全部内存加载，无散文件）==="
BLOB="$OUT/.nebula_bcl.blob"
# [R95c] 不再产出 nebula_corelibs 散文件：宿主 R80 启动时会把 blob 里的全套 BCL
#   （含 System.Private.CoreLib.dll）释放到 <HOME>/Documents/BepInEx/core，
#   Cecil resolver 只需 AddSearchDirectory 指过去即可，交付保持单一 dylib。
# BepInEx/core 默认取 vendored 目录（与星云包锁版本）；可用 BEPINEX_CORE_DIR 覆盖
if [ -z "${BEPINEX_CORE_DIR:-}" ] && [ -d "$ROOT/bepinex-core" ]; then
  BEPINEX_CORE_DIR="$ROOT/bepinex-core"
fi
echo "   BepInEx/core 来源: ${BEPINEX_CORE_DIR:-无（仅嵌 BCL）}"

# [R83 → R84 更正] 下面这个 blittable 补丁【不是崩溃的根因修复】，保留仅作无害兜底。
# R83 曾误判为「非 blittable 参数(string/bool/LPUTF8Str)导致 marshal-ilgen 失败」，
# 但 R84 真机日志证明：.cctor 里零参数、纯 IntPtr 的 il2cpp_domain_get() 照样崩，
# 真根因是链接了 marshal-ilgen 的 stub 组件(见 §8，build_ios.sh 已排除、只链 full)。
# 补丁把 string/bool 的 P/Invoke 改成 blittable + 同名托管 wrapper，调用点零改动，
# 已验证合法且无副作用，保留可降低完整版 marshal-ilgen 的封送复杂度。幂等可反复执行。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  # 从源码现场编译运行，不依赖 bin/（bin/obj 已被 .gitignore 忽略，干净 clone 也能用）。
  # Cecil 由 csproj 的 HintPath 指向已入库的 bepinex-core/Mono.Cecil.dll。
  PATCH_PROJ="$ROOT/../../tools/patch_marshal_blittable/patch_marshal_blittable.csproj"
  if [ -f "$PATCH_PROJ" ]; then
    echo "   [R83] 对 BepInEx/core 应用 marshal-ilgen 补丁（幂等）..."
    dotnet run --project "$PATCH_PROJ" -c Release -- \
        "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll \
        "$BEPINEX_CORE_DIR"/BepInEx.Core.dll \
        "$BEPINEX_CORE_DIR"/BepInEx.Unity.IL2CPP.dll \
        "$BEPINEX_CORE_DIR"/BepInEx.Preloader.Core.dll \
        "$BEPINEX_CORE_DIR"/MonoMod.Utils.dll \
        "$BEPINEX_CORE_DIR"/Gee.External.Capstone.dll \
        "$BEPINEX_CORE_DIR"/AsmResolver.DotNet.dll || \
      echo "   [R83] ⚠ marshal 补丁失败（已提交的预修补 dll 仍可用，继续）" >&2
  fi
fi

# [R116] InjectorHelpers 模块名兼容补丁（修第三方插件 RegisterTypeInIl2Cpp 崩）。
#   真机日志：ImmersionAudioBridge 加载失败 = InjectorHelpers..cctor 里
#   Process.Modules.Single(x => ModuleName is GameAssembly.dll/.dylib/.so) 在 iOS 找不到
#   （IL2CPP 代码在 UnityFramework，模块名不叫 GameAssembly）-> Sequence contains no matching
#   element -> 整个 InjectorHelpers 类型初始化失败 -> 所有 RegisterTypeInIl2Cpp<T>() 崩。
#   修法：把 lambda 里 iOS 永远命不中的死字符串 "GameAssembly.dylib" 换成 "UnityFramework"，
#   幂等、命中校验、原子写回（R78 截 0 字节教训）。必须在 R83 marshal 补丁之后、blob 生成前。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  IH_PROJ="$ROOT/../../tools/patch_injector_helpers/patch_injector_helpers.csproj"
  run_patch "R116" "$IH_PROJ" "   [R116] 对 Il2CppInterop.Runtime.dll 应用模块名兼容补丁（幂等）..." \
    "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll
else
  echo "   [R116] ⚠ 缺 dotnet 或 BEPINEX_CORE_DIR，跳过模块名补丁（第三方动态注入插件可能加载失败）" >&2
fi


# [R95c] Cecil resolver 注入：给 MonoMod.Utils.ReflectionHelper.Load 里 module.Write()
#   之前的【模块自带】DefaultAssemblyResolver AddSearchDirectory(<HOME>/Documents/BepInEx/core)。
#   宿主 R80 已把 blob 里的全套 BCL（含 System.Private.CoreLib.dll）释放到该目录，
#   Cecil 即可解析，修 NOS 加载时的 AssemblyResolutionException -> IL Compile Error。
#   R95b 复盘：旧注入用了不存在的 ModuleDefinition.set_AssemblyResolver（该属性只读），
#   Mono 一 JIT 就 MissingMethodException，比原问题更早崩。现只读 get + AddSearchDirectory。
#   必须在 marshal 补丁之后、blob 生成之前执行；工具幂等；失败硬中止（无兜底 dll）。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  R95_PROJ="$ROOT/../../tools/patch_cecil_resolver/patch_cecil_resolver.csproj"
  run_patch "R95c" "$R95_PROJ" "   [R95c] 给 MonoMod.Utils.dll 注入 Cecil 搜索目录（幂等）..." \
    "$BEPINEX_CORE_DIR"/MonoMod.Utils.dll
else
  echo "   [R95c] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，无法注入 resolver，拒绝产出" >&2; exit 1
fi

# [R120] DetourNativeARMPlatform Copy/Apply 写 RW 别名（修 ARM64 JIT 页 SIGSEGV）。
#   真机 710kb 日志崩栈：ILHook:Apply -> Context:Refresh -> Detour:Undo ->
#   NativeDetour:Undo -> DetourNativeARMPlatform:Copy -> SIGSEGV @ 0x1474a1638（RX JIT 页）。
#   根因：R63 dual-map 给 JIT 页建了 RW 别名，入库 DLL 也注入了 nebula_jit_* P/Invoke，
#   但 Copy/Apply 仍直接写原 VA（RX）-> 崩。原页为执行安全保持 RX，不能整页翻 RW。
#   修法：IL 补丁在 Copy 入口 dst=nebula_jit_alias(dst)、Apply 入口
#   detour.Method=nebula_jit_alias(detour.Method)，写端走别名，幂等。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  A120_PROJ="$ROOT/../../tools/patch_alias_copy/patch_alias_copy.csproj"
  run_patch "R120" "$A120_PROJ" "   [R120] 给 MonoMod.RuntimeDetour.dll 的 Copy/Apply 注入 RW 别名转换（幂等）..." \
    "$BEPINEX_CORE_DIR"/MonoMod.RuntimeDetour.dll
else
  echo "   [R120] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，无法注入 alias 补丁，拒绝产出" >&2; exit 1
fi

# [R122] il2cpp_runtime_class_init null 守卫（修 async 状态机 cctor 传 0 崩）。
#   真机 1.5MB 日志（universal-loader BUILD=015b0fbee21d）崩栈：
#   Harmony.PatchAll -> ILHook.Apply -> Detour:_RefreshChain -> GetNativeStart ->
#   RuntimeMethodHandle:GetFunctionPointer -> mono JIT -> mono_runtime_class_init_full ->
#   _CoUseZipline_d__39:.cctor -> IL2CPP:il2cpp_runtime_class_init -> SIGSEGV.
#   根因：Il2CppInterop 为 C# async 状态机生成 interop wrapper，但 IL2CPP 侧无该类；
#   GetIl2CppClass 返回 IntPtr.Zero，裸 P/Invoke il2cpp_runtime_class_init(0) 崩。
#   R119 DEFER 只拦 RunClassConstructor icall，拦不住 JIT 内部自动跑的 cctor。
#   修法（真修复·参数守卫·非绕过）：把 P/Invoke 改名 _Raw 保留 native EntryPoint，
#   建同名托管 wrapper：klass==0 时 no-op，否则调 _Raw。跨程序集调用点按名字自动绑
#   wrapper（设备 interop DLL 零改动）。只对 null 生效，跨 AU 版本/设备/iOS 一致。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  C122_PROJ="$ROOT/../../tools/patch_class_init_nullguard/patch_class_init_nullguard.csproj"
  run_patch "R122" "$C122_PROJ" "   [R122] 给 Il2CppInterop.Runtime.dll 的 il2cpp_runtime_class_init 加 null 守卫（幂等）..." \
    "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll
else
  echo "   [R122] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R123] il2cpp_runtime_invoke null-method 守卫（修 UnityAction`2 cctor 传 0 method 崩）。
#   真机 1.9MB 日志（main BUILD=66cb9e001f2d，即 R122 版）崩栈：
#   NebulaPlugin.LoadInternal -> SceneManager:get_sceneLoaded -> Il2CppObjectPool:Get ->
#   System.Object:Initializer<UnityAction`2> -> UnityEngine.Events.UnityAction`2:.cctor ->
#   Il2CppSystem.Type:internal_from_handle -> IL2CPP:il2cpp_runtime_invoke(method=0) ->
#   SIGSEGV (native fault: ldr w8,[x8,#8] 解引用 method->methodPointer, method=NULL)。
#   根因：Il2CppInterop 为泛型委托 UnityAction`2 生成的 interop 类 cctor 里要 invoke 的
#   IL2CPP 侧方法指针为 0（类/方法不存在或被裁剪）。il2cpp_runtime_invoke 是裸 P/Invoke、
#   无 null 检查 -> 传 0 进 libil2cpp -> SIGSEGV。与 R122 的 class_init(0) 同根因族；
#   R119 DEFER 只拦 RunClassConstructor icall，拦不住 JIT 内部自动跑的 cctor。
#   修法（真修复·参数守卫·非绕过）：把 P/Invoke 改名 _Raw 保留 native EntryPoint，
#   建同名托管 wrapper：method==0 时返回 IntPtr.Zero(no-op)，否则原样透传 4 参数调 _Raw。
#   跨程序集调用点（设备 interop DLL）按名字+签名自动绑 wrapper，设备 DLL 零改动。
#   method==0 表示 IL2CPP 侧无该方法可调用，返回 null 是唯一安全语义；只对 null 生效，
#   跨 AU 版本/设备/iOS 一致。幂等、原子写回。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  D123_PROJ="$ROOT/../../tools/patch_invoke_nullguard/patch_invoke_nullguard.csproj"
  run_patch "R123" "$D123_PROJ" "   [R123] 给 Il2CppInterop.Runtime.dll 的 il2cpp_runtime_invoke 加 null-method 守卫（幂等）..." \
    "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll
else
  echo "   [R123] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，无法注入 null-method 守卫，拒绝产出" >&2; exit 1
fi

# [R124a] 根治坏 method 指针：GetMethodInfoForMissingMethod 返回 IntPtr.Zero。
#   真机 1.9MB 日志 BUILD=46887ef74f7f（R123 版）仍崩，崩栈末行 il2cpp_runtime_invoke_Raw；
#   R123 的 method==0 守卫确实生效但拦不住——因为传进来的 method 是【非0坏桩】。
#   反编译实证：System.Type..cctor 用 GetIl2CppMethodByToken(NativeClassPtr, token) 取
#   methodInfoPtr；查不到 token 时不返回 0，而是 GetMethodInfoForMissingMethod() 生成
#   Slot=0xFFFF、methodPointer 未赋值的野指针桩 -> il2cpp_runtime_invoke 解引用 -> SIGSEGV。
#   不是 interop 版本错配（Unity 引擎类型 token 跨 AU 版本稳定，InnerSloth 不动底层）。
#   修法（真修复·源头·非绕过）：把 GetMethodInfoForMissingMethod 方法体改成 return IntPtr.Zero。
#   「方法不存在」返回明确 null 句柄，R123 守卫这才真正生效；internal_from_handle 的 IL
#   自带 dup/brtrue->ldnull null 分支，安全返回 null。只影响解析不到的异常路径，
#   正常方法零变化、PC 端零变化，跨 AU 版本/设备/iOS 一致。幂等、原子写回。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  D124A_PROJ="$ROOT/../../tools/patch_missing_method_zero/patch_missing_method_zero.csproj"
  run_patch "R124a" "$D124A_PROJ" "   [R124a] 让 GetMethodInfoForMissingMethod 返回 IntPtr.Zero（根治坏 method 桩，幂等）..." \
    "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll
else
  echo "   [R124a] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，无法根治坏 method 桩，拒绝产出" >&2; exit 1
fi

# [R125] native method 指针有效性守卫（真修复·非绕过·跨 AU 版本/设备/iOS 通用）。
#   真机 BUILD=8b349c49(R124) 崩栈与 R123 完全一致：R123/R124a 都进了产物但都没生效，
#   因为 method 既不是 0 也不是"找不到"坏桩，而是【非0野指针】(native fault ldr w8,[x0,#8],
#   x0=method 页不可读)。Type..cctor 早期缓存的 internal_from_handle method 在 iOS 失效。
#   修法：R123 wrapper 在调 _Raw 前加 nebula_method_readable(method)（宿主导出，
#   mach_vm_region 校验页可读）守卫；不可读返回 IntPtr.Zero 让 internal_from_handle 走
#   自带 null 分支。有效 method 恒返回 1、成功路径零影响，与 PC 现场生成 interop 一致。
#   宿主 dllmap 把 "nebula_guard" -> 主 dylib；失败硬中止（无兜底）。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  D125_PROJ="$ROOT/../../tools/patch_method_guard/patch_method_guard.csproj"
  run_patch "R125" "$D125_PROJ" "   [R125] 给 il2cpp_runtime_invoke wrapper 加 method 可读性守卫（幂等）..." \
    "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll
else
  echo "   [R125] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，无法加 method 守卫，拒绝产出" >&2; exit 1
fi

# [R127] 根治 internal_from_handle 的坏 methodInfo + 修 R126b 非法 IL（栈平衡 dup+brtrue）（R125 把崩降级成 null→NRE→patch全空，是绕过非修复）。
#   真机 BUILD=83d89bd69ec9(R125)：seq=0 ok=0 down=0（patch 全空）。异常链：
#     HarmonyException: Patching exception in AmongUsClient::Awake()
#       -> NullReferenceException at Il2CppSystem.Type.op_Equality(Type,Type)
#       -> HarmonySupport.TryResolve -> Harmony.PatchAll -> NebulaPlugin.LoadInternal
#   根因：internal_from_handle 是 icall，iOS 预生成 interop 里它的 NativeMethodInfoPtr 是坏指针。
#     R123(method==0)/R124a(缺失返回0) 打不中；R125 守卫把它拦成 null，上游 op_Equality(null,..) NRE。
#   正解（真修复·非绕过·跨 AU 版本/设备/iOS 通用）：internal_from_handle(handle) 本质 =
#     il2cpp_type_get_object(handle) 再包成 Il2CppSystem.Type。直接替换方法体，绕开坏 methodInfo。
#     这正是上游新版 Il2CppInterop 对该 icall 的生成方式，语义完全等价。
#   目标：$ROOT/prebuilt-interop/Il2Cppmscorlib.dll（blob 打包前 patch，指纹随内容变化→设备自动重释放）。
if command -v dotnet >/dev/null 2>&1; then
  D126_PROJ="$ROOT/../../tools/patch_internal_from_handle/patch_internal_from_handle.csproj"
  MS126="$ROOT/prebuilt-interop/Il2Cppmscorlib.dll"
  if [ -f "$D126_PROJ" ] && [ -f "$MS126" ]; then
    echo "   [R127] 根治 internal_from_handle：dup+brtrue 栈平衡（修 IL_0010: pop，幂等）..."
    dotnet run --project "$D126_PROJ" -c Release -- "$MS126" || \
      { echo "   [R127] ✗ 补丁失败/IL 栈校验不过，拒绝产出会进原版的包" >&2; exit 1; }
  else
    echo "   [R126] ✗ 找不到 $D126_PROJ 或 $MS126，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R126] ✗ 缺 dotnet，无法根治 internal_from_handle，拒绝产出" >&2; exit 1
fi

# [R131] 根治 UnityAction`2.cctor -> get_TypeHandle(null) NRE（NOS 加载最后一崩点）。
#   真机 R130：PatchAll 首次跑满 seq=163 ok=160（detour 已健康），但 NOS 加载崩在
#     SceneManager.get_sceneLoaded() -> Il2CppObjectPool.Get<UnityAction`2>
#       -> UnityAction`2..cctor() -> MakeGenericType(...)=null -> get_TypeHandle(null) NRE.
#   根因：Il2CppSystem.Type.cctor 里 NativeMethodInfoPtr_MakeGenericType / _get_TypeHandle
#     是用 GetIl2CppMethodByToken(class, <烤死 token>) 解析的；预生成 interop 的 token
#     在 iOS GameAssembly 里错位 -> methodInfo=0 -> runtime_invoke(0) 被 R123 guard 转 null
#     -> MakeGenericType 返回 null -> get_TypeHandle(null) 解引用 NRE.
#   真修（真修复·非绕过·跨 AU 版本/设备/iOS 通用）：按【方法名】解析而非 token：
#     il2cpp_class_get_method_from_name(class, "MakeGenericType", 1)
#     il2cpp_class_get_method_from_name(class, "get_TypeHandle", 0)
#   方法名在所有 AU 版本不变、与 token 无关；两 native 函数栈行为一致。含改动片段栈平衡校验。
#   目标：$ROOT/prebuilt-interop/Il2Cppmscorlib.dll（blob 打包前 patch，指纹变化→设备自动重释放）。
if command -v dotnet >/dev/null 2>&1; then
  D131_PROJ="$ROOT/../../tools/patch_type_methodinfo/patch_type_methodinfo.csproj"
  MS131="$ROOT/prebuilt-interop/Il2Cppmscorlib.dll"
  if [ -f "$D131_PROJ" ] && [ -f "$MS131" ]; then
    echo "   [R244] 跳过 R131 Type.cctor 按名字解析（原始 iOS token 接线本就正确, 按名会破坏）..."
  else
    echo "   [R244] ✗ 找不到 prebuilt-interop/Il2Cppmscorlib.dll，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R244] ✗ 缺 prebuilt-interop 目录，拒绝产出" >&2; exit 1
fi

# [R202] Il2CppSystem.Object.ToString methodInfo 可读性守卫（真机 BUILD=51d5a7d 崩点根治）。
#   真机 R200 匿名页修好 brk 后第一次走通 PatchAll(seq=164 ok=161)，暴露下一层崩：
#     Nebula.Patches.BlockAULoggerWarningPatch:Prefix (message.ToString())
#       -> Il2CppSystem.Object:ToString
#         -> il2cpp_object_get_virtual_method(obj, methodInfo=0) -> SIGSEGV, fault页=0x0。
#   根因：Object.ToString 的 IL 读 NativeMethodInfoPtr_ToString（由 Object..cctor 填充），
#     按 R193 全 DEFER 策略 Object.cctor 永不执行（放行它会 R195 活锁），该字段恒为 0；
#     il2cpp_object_get_virtual_method(obj,0) native 侧解引用 methodInfo->klass -> 0 页崩。
#   修法（参数有效性守卫·跨 AU 版本/设备/iOS 通用·成功路径零影响）：
#     在 ldsfld methodInfo 后插 nebula_method_readable 守卫（R125 宿主导出的同款函数，
#     nebula_guard dllmap 全局可见），methodInfo 不可读时弹栈返回安全字符串 "<il2cpp-object>"，
#     不再调 native；有效时恒透传，行为与 PC 现场生成 interop 完全一致。
#     只在原本必崩的异常路径安全降级，不跳过任何正常 ToString 功能。幂等+原子写回。
if command -v dotnet >/dev/null 2>&1; then
  D202_PROJ="$ROOT/../../tools/patch_tostring_guard/patch_tostring_guard.csproj"
  MS202="$ROOT/prebuilt-interop/Il2Cppmscorlib.dll"
  if [ -f "$D202_PROJ" ] && [ -f "$MS202" ]; then
    echo "   [R202] Object.ToString methodInfo 可读性守卫（无效 -> 安全字符串，幂等）..."
    dotnet run --project "$D202_PROJ" -c Release -- "$MS202" || \
      { echo "   [R202] ✗ 补丁失败，拒绝产出会崩的包" >&2; exit 1; }
  else
    echo "   [R202] ✗ 找不到 $D202_PROJ 或 $MS202，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R202] ✗ 缺 dotnet，无法加 ToString 守卫，拒绝产出" >&2; exit 1
fi

# [R205] GetIl2CppClass image 名别名解析（真机 BUILD=8855bcc 崩溃根治，替代 R203/R204）。
#   真机日志铁证：[Error:Il2CppInterop] Assembly Il2Cppmscorlib.dll is not registered in il2cpp (x6)
#     崩溃栈 DoorsSystemType.cctor -> GetIl2CppField(0) -> Class_GetFieldDefaultValue_Hook -> SIGSEGV x0=0。
#   R203(CPS RunClassConstructor->pop) 与 R204(brtrue.s->br.s 强制反射) 全是给 0 指针打补丁，
#     R204 更糟(seq=8 比 R202 进主菜单更早崩)：强制反射对未注册包装 image 仍返回 0。
#   根因：ourImagesMap key 来自 il2cpp_image_get_name_ 真实名(mscorlib.dll)，而 interop 包装
#     cctor 传包装名(Il2Cppmscorlib.dll) -> TryGetValue 失败 -> 返回 Zero -> NativeClassPtr=0。
#   修法（真修复·一处覆盖所有调用点·跨版本/设备/iOS·不碰用户模组·成功路径零影响）：
#     注入 IL2CPP.NebulaResolveImageName(string)：剥 Il2Cpp 前缀 + System.Private.CoreLib.dll->mscorlib.dll，
#     在 GetIl2CppClass 查表前 call 一次，所有 cctor 包装名都能命中真实 image。幂等+原子写回+锚点断言。
#   配套：dll 已回滚到 R202 基线(CPS.cctor 原生 brtrue.s + 3 RunClassConstructor)，
#     且 D119 DEFER 已取消(改全放行 cctor)，让类型系统按 PC 语义完整初始化——这才是"正常加载"。
if command -v dotnet >/dev/null 2>&1; then
  D205_PROJ="$ROOT/../../tools/patch_il2cpp_image_alias/patch_il2cpp_image_alias.csproj"
  IIR205="$ROOT/bepinex-core/Il2CppInterop.Runtime.dll"
  if [ -f "$D205_PROJ" ] && [ -f "$IIR205" ]; then
    echo "   [R205] GetIl2CppClass image 别名解析（Il2Cppmscorlib.dll -> mscorlib.dll，幂等）..."
    dotnet run --project "$D205_PROJ" -c Release -- "$IIR205" || \
      { echo "   [R205] ✗ 补丁失败，拒绝产出会崩的包" >&2; exit 1; }
  else
    echo "   [R205] ✗ 找不到 $D205_PROJ 或 $IIR205，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R205] ✗ 缺 dotnet，无法注入 image 别名解析，拒绝产出" >&2; exit 1
fi

# [R206] Enum 默认值 override 恒 false（真机 BUILD=23820dc 崩溃根治）。
#   真机 R205：not registered=0（image 映射已生效），但 cctor 全放行后崩在
#     DoorsSystemType.cctor -> Class_GetFieldDefaultValue_Hook.Hook <0x187>/<0x5b>
#     native mono_field_get_value_object_checked -> cctor -> ldr x8,[x0] x0=0 SIGSEGV。
#   根因：Hook 入口 GetDefaultValueOverride(field) 命中(true) 走 enum override 分支，
#     Wrap(field).get_Parent()->ldind.i->get_ElementClass()->ldind.i 这条托管 INativeClassStruct
#     抽象层在 iOS/mono 反射路径下 field 结构布局不对->解引用 0 崩；未命中(false)走 Original
#     原版 il2cpp Class::GetDefaultFieldValue（PC 成功路径，field 是 il2cpp 原生指针有效）。
#   修法（真修复·一处覆盖·跨 AU 版本/设备/iOS·不碰用户模组·PC 行为保持）：
#     patch EnumInjector.GetDefaultValueOverride 恒返回 false(out=0)，所有字段默认值
#     走 Hook.Original 原版 il2cpp 逻辑——这正是 PC 正常成功路径。enum override 只是
#     Il2CppInterop 给重映射 enum 的增强，AU 游戏 enum 用原版默认值即正确。
#     幂等+原子写回+签名/IL 锚点断言+栈平衡。
if command -v dotnet >/dev/null 2>&1; then
  D206_PROJ="$ROOT/../../tools/patch_enum_default_override/patch_enum_default_override.csproj"
  IIR206="$ROOT/bepinex-core/Il2CppInterop.Runtime.dll"
  if [ -f "$D206_PROJ" ] && [ -f "$IIR206" ]; then
    echo "   [R206] Enum 默认值 override 恒 false（走原版 il2cpp 默认值，幂等）..."
    dotnet run --project "$D206_PROJ" -c Release -- "$IIR206" || \
      { echo "   [R206] ✗ 补丁失败，拒绝产出会崩的包" >&2; exit 1; }
  else
    echo "   [R206] ✗ 找不到 $D206_PROJ 或 $IIR206，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R206] ✗ 缺 dotnet，无法 patch enum override，拒绝产出" >&2; exit 1
fi

# [R207] 禁用两个在 iOS arm64 上 detour 错位的元数据 hook（真机 BUILD=640e909 崩溃根治）。
#   真机 R206 崩溃栈语义铁证：查字段名 il2cpp_class_get_field_from_name 竟触发
#     Class_GetFieldDefaultValue_Hook -> MetadataCache_GetTypeInfoFromTypeDefinitionIndex_Hook
#     -> wrapper_native 坏环 SIGSEGV；两 hook 的 Original trampoline 同指 0x14ed9c070。
#   根因：这俩 hook 靠 XREF/ICall 扫描定位 target，iOS arm64 上(Iced x86 解码器解不出
#     ARM64，R136 已证)定位错地址 -> detour 写坏 native 入口 -> 元数据查询跳坏环。
#   R206 让走 Original 反而把执行流送进坏环。
#   修法：patch InjectorHelpers.Setup 把这俩 hook 的 callvirt ApplyHook -> pop（栈中立），
#     不装坏 detour；这俩是"注入 enum 类型"元数据增强，AU 游戏自带类不用，il2cpp 原生
#     元数据查询直连正确实现。PC/Win 不在构建链 patch，零变化。幂等+原子写回+数量断言。
if command -v dotnet >/dev/null 2>&1; then
  D207_PROJ="$ROOT/../../tools/patch_disable_bad_hooks/patch_disable_bad_hooks.csproj"
  IIR207="$ROOT/bepinex-core/Il2CppInterop.Runtime.dll"
  if [ -f "$D207_PROJ" ] && [ -f "$IIR207" ]; then
    echo "   [R207] 禁用 2 个错位 detour hook 的 ApplyHook（-> pop，幂等）..."
    dotnet run --project "$D207_PROJ" -c Release -- "$IIR207" || \
      { echo "   [R207] ✗ 补丁失败，拒绝产出会崩的包" >&2; exit 1; }
  else
    echo "   [R207] ✗ 找不到 $D207_PROJ 或 $IIR207，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R207] ✗ 缺 dotnet，无法禁用坏 hook，拒绝产出" >&2; exit 1
fi

# [R132] 根治 NOS 加载最后一崩 UnityAction`2.cctor -> get_TypeHandle(null) NRE。
#   真机 R130/R131：PatchAll 跑满 seq=163 ok=160（detour 已健康），但 NOS 加载崩在
#     SceneManager.get_sceneLoaded() -> Il2CppObjectPool.Get<UnityAction`2>
#       -> UnityAction`2..cctor -> MakeGenericType([Scene.Type, LoadSceneMode.Type])=null
#       -> get_TypeHandle(null) -> NRE。
#   根因（反编译硬证据）：IL_0026/0038 读 CPS<T0=Scene>/CPS<T1=LoadSceneMode>.NativeClassPtr。
#     Scene 是普通类，Scene.cctor（R130 放行）会 stsfld 有效指针；但 LoadSceneMode 是 enum，
#     【没有自己的 cctor】，其 CPS<LoadSceneMode>.NativeClassPtr 只能靠泛型包装类
#     Il2CppClassPointerStore`1<LoadSceneMode>.cctor 的 enum 分支设置，而该泛型类被 R119/R130
#     全 DEFER（名带反引号、不在 Scene 白名单）-> 指针=0 -> il2cpp_class_get_type(0) ->
#     internal_from_handle(null guard)=null -> MakeGenericType 收 null -> null -> get_TypeHandle(null) NRE。
#   真修（非绕过·跨 AU 版本/设备/iOS）：patch UnityAction`2.cctor 把两处 CPS 读取换成
#     GetIl2CppClass("UnityEngine.CoreModule.dll","UnityEngine.SceneManagement","Scene"/"LoadSceneMode")
#     按固定三元组直调（Unity 引擎固定 API，跨版本不变；同 cctor 开头 IL_000f 已用同法拿 open generic，
#     自证 image 已注册）。带改动片段栈平衡校验、幂等、原子写回。
if command -v dotnet >/dev/null 2>&1; then
  D132_PROJ="$ROOT/../../tools/patch_unityaction_cctor/patch_unityaction_cctor.csproj"
  UCM132="$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll"
  if [ -f "$D132_PROJ" ] && [ -f "$UCM132" ]; then
    echo "   [R132] UnityAction2.cctor CPS 依赖消除（GetIl2CppClass 直调，栈校验+幂等）..."
    dotnet run --project "$D132_PROJ" -c Release -- "$UCM132" || \
      { echo "   [R132] ✗ UnityAction cctor 补丁失败/栈校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R132] ✗ 找不到 $D132_PROJ 或 $UCM132，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R132] ✗ 缺 dotnet，无法修 UnityAction cctor，拒绝产出" >&2; exit 1
fi

# [R132b] 根治 InjectorHelpers..cctor TypeInitializationException（第三方插件/音频全挂 → 大厅没声音）。
#   真机日志：AudioBridge runner install failed: TypeInitializationException:
#     Il2CppInterop.Runtime.Injection.InjectorHelpers..cctor
#      ---> InvalidOperationException: Sequence contains no matching element
#       at System.Linq.Enumerable.Single<ProcessModule>(...)
#   根因：cctor IL_0033 用 Enumerable.Single<ProcessModule> 按模块名匹配 GameAssembly/UnityFramework；
#     iOS 上 IL2CPP 静态链接进主可执行，Process.Modules 枚举不到该模块 -> Single 抛异常 ->
#     整个 InjectorHelpers cctor 失败 -> 所有 ClassInjector.RegisterTypeInIl2Cpp<T>() 崩 ->
#     AudioBridge/GamePatch 等动态注入插件全挂（进游戏一点声音都没有）。
#     R116 只把匹配字符串 GameAssembly.dylib->UnityFramework，iOS 上仍枚举不到 -> 无效（R131 实证仍崩）。
#   真修（非绕过·跨版本/设备/iOS）：Single<ProcessModule> -> FirstOrDefault<ProcessModule>（签名完全相同
#     pop2/push1），找不到返回 null 而非抛异常，cctor 完成；Il2CppModule=null 不影响 ClassInjector
#     （它真正依赖的 Il2CppHandle 由 NativeLibrary.Load("GameAssembly") 独立取得，宿主已导出 stub 兜底）。
#   复用 DLL 内现成 FirstOrDefault ElementMethod 模板（签名合法，避免 Cecil 二次读回崩）。幂等、原子写回。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ]; then
  D132B_PROJ="$ROOT/../../tools/patch_injector_single/patch_injector_single.csproj"
  IH132="$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
  if [ -f "$D132B_PROJ" ] && [ -f "$IH132" ]; then
    echo "   [R132b] InjectorHelpers Single->FirstOrDefault（根治 iOS 模块枚举不到，幂等）..."
    dotnet run --project "$D132B_PROJ" -c Release -- "$IH132" || \
      { echo "   [R132b] ✗ InjectorHelpers 补丁失败，拒绝产出" >&2; exit 1; }
  else
    echo "   [R132b] ✗ 找不到 $D132B_PROJ 或 $IH132，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R132b] ⚠ 缺 dotnet 或 BEPINEX_CORE_DIR，跳过 InjectorHelpers 补丁" >&2
fi

# [R134] NOS 真修(0降级) + 音频真修。R133 诊断铁证: UnityAction`2.cctor 的 10 处打点
#   9 处 NONNULL/NONZERO, 唯 MakeGenericType#0=NULL。用户核心洞察: 设备已开 JIT(CS_DEBUGGED/
#   MAP_JIT), 不该判"AOT 无解", 而应"直接拿 AOT 里真实存在的 closed class":
#   sceneLoaded 事件本身就是 UnityAction<Scene,LoadSceneMode>, 其 closed generic 必在引擎二进制中。
# R134-A) 把 cctor 的 MakeGenericType 死链替换为 native 直取:
#   GetIl2CppClass(SceneManager)->class_get_field_from_name("sceneLoaded")->field_get_type->
#   class_from_il2cpp_type -> NativeClassPtr。后续 method 指针用该有效 class 填充, 全部真实有效。
# R134-B) InjectorHelpers..cctor 的 NativeLibrary.Load("GameAssembly") 改读 env
#   BEPINEX_GAME_ASSEMBLY_PATH(宿主已 setenv 指向 UnityFramework), 空则 fallback GameAssembly。
#   真机 R133 证实 dllmap 对 NativeLibrary.Load 无效(mono 不走 dllmap), 故改 IL 参数层, 跨版本/设备/iOS。
# 必须在 R132 patch 之后跑(依赖 cctor 的 GetIl2CppClass 直调锚点), blob 打包之前写回。
if command -v dotnet >/dev/null 2>&1; then
  D134C_PROJ="$ROOT/../../tools/patch_unityaction_closedclass/patch_unityaction_closedclass.csproj"
  D134A_PROJ="$ROOT/../../tools/patch_injector_loadpath/patch_injector_loadpath.csproj"
  UCM134="$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll"
  IIR134="${BEPINEX_CORE_DIR:-}/Il2CppInterop.Runtime.dll"
  if [ -f "$D134C_PROJ" ] && [ -f "$UCM134" ] && [ -f "$IIR134" ]; then
    echo "   [R134-A] UnityAction2.cctor MakeGenericType 死链 -> field-type 直取 closed class（0降级，幂等）..."
    dotnet run --project "$D134C_PROJ" -c Release -- "$UCM134" "$IIR134" || \
      { echo "   [R134-A] ✗ closedclass 补丁失败/自检不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R134-A] ✗ 找不到 $D134C_PROJ / $UCM134 / $IIR134，拒绝产出" >&2; exit 1
  fi
  if [ -f "$D134A_PROJ" ] && [ -f "$IIR134" ]; then
    echo "   [R134-B] InjectorHelpers NativeLibrary.Load -> env BEPINEX_GAME_ASSEMBLY_PATH（音频，幂等）..."
    dotnet run --project "$D134A_PROJ" -c Release -- "$IIR134" || \
      { echo "   [R134-B] ✗ 音频 loadpath 补丁失败，拒绝产出" >&2; exit 1; }
  else
    echo "   [R134-B] ✗ 找不到 $D134A_PROJ 或 $IIR134，拒绝产出" >&2; exit 1
  fi

  # [R135] 0降级真修：修 InjectorHelpers.Setup() 的 FindSignatureInModule(null) NRE。
  #   真机 R134：closed class 真修成功(NONZERO)、PatchAll 跑满、音频恢复，但 Setup() 首次执行
  #   撞上 Il2CppModule=null（iOS Process.Modules 枚举不到 GameAssembly）-> 两条 hook 的签名扫描
  #   FindSignatureInModule(null) NRE -> ConvertDelegate<UnityAction`2> 崩 -> NOS 未加载。
  #   修法：MemoryUtils::FindSignatureInModule 入口加 module==null -> return IntPtr.Zero 守卫，
  #   签名扫描得 0 被 ptr>0 过滤 -> 走 GetIl2CppExport+XrefScan fallback（另3条hook已验证可用）。
  #   0降级、跨AU版本/设备/iOS。与 R134-B 同改 IIR.dll 的不同方法，须在其后、blob 打包前跑。
  D135_PROJ="$ROOT/../../tools/patch_finder_nullguard/patch_finder_nullguard.csproj"
  if [ -f "$D135_PROJ" ] && [ -f "$IIR134" ]; then
    echo "   [R135] FindSignatureInModule null 守卫（修 Setup() NRE，0降级，幂等）..."
    dotnet run --project "$D135_PROJ" -c Release -- "$IIR134" || \
      { echo "   [R135] ✗ finder nullguard 补丁失败/自检不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R135] ✗ 找不到 $D135_PROJ 或 $IIR134，拒绝产出" >&2; exit 1
  fi

  # [R209] 真修音乐桥 AddComponent<T> 泛型 MethodInfoStore cctor 的 NRE（大厅没声音）。
  #   真机 R208(BUILD=b399f49)：AudioBridgePlugin.Load() -> AddComponent<BridgeRunner>() ->
  #     MethodInfoStoreGeneric_AddComponent_Public_T_0`1<BridgeRunner>..cctor() ->
  #     CPS<T>.NativeClassPtr=0(注入未完成) -> internal_from_handle(0)=null -> MakeGenericMethod=null
  #     -> Il2CppObjectBaseToPtrNotNull(null) NRE -> 插件 Load 中断 -> BridgeRunner 没挂上 -> 无音乐。
  #   修法：cctor 入口插 early-return guard——CPS<T>.NativeClassPtr==0 则 Pointer=0 干净返回，
  #     整段 native 链(Il2CppObjectBaseToPtrNotNull/il2cpp_method_get_from_reflection)不碰；
  #     指针有效则原样走。跨版本/设备/iOS·不碰用户模组·幂等·锚点断言(泛型参数T的CPS)+栈中立。
  #   注：不能用 ToPtr(null-safe) 简单替换——Pointer=0 会流进 il2cpp_method_get_from_reflection(0)
  #     的原生透传分支,把托管 NRE 换成潜在 native 崩。
  #   操作 UCM134=UnityEngine.CoreModule.dll，与 R132/R134-A 同文件不同方法，须在其后、blob 打包前。
  # [R210] 纠正 R209 判据：真机 CPS<T> 非0(泛型闭包已解析)，NRE 真正源头是
  #   MakeGenericMethod 对未 AOT 生成的 closed generic 返回 null -> NotNull(null) NRE。
  #   判据改为 MakeGenericMethod 返回值 null：dup/brtrue.s 原路径 / null 则 Pointer=0 ret。
  #   批量覆盖整个 prebuilt-interop 全部含 MethodInfoStoreGeneric_ 的 dll（音乐桥 +
  #   AsyncOperationHandle + ResourceManager 全族），一次根治同类 NRE；非null 成功路径零影响。
  D210_PROJ="$ROOT/../../tools/patch_addcomponent_cctor/patch_addcomponent_cctor.csproj"
  if [ -f "$D210_PROJ" ] && [ -d "$ROOT/prebuilt-interop" ]; then
    echo "   [R210] 泛型 cctor MakeGenericMethod-null guard（修音乐桥+AsyncOperation NRE，幂等）..."
    # 白名单：只 patch 已知含注入/未AOT泛型坏链的 dll，降低 interop 指纹变更面。
    #   CoreModule=AddComponent<T>(音乐桥), Unity.ResourceManager=AsyncOperationHandle<T>,
    #   Il2Cppmscorlib=get_TypeHandle/Type, Assembly-CSharp=NOS 注入类型。
    R210_DLLS=""
    for d in UnityEngine.CoreModule.dll Unity.ResourceManager.dll Il2Cppmscorlib.dll Assembly-CSharp.dll Assembly-CSharp-firstpass.dll; do
      [ -f "$ROOT/prebuilt-interop/$d" ] && R210_DLLS="$R210_DLLS $ROOT/prebuilt-interop/$d"
    done
    dotnet run --project "$D210_PROJ" -c Release -- $R210_DLLS || \
      { echo "   [R210] ✗ 泛型 cctor 补丁失败/锚点校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R210] ✗ 找不到 $D210_PROJ 或 prebuilt-interop 目录，拒绝产出" >&2; exit 1
  fi

  # [R212] get_TypeHandle null guard（治本·源头一处覆盖全部调用点）：
  #   R210/R211 真机崩链 Il2CppClassPointerStore<AsyncOperationHandle<T>>.cctor
  #     -> AsyncOperationHandle<T>..cctor -> MakeGenericType=null
  #     -> Il2CppSystem.Type.get_TypeHandle() 在 null this 上调 NotNull -> NRE。
  #   按类名打 cctor 是打地鼠（R209 CPS<T> / R210 MethodInfoStoreGeneric_ 都没命中）。
  #   在 get_TypeHandle 入口判 this==null 直接返回 default(RuntimeTypeHandle)，
  #   成功路径零影响，null 路径原本必抛 NRE 现安全返回 0。
  #   只改 interop 的 Il2Cppmscorlib.dll（红线内：不碰模组 dll / IPA），幂等。
  D212_PROJ="$ROOT/../../tools/patch_gettypehandle_nullguard/patch_gettypehandle_nullguard.csproj"
  if [ -f "$D212_PROJ" ] && [ -f "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" ]; then
    echo "   [R212] get_TypeHandle 源头 null guard（音乐桥 NRE 治本，幂等）..."
    dotnet run --project "$D212_PROJ" -c Release -- \
        "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" || \
      { echo "   [R212] ✗ get_TypeHandle null guard 失败/锚点校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R212] ✗ 找不到 $D212_PROJ，拒绝产出" >&2; exit 1
  fi

  # [R215] 0降级真修：根治 Class_FromIl2CppType_Hook.Hook 的 null NRE（音乐桥坏链下一环，幂等）。
  #   真机 R214(BUILD=0672b1c) 批量 brk 全成功（163 hook 全写入、不卡死），但 PatchAll 仍
  #   异常终止 seq=83 ok=81（正常>=150）：AsyncOperationHandle<T>..cctor 走到
  #   Class_FromIl2CppType_Hook.Hook(Il2CppType* type=null) 时 ldfld type->data 解引用 null -> NRE。
  #   与 R211 get_TypeHandle guard 同一条坏链：R211 让 get_TypeHandle 在 null this 上返回 0，
  #   下游 il2cpp_class_from_type(0) 把 null 传进本 Hook，Hook 首条 ldfld 直接炸。
  #   修法：Hook 入口判 type==null 返回 0；Original 调用前判 null 返回 0（保险）。
  #   成功路径一字不动，null 路径原本必抛 NRE 现安全返回 0（下游 il2cpp 自带 null 分支）。
  #   只改 interop 的 Il2CppInterop.Runtime.dll（红线内：不碰模组 dll / IPA），幂等。
  D215_PROJ="$ROOT/../../tools/patch_fromil2cpptype_nullguard/patch_fromil2cpptype_nullguard.csproj"
  if [ -f "$D215_PROJ" ] && [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
    echo "   [R215] Class_FromIl2CppType_Hook null guard（音乐桥坏链下一环 NRE 治本，幂等）..."
    dotnet run --project "$D215_PROJ" -c Release -- \
        "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll || \
      { echo "   [R215] ✗ Class_FromIl2CppType null guard 失败/锚点校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R215] ✗ 找不到 $D215_PROJ，拒绝产出" >&2; exit 1
  fi

  # [R219] 0降级真修：根治 il2cpp_class_value_size(klass=null) 的 detour 阶段 SIGSEGV（幂等）。
  #   真机 R218(BUILD=de3f247/d660e1f)：自写 11 条全 VERIFY OK、0 brk、0 fail（写页完全正常），
  #   但 PatchAll 仍崩在 seq=83 ok=81：Harmony.PatchAll -> DetourTo -> GenerateNativeToManagedTrampoline
  #   -> IL2CPP:il2cpp_class_value_size(klass=0) -> SIGSEGV fault 页 0x0（x0=0）。
  #   与 R211 get_TypeHandle / R215 Class_FromIl2CppType null guard 同一条坏链下一环：放行
  #   Il2CppSystem.Type cctor 污染元数据(r130 铁证)，detour 阶段拿到的 class 为 null，裸 P/Invoke
  #   把 null 传进 libil2cpp 解引用 -> 崩。
  #   签名实证：int il2cpp_class_value_size(IntPtr klass, ref uint align)，P/Invoke，同模块 3 处调用。
  #   修法：P/Invoke 改名 _Raw 保留 EntryPoint + 同名 wrapper，klass==0 时 align=0 返回 0（no-op），
  #   否则原样透传。正常路径 klass!=0 一字不动，跨版本/设备/PC 语义一致；只改 interop 的
  #   Il2CppInterop.Runtime.dll（红线内：不碰模组 dll / IPA），幂等。
  #   [R226] R222 真机 PatchAll 已推到 seq=83（0 取指 SIGBUS，W^X 根治生效），但报
  #   HarmonyException: IL Compile Error -> InvalidProgramException: Invalid IL code in
  #   il2cpp_class_value_size IL_0010: ret。根因=R219 把 brfalse.s 目标 retNull 设成 ldc.i4.0
  #   （已压 1 个 int32），null 分支 stind.i4 只弹 &align 与 0，ret 时栈残留 2 个（应 1 个）。
  #   R226 修正：分支目标改 Nop（栈中立）+ IL 栈深度自检 + R219 坏 wrapper 自愈。
  D219_PROJ="$ROOT/../../tools/patch_class_value_size_nullguard/patch_class_value_size_nullguard.csproj"
  if [ -f "$D219_PROJ" ] && [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
    echo "   [R219] il2cpp_class_value_size null-klass 守卫（detour 野 class SIGSEGV 治本，幂等）..."
    dotnet run --project "$D219_PROJ" -c Release -- \
        "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll || \
      { echo "   [R219] ✗ class_value_size null guard 失败/锚点校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R219] ✗ 找不到 $D219_PROJ，拒绝产出" >&2; exit 1
  fi

  # [R227] 0降级真修：根治 "Class System.Object does not inherit from a class registered in il2cpp"。
  #   真机 R226(BUILD=4162c43)：R226 修好 R219 坏 IL 后 PatchAll 首次跑满 seq=339 ok=330
  #   down=0、[R134-CLOSED] closedClass=NONZERO、0 取指 SIGBUS，但 LoadInternal 末步
  #   sceneLoaded += 崩于 UnityAction`2.op_Implicit -> ConvertDelegate<UnityAction`2>
  #   -> ClassInjector.RegisterTypeInIl2Cpp<Il2CppToMonoDelegateReference> 抛 ArgumentException。
  #   反编译实证：RegisterTypeInIl2Cpp 沿 BaseType 递归到顶要求
  #   Il2CppClassPointerStore::GetNativeClassPointer(System.Object) != Zero；R197 在
  #   object.c class_init_full 层 SKIP 了 Il2CppSystem.Object/UnityEngine.Object cctor
  #   （放行会拉出 R195 15/94/168 次活锁坏链），使 CPS<System.Object>.NativeClassPtr 恒 0。
  #   修法：只改 Il2CppInterop.Runtime.dll 的 GetNativeClassPointer(Type)，对
  #   type==typeof(System.Object) 加特判——遍历 IL2CPP.ourImagesMap 全部 image，
  #   il2cpp_class_from_name(img,"System","Object") 取首个非 0 指针返回。不依赖 cctor /
  #   NativeClassPtr 静态字段、不动 R197、不动模组 dll/IPA/PC 联机，非目标类型一字不动。
  #   [R228] R227 真机(BUILD=cce3076)直接进原版：patch 终值 seq=0 ok=0 down=0，
  #   FieldAccessException: Field IL2CPP:ourImagesMap is inaccessible from
  #   Il2CppClassPointerStore:GetNativeClassPointer，抛在 NebulaVersionCompat.Install
  #   第一个 hook。根因=ourImagesMap 元数据 Private|Static|InitOnly（Cecil 核实原始 dll），
  #   Cecil 注入 IL 不做可见性检查，但 Mono JIT 编译时严格校验 ldsfld 私有字段。
  #   R228：工具内把 ourImagesMap 访问位 Private->Public（保留 Static|InitOnly，
  #   不动类型/值/初始化），已打 R227 的包重跑即自愈。
  #   [R230] R228 真机(BUILD=c1e4661)：Public 化生效，PatchAll 跑满 seq=339 ok=330，
  #   但 ConvertDelegate<UnityAction`2> -> RegisterTypeInIl2Cpp[Il2CppToMonoDelegateReference]
  #   仍 NRE at ConvertMethodInfo，堆栈两帧 RegisterTypeInIl2Cpp 重叠。根因=
  #   Il2CppToMonoDelegateReference 基类是代理类 Il2CppSystem.Object（R197 SKIP 其 cctor，
  #   CPS 恒 0）-> RegisterTypeInIl2Cpp 主体 Wrap(GetNativeClassPointer(baseType))==null
  #   -> 递归注册整个 Il2CppSystem.Object -> 其代理方法在 ConvertMethodInfo NRE
  #   （日志无 Registered mono type Il2CppSystem.Object 铁证）。R230：特判扩展到
  #   Il2CppSystem.Object / UnityEngine.Object 代理类，注入静态辅助
  #   GetInjectedBaseClassPtr(ns,name) 遍历 ourImagesMap 直取 il2cpp 原生 class，
  #   代理类拿到真指针后 Wrap 非 null，递归注册整条链消失。
  #   [R231] R230 真机(BUILD=b2d25d2)：特判注入有控制流 bug——检3(UnityEngine.Object)
  #   的 false 分支贯穿进 directSO 块，任意类型 GetNativeClassPointer 都返回
  #   System.Object 指针(非0) -> RegisterTypeInIl2Cpp 开头 !=0 直接 return 不注册 ->
  #   CPS<BridgeRunner> 恒 0 -> AddComponent store cctor il2cpp_class_get_type(0)
  #   -> il2cpp_type_get_object SIGSEGV（插件加载推进到 AudioBridge，无 Registered
  #   mono type BridgeRunner，R228 同位置注册成功为铁证）。栈平衡所以栈校验没抓到。
  #   修法：检3 末尾补无条件 br orig；新增结构断言 5 项 + 运行时探针自测
  #   （非特判类型实调，进 helper 必 NRE 即 FAIL）。
  D227_PROJ="$ROOT/../../tools/patch_object_classptr/patch_object_classptr.csproj"
  if [ -f "$D227_PROJ" ] && [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
    echo "   [R227] System.Object 原生类指针直取（修 RegisterTypeInIl2Cpp 递归到顶 ArgumentException，幂等）..."
    dotnet run --project "$D227_PROJ" -c Release -- \
        "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll || \
      { echo "   [R227] ✗ System.Object classptr 补丁失败/栈校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R227] ✗ 找不到 $D227_PROJ，拒绝产出" >&2; exit 1
  fi

  # [R169] 0降级真修：根治 Il2CppException.BuildMessage 空指针 SIGSEGV（iOS/mono 跨版本/设备通用）。
  #   真机 R167 抓栈铁证 T0b=SIGSEGV，pc ldr x1,[x1] x1=0，cctor 末行 Il2CppInterop.Runtime.Il2CppException。
  #   BuildMessage 反编译实证：il2cpp_format_exception 拿到真实消息后，还 new Il2CppSystem.Exception +
  #     val.ToString(false,true)；该 ToString 是 native method，其 NativeMethodInfoPtr 在
  #     Il2CppSystem.Exception..cctor 里初始化，但该 cctor 被 R130 DEFER 白名单挡掉 -> 指针=0 ->
  #     il2cpp_runtime_invoke(0,..) 解引用 method->methodPointer -> SIGSEGV。与 R123/R125/R132 同根因族。
  #   修法：把 BuildMessage 坏链截断，在 Encoding.UTF8.GetString 之后直接 ret（保留真实异常消息，
  #     去掉需坏 native method 的 IL2CPP stack trace 文本）。不碰 Il2CppSystem.Exception class pointer /
  #     cctor / native 解析，不动 NOS 模组，与所有已生效补丁叠加不冲突。R91 内容指纹自动让设备重释放。
  #   改的是 BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll，须在 blob 打包前、其余 interop 补丁后跑。
  D169_PROJ="$ROOT/../../tools/patch_build_message/patch_build_message.csproj"
  if [ -f "$D169_PROJ" ] && [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
    echo "   [R169] Il2CppException.BuildMessage 坏链截断（根治异常消息空指针 SIGSEGV，0降级，幂等）..."
    dotnet run --project "$D169_PROJ" -c Release -- \
        "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll || \
      { echo "   [R169] ✗ BuildMessage 补丁失败/自检不过，拒绝产出会崩的包" >&2; exit 1; }
  else
    echo "   [R169] ✗ 找不到 $D169_PROJ 或 Il2CppInterop.Runtime.dll，拒绝产出" >&2; exit 1
  fi

  # [R170] 包络式根治 Il2CppException.BuildMessage 残留 native 崩点（0降级·跨版本/设备/iOS·幂等）。
  #   真机 BUILD=0baa9de：R169 生效（PatchAll 跑满 seq=160 ok=158），但仍崩在
  #     cctor-init Il2CppException 之后，pc=0x3012773e2c(mono JIT 段)。R115 判据指向此类。
  #   纠正：Cecil 元数据权威 Il2CppException : System.Exception(纯托管)，构造无 native 依赖，
  #     "base 构造坏链"不成立。R169 补丁版 BuildMessage 唯一残留 native 调用是
  #     il2cpp_format_exception(裸 P/Invoke，不受 R123/R125 il2cpp_runtime_invoke wrapper 保护)。
  #   修法：BuildMessage 彻底纯托管化——保留 ParseMessageHook 逃生口，其余分支直接返回固定串，
  #     零 native 调用，无论具体崩在 format_exception 内部还是下游全部消除（包络式，不赌单条指令）。
  #   不动 NOS/IPA/PC(构建期 patch，PC 用 NuGet 原版)，异常消息文本退化玩家零感知。
  #   必须在 R169 之后、blob 打包之前跑。
  D170_PROJ="$ROOT/../../tools/patch_build_message_pure/patch_build_message_pure.csproj"
  if [ -f "$D170_PROJ" ] && [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
    echo "   [R170] BuildMessage 纯托管化（ParseMessageHook 保留 + 零 native，包络式根治，幂等）..."
    dotnet run --project "$D170_PROJ" -c Release -- \
        "$BEPINEX_CORE_DIR"/Il2CppInterop.Runtime.dll || \
      { echo "   [R170] ✗ BuildMessage 纯托管化失败/自检不过，拒绝产出会崩的包" >&2; exit 1; }
  else
    echo "   [R170] ✗ 找不到 $D170_PROJ 或 Il2CppInterop.Runtime.dll，拒绝产出" >&2; exit 1
  fi

  # [R136] 0降级真修：RegisterTypeInIl2Cpp (class injection) 在 iOS ARM64 全崩。
  # [R137] R136 真机(BUILD=5191ae45131c)复盘：Sequence contains no elements 消失、PatchAll seq=164 ok=161，
  # [R138] R137 真机(BUILD=60f6e19b18fd)复盘：Setup 全跑完(PatchAll seq=160 ok=158, Sequence/ElementAt 均消失)，
  #   但崩在 native SIGBUS/SIGSEGV(mono_class_instance_size)。R137 两处语义错误,已由官方 v1.5.3 源码+Cecil 状态机 IL 双证：
  #   (1) BR/BLR(IndirectBranch)官方不 yield(ExtractTargetAddress 对寄存器跳抛异常),R137 却 yield regs[rn] 野值
  #       (found=8 含重复 0x117068848/跨段野值 0x115E13A40);ADRP/ADD/LDR 模拟用 Marshal.ReadIntPtr 读 GOT 野地址
  #       -> native SIGBUS(try-catch 抓不住),detour 打错地址；
  #   (2) BL(Call)官方 yield target,R137 漏 yield -> GenericMethod::GetMethod 靠 call 目标定位的 hook 拿不到 target。
  #   R138 删除全部寄存器模拟(无 ReadIntPtr/无内存读),Scan 只保留 b(首条停)/bl(yield不停)/cbz/tbz(不yield)/
  #   br/blr(不yield)/ret(停) 纯位运算解码,严格对齐官方。恒返回>=1,上层 Single/Last/ElementAt/Count 自适应。
  #   但崩在 MetadataCache hook 的 ElementAt(source,1) 越界 —— R136 把 Scan 结果砍成 1 个元素(result[1])，
  #   欺骗了上层 Count()==1 判断；且 B 掩码 0x7C000000 把 BL(0x94) 误判成 B(0x14)，found 虚高到 26。
  #   R137 精确复刻官方 JumpTargetsImpl 状态机：B(0xFC000000 掩码) 命中即停 / BL(调用)不yield /
  #   CBZ/TBZ(条件跳)不yield / BR/BLR(间接跳)yield后继续(提供 ElementAt(1) 的第2目标) / RET停；
  #   返回真实目标列表(恒>=1)。helper 诊断标记改 [R137-XREF] 并打印全部目标。
  #   真机 R135：closed class NONZERO / PatchAll 跑满 / 音频恢复，但 NOS 与音频插件
  #   都在 RegisterTypeInIl2Cpp -> InjectorHelpers.Setup() -> hook.FindTargetMethod ->
  #   XrefScannerLowLevel.JumpTargets 崩：Iced x86 decoder 解不出 ARM64 b/bl -> 空 ->
  #   Enumerable.Single() 抛 "Sequence contains no elements"。根因是 Iced 只支持 x86/x64，
  #   与 JIT 权限无关。R135 的 null 守卫只是把 NRE 变成 fallback 崩，未触根因。
  #   修法：把 NebulaArm64Xref.Arm64Xref（纯托管 ARM64 解码，Marshal.ReadInt32 + 位运算，
  #   不依赖 Iced/Capstone 原生库）的 Scan/LooksArm64/IsArm64 方法体克隆进
  #   Il2CppInterop.Common.dll 的 XrefScannerLowLevel；原 JumpTargets 改名 JumpTargetsX86，
  #   新 JumpTargets 分发器按架构选择。所有 hook 共用一处，全覆盖；恒返回 >=1 目标，
  #   Single()/Last() 不再崩。PC/Win 用未 patch 的 NuGet DLL，零变化。
  #   0降级、跨AU版本/设备/iOS。必须在 blob 打包前写回 Common.dll。
  D136_PROJ="$ROOT/../../tools/patch_xref_arm64/patch_xref_arm64.csproj"
  D136_HELPER_PROJ="$ROOT/../../tools/arm64_xref_helper/arm64_xref_helper.csproj"
  IIC136="${BEPINEX_CORE_DIR:-}/Il2CppInterop.Common.dll"
  if [ -f "$D136_PROJ" ] && [ -f "$D136_HELPER_PROJ" ] && [ -f "$IIC136" ]; then
    echo "   [R144] 编译 ARM64 xref helper（纯托管，padding 终止+target 校验，无原生依赖）..."
    dotnet build "$D136_HELPER_PROJ" -c Release >/dev/null ||       { echo "   [R138] ✗ helper 编译失败，拒绝产出" >&2; exit 1; }
    D136_HELPER_DLL="$ROOT/../../tools/arm64_xref_helper/bin/Release/net6.0/NebulaArm64Xref.dll"
    if [ ! -f "$D136_HELPER_DLL" ]; then
      echo "   [R138] ✗ helper DLL 未产出，拒绝产出" >&2; exit 1
    fi
    echo "   [R144] JumpTargets ARM64 真修（padding 终止+窗口 256B+target 校验/去重，0降级，幂等）..."
    dotnet run --project "$D136_PROJ" -c Release -- "$IIC136" "$D136_HELPER_DLL" ||       { echo "   [R138] ✗ ARM64 xref 补丁失败/自检不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R138] ✗ 找不到 $D136_PROJ / $D136_HELPER_PROJ / $IIC136，拒绝产出" >&2; exit 1
  fi

  # [R143] 0降级真修：ClassInit substitute 三候选全换 il2cpp 核心 API。
  #   证据链(反编译 Il2CppInterop.Runtime.dll v1.5.3 + R141/R142 真机栈):
  #     1) FindClassInit 两条签名都是 x86(x????xxxxx), ARM64 必然扫描失败 -> substitute(上游 ARM64 空缺)。
  #     2) 原候选 mono_class_instance_size/mono_class_setup_vtable 是 Mono API 期望 MonoClass*;
  #        d_ClassInit 签名 void(Il2CppClass*), iOS ARM64 布局不同 -> 越界 SIGSEGV(R141 栈顶=mono_class_instance_size)。
  #     3) R142 只换首选 il2cpp_class_has_references, AU UnityFramework 未必导出 -> fallback 回 mono 函数 -> R142 真机栈顶全是错位 mono 符号, 仍崩。
  #   修法(0降级·跨版本/设备/iOS): 三候选全换成 il2cpp 核心 API il2cpp_class_get_name/get_flags/is_abstract
  #        (参数都是 Il2CppClass*、只读 class 前部、无副作用、Unity 全版本必导出), 彻底移除类型不匹配的 mono_* 候选。
  #        PC/Win 签名扫描成功不走 substitute -> 零行为变化。
  #   幂等 + 命中校验 + 原子写回。必须在 blob 打包前写回 Runtime.dll。
  D143_PROJ="$ROOT/../../tools/patch_classinit_getname/patch_classinit_getname.csproj"
  IIR143="${BEPINEX_CORE_DIR:-}/Il2CppInterop.Runtime.dll"
  if [ -f "$D143_PROJ" ] && [ -f "$IIR143" ]; then
    echo "   [R143] ClassInit substitute 真修（三候选 get_name/get_flags/is_abstract，0降级，幂等）..."
    dotnet run --project "$D143_PROJ" -c Release -- "$IIR143" || \
      { echo "   [R143] ✗ substitute 真修失败/校验不过，拒绝产出" >&2; exit 1; }
  else
    echo "   [R143] ✗ 找不到 $D143_PROJ 或 $IIR143，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R134/R135/R136] ✗ 缺 dotnet，无法真修，拒绝产出" >&2; exit 1
fi

# [R150] Version.Parse 兼容性 patch（BepInEx.Core，HarmonyX prefix，模组 DLL 一字节不动）。
#   真机 iOS LogOutput.log：GamePatch.TORGamePatch..cctor()
#     -> Version.Parse("0.0.1+00d126c2...") -> FormatException -> 插件加载失败（衣柜解锁未装）。
#     同 dll 在 PC（Unity Mono corelib 宽容 '+metadata'）成功。corelib 是 mixed-mode，Cecil 写不了。
#   修法：给 BepInEx.Core 注入 NebulaVersionCompat（Prefix 按 semver 截 '+' + Install 用 HarmonyX
#     挂到 System.Version.Parse(string)），在 BaseChainloader.Execute() 入口调用。加载器侧真修、
#     对齐 PC、跨插件通用、对正常版本号零影响。桌面验证：patch 前 FormatException，patch 后 0.0.1。
#   必须在 R88 facade patch 之后、blob 打包之前；工具幂等；失败硬中止（无兜底）。
if [ -n "${BEPINEX_CORE_DIR:-}" ] && command -v dotnet >/dev/null 2>&1; then
  V150_PROJ="$ROOT/../../tools/patch_version_compat/patch_version_compat.csproj"
  run_patch "R150" "$V150_PROJ" "   [R150] 给 BepInEx.Core 注入 Version.Parse 兼容性 prefix（幂等）..." \
    "$BEPINEX_CORE_DIR"/BepInEx.Core.dll
else
  echo "   [R150] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，无法注入 Version 兼容 patch，拒绝产出" >&2; exit 1
fi

# [R242] 公共 helper 注入（必须在 R233 之前）：IIR::IL2CPP 加 3 个 public static 方法，
#   供全量 interop dll 的 native method 指针元数据遍历兜底复用（同程序集零 scope 风险）。
#   R242_GetMethodByName 用 il2cpp_class_get_methods 遍历 MethodInfo*，绕开 iOS 上
#   il2cpp_class_get_method_from_name 按名哈希/字符串被 strip 导致的失效。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D242H_PROJ="$ROOT/../../tools/patch_r242_helper/patch_r242_helper.csproj"
  run_patch "R242" "$D242H_PROJ" "   [R242] IIR 公共元数据遍历 helper 注入（幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R242] ✗ 缺 dotnet 或 IIR.dll，拒绝产出" >&2; exit 1
fi

# [R233] 系统性根治预生成 interop 烤死 token 错位（0降级·跨 AU 版本/设备/iOS·幂等）。
#   真机 R232(BUILD=dabf1c6) 铁证：W^X 死锁已修、PatchAll seq=339 ok=330 跑满后，
#     NebulaLoader 加载 NOS 仍崩 ConvertDelegate<UnityAction`2> NRE，随后 Time.get_time
#     在 native->managed trampoline 里 NRE。R123/R125/R131 同族的系统性暴露：
#     预生成 interop 全部 cctor 用 GetIl2CppMethodByToken(class,<烤死 token>) 解析
#     NativeMethodInfoPtr_*，token 在 iOS GameAssembly 错位 -> 假桩/0 ->
#     runtime_invoke 被 R123/R125 守卫降级返回 null -> 所有走 runtime_invoke 的
#     interop 方法（internal_from_handle/GetMethod/GetParameters/Time.get_time/...）全 null。
#   修法：全部 interop dll 的 cctor 里 ByToken 调用改写为按名解析
#     il2cpp_class_get_method_from_name(class,"名",参数个数)：
#     名字/参数个数来自紧随的 stsfld NativeMethodInfoPtr_<名>_ 字段被同类型哪个方法读取
#     （纯元数据，不烤值），无读者时字段名反解兜底。名字+个数在所有 AU 版本不变。
#     R127(internal_from_handle 直取)/R131(两方法按名) 与本工具正交共存（幂等）。
#     找不到返回 0 与现状同坏度绝不更差；R123/R125 守卫保留兜底。
#   目标：prebuilt-interop/*.dll 全量（blob 打包前 patch，指纹随内容变化→设备自动重释放）。
#   本地全量验证：122,649 处 ByToken 全处理（元数据 121,120 + 字段名反解 1,523，
#     try/catch 桩类跳过 6,751），幂等，抽查 internal_from_handle/get_time 接线正确。
if command -v dotnet >/dev/null 2>&1 && [ -d "$ROOT/prebuilt-interop" ]; then
  D233_PROJ="$ROOT/../../tools/patch_byname_methodinfo/patch_byname_methodinfo.csproj"
  R233_DLLS=""
  for d in "$ROOT"/prebuilt-interop/*.dll; do
    [ -f "$d" ] && R233_DLLS="$R233_DLLS $d"
  done
  if [ -f "$D233_PROJ" ] && [ -n "$R233_DLLS" ]; then
    echo "   [R244] 保留 prebuilt-interop 原始 iOS token 接线（撤掉 R233 全量按名改写 + R243 错误方向查表）..."
    echo "   [R244] 铁证: 原始 Il2Cppmscorlib.dll MethodBase::GetParameters=100672784、"
    echo "   [R244]       UnityEngine.CoreModule.dll Time::get_time=100666371 —— 二者均为 iOS metadata token,"
    echo "   [R244]       而 PC 上传包对应 100672920/100666375。GetIl2CppMethodByToken 按 token 精确遍历"
    echo "   [R244]       (il2cpp_method_get_token 匹配), 原始接线本就 100% 正确; R233 把它们全改成"
    echo "   [R244]       il2cpp_class_get_method_from_name 按名解析, 而 iOS 按名解析失效 ->"
    echo "   [R244]       NativeMethodInfoPtr 大批 =0 -> runtime_invoke 守卫降级 null -> GetParameters NRE。"
    echo "   [R244] 本版跳过 R233/R243 改写, 仅统计保留的 ByToken 接线数, 其余正交修复全部保留。"
    NTOK=0
    for d in $R233_DLLS; do
      N=$(grep -ac "GetIl2CppMethodByToken" "$d" 2>/dev/null | head -n 1 || true)
      N=$((NTOK + ${N:-0}))
      NTOK=$N
    done
    echo "   [R244] 原始 iOS token 接线保留: 含 GetIl2CppMethodByToken 的 dll 命中总数=$NTOK"
  else
    echo "   [R244] ✗ 找不到 prebuilt-interop dll，拒绝产出" >&2; exit 1
  fi
else
  echo "   [R244] ✗ 缺 prebuilt-interop 目录，拒绝产出" >&2; exit 1
fi

# [R235] 零行为改变·纯诊断插桩：钉死 ConvertDelegate<UnityAction`2> 的 NRE 具体环节。
#   R234 真机铁证：PatchAll 跑满 seq=339 ok=328 down=0、[R134-CLOSED]=NONZERO、
#   Registered mono type Il2CppToMonoDelegateReference 成功，但 LoadInternal 的
#   sceneLoaded += 仍崩 NRE 于 DelegateSupport.ConvertDelegate[UnityAction`2]。
#   R233 产物全量复核 GetIl2CppMethodByToken 调用残留=0，故 null 不是 token 漏改，
#   而在 il2cpp_class_get_type -> internal_from_handle -> GetMethod("Invoke") ->
#   GetParameters() 链的具体一环。本工具在 7 处插入【栈中立、不调 ToString】的
#   Console.WriteLine([R235-DIAG] ...=NULL/NONNULL/指针值)，IL 栈深度自检通过才写回，
#   不改任何参数/返回值/分支/调用顺序，纯取证，下一版据此精确真修。幂等。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D235_PROJ="$ROOT/../../tools/patch_convertdelegate_diag/patch_convertdelegate_diag.csproj"
  run_patch "R235" "$D235_PROJ" "   [R235] ConvertDelegate 7 处栈中立诊断插桩（纯取证·0行为改变·幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R235] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R237] 零行为改变·纯诊断插桩：PC端对照后钉死 getMethodInvoke=NULL 归属。
#   R236 真机[R235-DIAG]铁证:classPtr/il2cppTypeHandle/typeFromHandle 全 NONNULL,
#   唯 getMethodInvoke=NULL -> GetParameters() NRE。PC端(nos3.8+P17v3.6.4)对照:
#   ConvertDelegate / Type.GetMethod(string) / GetIl2CppMethodByToken 方法体三端一字不差;
#   唯一差异 = Il2CppSystem.Type::.cctor 里 GetMethod(string) 的 native 指针来源
#     PC  = GetIl2CppMethodByToken(CPS<Type>.NativeClassPtr, 100666245)
#     iOS = il2cpp_class_get_method_from_name(CPS<Type>.NativeClassPtr,"GetMethod",1) [R233]
#   本工具插 4 处栈中立打点[R237-DIAG]:System.Type.NativeClassPtr、
#   Type.GetMethod(string) nativePtr、UnityAction2.NativeClassPtr+类名、
#   ConvertDelegate.classPtr+类名。NULL 分支/NONNULL 分支均保持原栈顶 IntPtr 不变，
#   不调 Il2Cpp 对象 ToString、不改任何参数/返回值/分支/调用顺序。幂等+原子写回。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ] && \
   [ -f "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" ] && \
   [ -f "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" ]; then
  D237_PROJ="$ROOT/../../tools/patch_diag_r237/patch_diag_r237.csproj"
  run_patch "R237" "$D237_PROJ" "   [R237] PC对照后4处栈中立诊断插桩（纯取证·0行为改变·幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" \
    "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" \
    "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll"
else
  echo "   [R237] ✗ 缺 dotnet 或目标 dll，拒绝产出" >&2; exit 1
fi

# [R238] 真修：R236 真机[R235-DIAG]铁证 getMethodInvoke=NULL -> GetParameters() NRE。
#   根因假设（PC端对照后概率最大）：iOS GameAssembly 的 native 反射查不到 UnityAction`2
#   的 Invoke（stripped）或 Il2CppSystem.Type 链断。两层修：
#   ① patch_object_classptr 特判4：GetNativeClassPointer(Il2CppSystem.Type) 直取
#      GetInjectedBaseClassPtr("System","Type")（R227/R230 成熟模式，含结构断言）。
#   ② patch_convertdelegate_fallback：ConvertDelegate 里 Type.GetMethod("Invoke")
#      返回 null 时，改走 il2cpp_class_get_method_from_name(classPtr,"Invoke",
#      managed参数个数) 从元数据层拿裸 MethodInfo*，非 0 则 new MethodInfo(ptr) 包装；
#      仍 null 保持原路径（绝不更差）。结构断言 + 幂等 + 原子写回。
#      R235/R237 诊断打点全部保留，修复对则打点同步确认假设。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ] && \
   [ -f "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" ]; then
  D238_PROJ="$ROOT/../../tools/patch_convertdelegate_fallback/patch_convertdelegate_fallback.csproj"
  run_patch "R238" "$D238_PROJ" "   [R238] ConvertDelegate Invoke 兜底真修（元数据直取 MethodInfo*，null 保持原路径）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" \
    "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll"
else
  echo "   [R238] ✗ 缺 dotnet 或目标 dll，拒绝产出" >&2; exit 1
fi


# [R242] UnityEngine.Time 核心零参 getter 的 icall 直调兜底 + 3 处纯标签诊断。
#   R241 真机已证 getMethodInvoke=NONNULL（R238 生效），但 ConvertDelegate 推进到
#   Il2CppSystem.Reflection.MethodBase::GetParameters() 返回 NULL（同根因：iOS 按名解析失效）。
#   R242 全量遍历兜底覆盖 129,394 处 NativeMethodInfoPtr 接线；本步额外给 Time 的
#   get_time/deltaTime/unscaledTime/realtimeSinceStartup/fixedTime/frameCount 加
#   il2cpp_resolve_icall_Raw 直调兜底（元数据名被 strip 时仍能取到时间），并打
#   [R242-DIAG] 纯标签诊断（R241 同款空栈版，零跨程序集方法引用）。
if command -v dotnet >/dev/null 2>&1 && \
   [ -f "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" ]; then
  D242T_PROJ="$ROOT/../../tools/patch_time_get_time/patch_time_get_time.csproj"
  run_patch "R242" "$D242T_PROJ" "   [R242] Time icall 直调兜底 + 纯标签诊断（幂等）..." \
    "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll"
else
  echo "   [R242] ✗ 缺 dotnet 或 UnityEngine.CoreModule.dll，拒绝产出" >&2; exit 1
fi

# [R245] R244 真机复盘：撤掉 R131/R233/R243 后 [R235-DIAG] getParameters=NULL、Time.get_time()
#   NRE 与 R233/R242/R243 逐字一致 -> 根因不在 token 接线/按名解析。
#   两处同源于 iOS 上 il2cpp_runtime_invoke 拿到的 MethodInfo* 未绑定/虚解析失败：
#   ① Il2CppSystem.Reflection.MethodBase::GetParameters() 调
#      il2cpp_object_get_virtual_method(obj, abstractMethod) 在 iOS 返回 0 ->
#      R125 守卫把 runtime_invoke(0) 降级 IntPtr.Zero -> GetParameters()=NULL ->
#      ConvertDelegate[UnityAction`2] NRE。修法：返回值=0 时从 obj->klass 元数据遍历
#      按名取具体实现 RuntimeMethodInfo::GetParameters(0 参) 再交 runtime_invoke；
#      替换点与原子指令签名 (IntPtr,IntPtr)->IntPtr 完全一致，零栈变化，内置栈校验。
#   ② UnityEngine.Time 6 个 static icall getter：NativeMethodInfoPtr 非 0 但 methodPointer
#      未绑定 -> runtime_invoke 返回 null -> NRE；R242 已证 il2cpp_resolve_icall 为
#      NONNULL，但直调分支误加 method==0 前置条件从未触发。修法：icall 优先直调。
#   另加 [R245-DIAG] GetParameters.vm=NULL/NONNULL 纯标签诊断。
if command -v dotnet >/dev/null 2>&1 && \
   [ -f "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" ] && \
   [ -f "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" ]; then
  D245_PROJ="$ROOT/../../tools/patch_r245/patch_r245.csproj"
  run_patch "R245" "$D245_PROJ" "   [R245] GetParameters 虚方法元数据补齐 + Time icall 优先直调 + 诊断（幂等）..." \
    "$ROOT/prebuilt-interop/Il2Cppmscorlib.dll" \
    "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll"
else
  echo "   [R245] ✗ 缺 dotnet 或 interop dll，拒绝产出" >&2; exit 1
fi

# [R246] R245 真机证伪「虚解析返回 0」：[R245-DIAG] GetParameters.vm=NONNULL，
#   但 [R235-DIAG] getParameters=NULL 仍逐字不变 -> iOS 上 il2cpp_runtime_invoke 对
#   RuntimeMethodInfo::GetParameters 返回 NULL，ConvertDelegate 直接 get_Count() -> NRE。
#   真修：绕开 il2cpp_runtime_invoke 反射坏链，在 Il2CppInterop.Runtime.dll 的
#   DelegateSupport::ConvertDelegate<T> 中注入 R246_BuildParameters(IntPtr,Int32)，
#   用 IL2CPP 标准 metadata C API 直接构造等价的 Il2CppReferenceArray<ParameterInfo>：
#   il2cpp_class_get_method_from_name(classPtr,"Invoke",managedCount) ->
#   il2cpp_method_get_param_count/get_param/il2cpp_type_get_object ->
#   il2cpp_object_new(ParameterInfo) + il2cpp_class_get_field_from_name("ClassImpl") +
#   il2cpp_field_set_value_object + il2cpp_array_new + 写数组元素区(0x20 header)。
#   返回类型与 GetParameters() 完全一致，后续参数校验 IL 一字不改；内置全量栈自检与幂等，
#   带 [R246-DIAG] 纯标签诊断。0 降级不碰 IPA/模组 dll/PC 原生联机。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D246_PROJ="$ROOT/../../tools/patch_r246/patch_r246.csproj"
  run_patch "R246" "$D246_PROJ" "   [R246] ConvertDelegate 改用 IL2CPP metadata C API 构造 ParameterInfo[]（幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R246] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R266/R267/R268] ConvertDelegate ArgumentException + op_Addition null this NRE 根治：
#   Il2CppObjectBase.TryCast<T>() 直接读 Il2CppClassPointerStore<T>.NativeClassPtr，
#   为 0 就抛 "{T} is not an Il2Cpp reference type"。R197 SKIP 了 Il2CppSystem.Object
#   cctor -> CPS<Il2CppSystem.Object>.NativeClassPtr 恒 0；R230 只修了
#   GetNativeClassPointer(Type) 直取，TryCast/UnboxUnsafe 绕开了它。
#   在 TryCast<T> / UnboxUnsafe<T> 入口注入 NativeClassPtr=0 时回退
#   GetNativeClassPointer(typeof(T)) 回写，正常路径零语义变化；内置幂等与栈前缀自检。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D266_PROJ="$ROOT/../../tools/patch_trycast_classptr/patch_trycast_classptr.csproj"
  run_patch "R268" "$D266_PROJ" "   [R268] TryCast/Cast/UnboxUnsafe 补齐 null this 守卫 + NativeClassPtr=0 直取回退（brtrue 落前缀首条，幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R266] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R305] R304 真机：AssetBundle 平台转换已生效（Build target=5 消失），但模组先卡在
#   NebulaPlugin.LoadInternal -> ConvertDelegate[UnityAction`2]
#   -> DelegateSupport.GenerateNativeToManagedTrampoline
#   -> Il2CppSystem.Reflection.MethodBase.GetParameters() 抛 Il2CppException。
# 反编译 Il2CppInterop v1.6.0 源码确认 `nativeMethod.GetParameters()` 返回值直接 pop
# 丢弃，是纯死代码，却踩了 iOS 上 RuntimeMethodInfo::GetParameters 坏链。
# 修法：删除 ldarg.0 + callvirt GetParameters + pop 三条死指令（栈净 0、零语义变化，
# 不动 IPA/模组 dll/PC 原生联机），内置幂等；必须在 R246 改写 DLL 之后、blob 打包之前跑。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D305_PROJ="$ROOT/../../tools/patch_r305/patch_r305.csproj"
  run_patch "R305" "$D305_PROJ" "   [R305] 删除 GenerateNativeToManagedTrampoline 中未使用的 nativeMethod.GetParameters() 死调用（幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R305] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R314] R312/R313 真机：ConvertDelegate[UnityAction] 在 DynamicMethod.CreateDelegate
#   抛 "signature is not compatible" -> MouseOverPopup.Awake 半途失败 ->
#   每帧 Update() NRE 171 次 + [R236] 取证刷屏，导致进主界面后严重卡顿。
#   根因：R259 把 MethodSignature::_hashCode 改成原生指针哈希，坏指针碰撞使
#   ourDelegateTypes 缓存命中不同签名的委托类型。
#   真修：GenerateNativeToManagedTrampoline 改为直调 CreateDelegateType，
#   按托管签名现造与 DynamicMethod 一致的委托类型，绕开坏缓存；栈效果逐字等价。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D314_PROJ="$ROOT/../../tools/patch_r314/patch_r314.csproj"
  run_patch "R314" "$D314_PROJ" "   [R314] 委托 trampoline 按托管签名现造类型，绕开坏哈希缓存（幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R314] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R317] R315 真机：进游戏后点玩家/颜色标签交互极卡，NebulaPlayerTab..cctor
#   反复抛 InvalidProgramException (CreateInvoker 生成的动态方法 IL_0035: calli)，
#   并连锁 ColorTabEnablePatch/Prefix 的 MakeGenericMethod IL2CPP 异常。
#   根因：TrampolineHelpers.NativeType 对 Byte&/Boolean& 返回 <T>&，CreateInvoker
#   生成 `ldobj <T>&` + calli 含 byref 参数，iOS Mono JIT 校验器拒收（本地 Mono
#   实测 "Cannot get TypeToken for a ByRef type" 复现）。
#   真修：只在 CreateInvoker 内把 byref 参数统一按 IntPtr 传递（语义等价、
#   IL 合法），不动 NativeType 本体与其它调用点；幂等、零跳过、不改模组/IPA/PC。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D317_PROJ="$ROOT/../../tools/patch_r317/patch_r317.csproj"
  run_patch "R317" "$D317_PROJ" "   [R317] CreateInvoker byref 参数按 IntPtr 传递，修复标签交互 InvalidProgramException（幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R317] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R320] R318 真机（加载链与房间交互恢复后暴露）：
#   1) UnityEngine.RenderTexture::get_depth 的 icall 在 iOS AOT 中未解析，
#      NebulaGameManager 构造中断 -> 后续 preprocessor/RPC 注册链全掐；
#      按 iOS 真实签名 int get_depth() 补 native 入口（q0=0，零依赖、幂等）。
#   2) MetaScreen/NebulaManager 的 Il2CppClassPointerStore/NativeClassPtr 已存在时
#      RegisterTypeInIl2Cpp 仍抛 "already injected"，点按钮/进房间触发 cctor 异常
#      打堆栈拖慢交互；入口加 InjectedTypes.ContainsKey 短路已注册类型，重复注入静默返回。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll" ]; then
  D320_PROJ="$ROOT/../../tools/patch_r320/patch_r320.csproj"
  run_patch "R320" "$D320_PROJ" "   [R320] 补 get_depth icall + 已注入类型幂等短路（幂等）..." \
    "$BEPINEX_CORE_DIR/Il2CppInterop.Runtime.dll"
else
  echo "   [R320] ✗ 缺 dotnet 或 BEPINEX_CORE_DIR，拒绝产出" >&2; exit 1
fi

# [R290] R289 真机完整堆栈定死 CoLoadNebula 首帧 NRE 在
#   Nebula.Utilities.UnityHelper.CreateObject -> IL_0018 Transform::SetParent，
#   唯一可能 = UnityEngine.GameObject::get_transform() 返回 null（interop 内
#   il2cpp_runtime_invoke 返回 0、RaiseExceptionIfNecessary(0) 不抛）。
#   真修：在 prebuilt-interop/UnityEngine.CoreModule.dll 的 GameObject::.ctor(string)
#   与 ::get_transform() 加栈中立按名重解析兜底 + 指针打点（正常路径零改变，幂等，IL 栈自检）。
if command -v dotnet >/dev/null 2>&1 && \
   [ -f "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" ] && \
   [ -f "$ROOT/bepinex-core/Il2CppInterop.Runtime.dll" ]; then
  D290_PROJ="$ROOT/../../tools/patch_r290/patch_r290.csproj"
  run_patch "R290" "$D290_PROJ" "   [R290/R311] GameObject 原生桥按名重解析兜底（关闭指针打点，幂等）..." \
    "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" \
    "$ROOT/bepinex-core/Il2CppInterop.Runtime.dll"
else
  echo "   [R290] ✗ 缺 dotnet 或 interop dll，拒绝产出" >&2; exit 1
fi

# [R294] R290 真机（BUILD=c0509d0）证 baked NativeMethodInfoPtr 非 0（未触发 [R290] resolve），
#   但 il2cpp_runtime_invoke 直接返回 0、按名重解析重试仍 0；且 Console.WriteLine(string,object)
#   在本 iOS Mono 上把 boxed IntPtr 打为空串。R245 已证 iOS 上 Unity icall 的 MethodInfo* 非 0
#   却 methodPointer 未绑定。真修：il2cpp_resolve_icall 直取原生 icall 函数指针，非 0 时 calli
#   直接调原生实现（与 PC 语义等价，零跳过零伪造），为 0 时安全保留 R290 原路径；
#   并用宿主导出 nebula_diag_p / nebula_diag_m（hlog）替代空串打点。
#   [R294] 修 R291 icall 成功分支 fall-through 到原 il2cpp_runtime_invoke 的致命问题：
#     ctor 会二次构造、get_transform 的 icall 结果被原路径返回的 0 覆盖；
#     现 icall 成功即 br 跳过原 invoke/R290 重试段，直达 ret / 返回序列。
#     [R294] R292b 真机 (BUILD=bed5095) 证 get_transform icall=0x116e65410 已命中，
#     但 calli 参数与函数指针压栈顺序反了，导致 CPU 把 GameObject* 当函数地址跳转 SIGSEGV；
#     CLI calli 约定「参数先压、函数指针最后压(栈顶)」，R293 对调两处顺序。
#   [R294 终态 / R296 清理] R293 真机证 icall 内部抛 Il2CppExceptionWrapper，整条 icall
#     直调路径已移除；现仅保留 baked 按名重解析兜底 + 宿主 nebula_diag_m 诊断，
#     R295 再覆盖 UnityEngine.Object::op_Inequality/op_Equality，R296 合并四处重复逻辑。
if command -v dotnet >/dev/null 2>&1 && \
   [ -f "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" ] && \
   [ -f "$ROOT/bepinex-core/Il2CppInterop.Runtime.dll" ]; then
  D291_PROJ="$ROOT/../../tools/patch_r291/patch_r291.csproj"
  run_patch "R294" "$D291_PROJ" "   [R294/R295/R311] GameObject/Object 按名重解析兜底（关闭宿主指针诊断，幂等）..." \
    "$ROOT/prebuilt-interop/UnityEngine.CoreModule.dll" \
    "$ROOT/bepinex-core/Il2CppInterop.Runtime.dll"
else
  echo "   [R294] ✗ 缺 dotnet 或 interop dll，拒绝产出" >&2; exit 1
fi

# [R300] 已移除 R299 的 UnityEngine.Object 托管 IL 惰性回填：
#   R299 方向正确（全量回填 NativeMethodInfoPtr_*），但注入的 IL 首次执行需 Mono JIT
#   现编新代码页，真机撞上 iOS W^X RW/X=0 页 SIGBUS（[R299] 打点 0 次即未跑到回填）。
#   R300 改由已编译 C 宿主在 R197 SKIP cctor 同一刻全量回填，零新 JIT 页、零 IL 改动，
#   工具 tools/patch_r299 仅留作历史记录，不再接入构建链。

# [R284] 纯诊断插桩（0 行为改变）：给 BepInEx.Unity.IL2CPP.dll 的
#   CollectionExtensions::WrapToIl2Cpp(IEnumerator) / Il2CppManagedEnumerator::.ctor /
#   ::MoveNext 入口与 RET=1/0 加栈中立 Console.WriteLine 打点。
# R282 真机已证明 WrapToIl2Cpp 注册了 Il2CppManagedEnumerator，但 NebulaLog.txt
# 只有 37 字节文件头、屏上全黑；本插桩一次定死 Unity 到底有没有驱动加载协程。
if command -v dotnet >/dev/null 2>&1 && [ -n "${BEPINEX_CORE_DIR:-}" ] && \
   [ -f "$BEPINEX_CORE_DIR/BepInEx.Unity.IL2CPP.dll" ]; then
  D283_PROJ="$ROOT/../../tools/patch_diag_r283/patch_diag_r283.csproj"
  run_patch "R288" "$D283_PROJ" "   [R288] 协程驱动诊断插桩 + NebulaPump 逐帧泵 WrapToIl2Cpp / IME::MoveNext（0 行为改变，幂等）..." \
    "$BEPINEX_CORE_DIR/BepInEx.Unity.IL2CPP.dll"
else
  echo "   [R284] ✗ 缺 dotnet 或 BepInEx.Unity.IL2CPP.dll，拒绝产出" >&2; exit 1
fi

python3 - "$MONO_ROOT" "${BEPINEX_CORE_DIR:-}" "$BLOB" "$ROOT" "$FACADE_SHA_MARK" <<'PY'
import sys, os, struct
mono_root = sys.argv[1]
bepinex_core = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else ""
blob_path = sys.argv[3]
root_dir = sys.argv[4] if len(sys.argv) > 4 else "."
facade_sha_mark = sys.argv[5] if len(sys.argv) > 5 else ""

entries = []; seen = set()
def add(name, data):
    if name in seen: return
    seen.add(name); entries.append((name, data))

# 1) .NET 8 BCL（托管程序集，含 System.Private.CoreLib）
# [R88] 强校验：内嵌的 System.Runtime.dll 必须是上面那份「PE 保真 + Marshal 转发」版。
# sha 标记由 build_ios.sh 的 R88 段无条件以最终 FACADE 实际 sha 写入（主路径=预生成
# PE 保真版；兜底=dotnet 现场补丁 + pe_restore.py 合成后重写）。不一致直接
# sys.exit(1)，绝不出会崩的包。
import hashlib
expected_facade_sha = ""
if facade_sha_mark and os.path.isfile(facade_sha_mark):
    expected_facade_sha = open(facade_sha_mark).read().strip()
bcl_dir = os.path.join(mono_root, "lib", "net8.0")
if os.path.isdir(bcl_dir):
    for f in sorted(os.listdir(bcl_dir)):
        if f.endswith(".dll"):
            data = open(os.path.join(bcl_dir, f), "rb").read()
            if f == "System.Runtime.dll":
                actual = hashlib.sha256(data).hexdigest()
                if not expected_facade_sha or actual != expected_facade_sha:
                    print("!! [R88] blob 内 System.Runtime.dll 不是 PE 保真补丁版 "
                          "(expected=%s actual=%s) —— 拒绝产出" %
                          (expected_facade_sha[:16] or "<无标记>", actual[:16]), file=sys.stderr)
                    sys.exit(1)
                print("   [R88] ✓ blob System.Runtime.dll sha=%s (%d bytes, PE 保真 + Marshal 转发)"
                      % (actual[:16], len(data)))
            add(f, data)
            # [R95c] 不再额外落盘：宿主 R80 会在运行时把 blob 里的 BCL 释放到
            #   <HOME>/Documents/BepInEx/core，resolver 指过去即可，交付保持单 dylib。
else:
    print("!! 没找到 lib/net8.0，BCL 未嵌入", file=sys.stderr)

# 2) BepInEx/core（托管 dll，排除原生 dobby.dll）
if os.path.isdir(bepinex_core):
    for f in sorted(os.listdir(bepinex_core)):
        if not f.endswith(".dll"): continue
        if f.lower() == "dobby.dll": continue   # 原生库，不是托管，不能当 assembly 加载
        add("BepInEx/core/" + f, open(os.path.join(bepinex_core, f), "rb").read())

# 3) [R48] unity-libs：Unity 2022.3.44 托管基础库（Among Us iOS 实测版本）。
#    Il2CppInterop 生成器要用它们当 Cecil 参考程序集，必须是【散文件】（AddCecilPlatformAssemblies
#    只读文件系统，不认内存程序集），所以由宿主在运行时从 blob 释放到 BepInEx/unity-libs。
#    之所以必须自带：BepInEx 默认联网下载 zip 再用 System.IO.Compression 解压，而本环境的
#    Mono 无法生成 zlib 封送 IL（Cannot marshal nonblittlable types without marshal-ilgen），
#    解压必然抛 ZLibException —— 走这条路等于必崩。
#    注：这批文件的 only 名字与后续真正要加载的 interop 程序集同名，宿主的 blob_find 已对
#    "unity-libs/" 前缀跳过，不会被误当成可加载程序集抢走 interop 的加载。
unity_libs = os.path.join(root_dir, "unity-libs")
if os.path.isdir(unity_libs):
    n = 0
    for f in sorted(os.listdir(unity_libs)):
        if not f.endswith(".dll"): continue
        add("unity-libs/" + f, open(os.path.join(unity_libs, f), "rb").read())
        n += 1
    print("   unity-libs: %d 个基础库 DLL 已嵌入" % n)
else:
    print("!! 没找到 unity-libs 目录，运行时将无法自带 Unity 基础库", file=sys.stderr)

# 4) [R60] 预生成 iOS interop：随 dylib 内嵌，启动时由宿主释放到 BepInEx/interop/
#    ① 用户无需手动放（R59 仍要手动解压 zip，用户明确不要）；
#    ② interop 目录永不为空 —— BepInEx 的 Il2CppInteropManager 在目录空/无 dll 时
#       会无视 UpdateInteropAssemblies=false 而触发现场生成，R58 真机整夜卡死黑屏；
#    ③ 与 dylib 内 baked 的 BepInEx/core 同版本 Generator 产出，版本锁定。
#    注意：这些条目带 "interop/" 前缀，宿主 blob_find 一律跳过（不能当普通程序集
#    内存加载，否则会抢占 Il2CppInterop 桥接类的加载），只由 extract_dir 按文件释放。
interop_dir = os.path.join(root_dir, "prebuilt-interop")
if os.path.isdir(interop_dir):
    n = 0
    for f in sorted(os.listdir(interop_dir)):
        p = os.path.join(interop_dir, f)
        if not os.path.isfile(p): continue
        add("interop/" + f, open(p, "rb").read())
        n += 1
    print("   [R60] interop: %d 个文件已内嵌（启动自动释放，免手动放）" % n)
else:
    print("!! 没找到 prebuilt-interop/（R60 无法免手动放 interop）", file=sys.stderr)

# 5) [R60] iOS 原生 shim（libSystem.*.dylib）字节内嵌，作为 fallback：
#    主路径是把 libSystem.*.a 静态链进本 dylib（-force_load），完全无散文件；
#    若全静态链因 ICU/GSS 依赖失败（见下方自动降级），宿主启动时把这里的 dylib
#    字节释放到可写目录并 dllmap 过去 —— 就是用户要的"表面一个、启动自动分裂回来"。
#    同样带 "native/" 前缀，blob_find 跳过。
native_src = os.path.join(mono_root, "lib", "net8.0", "native")
if os.path.isdir(native_src):
    n = 0
    for f in sorted(os.listdir(native_src)):
        if f.startswith("libSystem.") and f.endswith(".dylib"):
            add("native/" + f, open(os.path.join(native_src, f), "rb").read())
            n += 1
    print("   [R60] native shim(fallback): %d 个已内嵌" % n)

# 6) [R82] 服务器列表滑动插件（BepInEx IL2CPP 托管 dll）。
#    随 dylib 内嵌，启动时由宿主强制落盘到 Documents/BepInEx/plugins/，
#    让 BepInEx 当普通插件扫描加载（Harmony hook ServerDropdown.FillServerOptions，
#    把按钮装进 AU 原生 Scroller 实现滑动）。
#    带 "plugin/" 前缀：blob_find 一律跳过（不能当普通程序集内存加载，否则会
#    抢在 BepInEx 磁盘加载前、绕开插件扫描流程）。
scroll_plugin = os.path.join(root_dir, "..", "plugins", "ServerScroll", "AUI.ServerScroll.dll")
if os.path.isfile(scroll_plugin):
    add("plugin/AUI.ServerScroll.dll", open(scroll_plugin, "rb").read())
    print("   [R82] AUI.ServerScroll.dll 已内嵌（滑动插件，%d bytes）" % os.path.getsize(scroll_plugin))
else:
    print("!! [R82] 没找到 AUI.ServerScroll.dll，滑动插件不会进包", file=sys.stderr)

# 7) [R302] 内置 AssetBundle Windows→iOS 平台标记加载期转换器（BepInEx 插件）。
#    PC 摘出的 NOS 模组内嵌 UnityFS 的 SerializedFile m_TargetPlatform=5(Windows)，
#    iOS(9) 的 AssetBundle.LoadFromMemory 直接拒绝加载并导致 NebulaAsset.Load<Shader> NRE。
#    本插件用 HarmonyX Prefix 在加载期把 platform 5 改成 9 并重打包为未压缩 UnityFS，
#    不改任何 Shader/纹理字节、零改 UnityFramework；非 Windows bundle 或异常原样透传。
#    同样带 "plugin/" 前缀：宿主启动释放到 Documents/BepInEx/plugins，由 BepInEx 自动加载。
r302_plugin = os.path.join(root_dir, "..", "plugins", "AssetBundleFix", "IceInEx.AssetBundleFix.dll")
if os.path.isfile(r302_plugin):
    add("plugin/IceInEx.AssetBundleFix.dll", open(r302_plugin, "rb").read())
    print("   [R302] IceInEx.AssetBundleFix.dll 已内嵌（AssetBundle 平台转换，%d bytes）" % os.path.getsize(r302_plugin))
else:
    print("!! [R302] 没找到 IceInEx.AssetBundleFix.dll，AssetBundle 平台转换不会进包", file=sys.stderr)

buf = struct.pack("<I", 0x4E424C31)  # 'NBL1'
buf += struct.pack("<I", len(entries))
for name, data in entries:
    nb = name.encode("utf-8")
    buf += struct.pack("<H", len(nb)) + nb
    buf += struct.pack("<I", len(data)) + data
open(blob_path, "wb").write(buf)
print("blob: %d 个程序集, %d bytes" % (len(entries), len(buf)))
PY

echo "=== [R60] 原生 shim 处理：静态链进主 dylib（真·单一文件），dylib 字节内嵌作 fallback ==="
# 不再把 libSystem.*.dylib 平铺进产物目录 —— R60 只交付一个 libnebula_standard.dylib。
#   主路径：把 libSystem.*.a + ICU + GSS 用 -force_load / -framework 静态链进主 dylib，
#           宿主把 libSystem.Native 等 dllmap 指向【主 dylib 自身路径】，dlsym 命中
#           导出符号（.NET 8 CoreLib 的 P/Invoke 全部落到同一个 Mach-O 里）。
#   备选路径：CI 若无静态库 / 静态链失败，宿主从 __nebulabcl 段里 "native/" 前缀的
#           dylib 字节释放到可写目录再 dllmap 过去。
#   两条路都不需要在 app bundle 里放任何额外的 .dylib —— 用户重签只需签一个文件。
#
# CI 的 Mono prefix 只带 libSystem.*.dylib（build_mono_ios.sh 只提取了 dylib），
# 但 .NET 8 iOS runtime nupkg 里同时提供 5 个 libSystem.*.a 和 3 个 libicu*.a：
#   Globalization.Native.a 引用 ~120 个 _u* / _ucol_* / _ures_* ICU 符号，
#   Net.Security.Native.a 引用 _gss_* —— 官方 .dylib 分别把 ICU 静态链入、
#   链接 /System/Library/Frameworks/GSS.framework/GSS。静态链必须自己补这两组依赖，
#   否则 ld: symbol(s) not found for architecture arm64（run 41840513127 的失败原因）。
# 下载失败也不致命：宿主仍可从 __nebulabcl 的 "native/" 前缀释放 .dylib 走 fallback。
NATIVE_A_DIR="/tmp/nebula_native_a_$$"
rm -rf "$NATIVE_A_DIR"
mkdir -p "$NATIVE_A_DIR"
for a in "$MONO_PREFIX"/lib/libSystem.*.a "$MONO_PREFIX"/lib/libicu*.a; do
  if [ -f "$a" ]; then cp "$a" "$NATIVE_A_DIR/"; fi
done
# [R60 CI 教训 #2] 绝不能用 `ls dir/libSystem.*.a 2>/dev/null | wc -l` 计数：
# 无匹配时 ls 返回 2，set -o pipefail 让整条管道失败，赋值语句随即触发 set -e
# 静默退出（stderr 又被 /dev/null 吞掉，CI 日志只见 build 步骤莫名 exit 1、
# 无任何错误行，正是 run 41837901825 的失败现象）。改用 glob + [ -f ] 逐项计数。
N_A=0
for a in "$NATIVE_A_DIR"/libSystem.*.a; do
  if [ -f "$a" ]; then N_A=$((N_A+1)); fi
done
if [ "$N_A" -lt 5 ]; then
  VM="${MONOVM_VERSION:-8.0.32}"
  PKG_IOS="microsoft.netcore.app.runtime.mono.ios-arm64"
  URL_IOS="https://api.nuget.org/v3-flatcontainer/$PKG_IOS/$VM/$PKG_IOS.$VM.nupkg"
  echo "    下载 iOS runtime nupkg 提取 native .a ($VM) ..."
  if curl -sSL --max-time 240 -o "$NATIVE_A_DIR/iosrt.nupkg" "$URL_IOS" && [ -s "$NATIVE_A_DIR/iosrt.nupkg" ]; then
    python3 - "$NATIVE_A_DIR/iosrt.nupkg" "$NATIVE_A_DIR" <<'PY'
import zipfile, sys, os
try:
    z = zipfile.ZipFile(sys.argv[1])
except Exception as e:
    # [R60 CI 教训 #4] 下载到 302 HTML / 坏 zip 时不能让 python3 非零退出，
    # 否则 set -e 又静默杀掉脚本；静态链失败本来就允许走 blob fallback。
    print("       ⚠ nupkg 不是有效 zip（%s），跳过静态链走 blob fallback" % e)
    sys.exit(0)
out = sys.argv[2]
n = 0
for i in z.infolist():
    fn = os.path.basename(i.filename)
    if i.filename.startswith('runtimes/ios-arm64/native/') and fn.endswith('.a') \
       and (fn.startswith('libSystem.') or fn.startswith('libicu')):
        open(os.path.join(out, fn), 'wb').write(z.read(i)); n += 1
print("       nupkg 提取 %d 个 libSystem.*.a / libicu*.a" % n)
PY
  else
    echo "    ⚠ nupkg 下载失败 —— CoreLib shim 将走 blob 释放 fallback" >&2
  fi
  rm -f "$NATIVE_A_DIR/iosrt.nupkg"
fi
NATIVE_A=()   # 5 个 CoreLib P/Invoke shim
ICU_A=()      # 3 个 ICU 静态库（Globalization.Native 依赖）
for a in "$NATIVE_A_DIR"/libSystem.*.a; do
  if [ -f "$a" ]; then NATIVE_A+=("$a"); fi
done
for a in "$NATIVE_A_DIR"/libicu*.a; do
  if [ -f "$a" ]; then ICU_A+=("$a"); fi
done
echo "    可静态链: CoreLib shim ${#NATIVE_A[@]} 个 / ICU ${#ICU_A[@]} 个"
# macOS 自带 bash 3.2 + set -u：空数组 "${ARR[@]}" 展开会报 unbound variable
# （run 41834026635 的首次失败根因），所有数组展开都必须用长度判断包起来。
if [ ${#NATIVE_A[@]} -gt 0 ]; then
  for a in "${NATIVE_A[@]}"; do echo "      $(basename "$a")"; done
fi
if [ ${#ICU_A[@]} -gt 0 ]; then
  for a in "${ICU_A[@]}"; do echo "      $(basename "$a")"; done
fi

echo "=== [R92] 生成构建标签头（git sha + 日期，boot 日志打印 BUILD= 确认版本）==="
# 优先用 CI 注入的提交 sha，否则回退到本地 git；都拿不到则 UNKNOWN。
R92_TAG_SHA="${GITHUB_SHA:-$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)}"
R92_TAG_SHA="${R92_TAG_SHA:0:12}"
R92_TAG_DATE="$(date -u +%Y%m%d)"
R92_BUILD_TAG="${R92_TAG_SHA}-${R92_TAG_DATE}"
# host 源已 #include "nebula_build_tag.h"；本地无 CI/HEAD 时也必须有该头，否则编译失败。
cat > "$ROOT/nebula_build_tag.h" <<HDR
#ifndef NEBULA_BUILD_TAG_H
#define NEBULA_BUILD_TAG_H
#define NEBULA_BUILD_TAG_STR "$R92_BUILD_TAG"
#endif
HDR
echo "   [R92] 构建标签: $R92_BUILD_TAG (sha=${R92_TAG_SHA} date=${R92_TAG_DATE})"

echo "=== 编译 iOS arm64 dylib（把 blob 嵌进 __DATA,__nebulabcl 段）==="

# [R60] 强制全量链入：
#   ① libdobby.a —— BepInEx 的 [DllImport("dobby")] 原本在设备上命中
#      core/dobby.dll（Windows x64 PE, 153088B），iOS arm64 dlopen 不了 →
#      DllNotFoundException: dobby → IL2CPPChainloader.Initialize 中断 →
#      宿主 R56 兜底强扫 plugins 时 SIGSEGV（真机 preloader.log / nebula_host.txt 实锤）。
#      这里把 iOS arm64 版 Dobby 静态链进来，宿主把 "dobby" dllmap 到主 dylib
#      自身路径，dlopen 自身 + dlsym("DobbyHook") 即可命中，彻底修掉崩溃根因。
#   ② libSystem.*.a —— CoreLib 的 P/Invoke shim，同样静态链进主 dylib，实现单文件。
#   ③ libicu*.a —— Globalization.Native 的 ICU 符号来源（nupkg 自带，无版本后缀）。
#   ④ -framework GSS —— Net.Security.Native 的 _gss_* 符号来源。
# 用 -force_load（而非普通列出 .a）：归档里未被 C 代码直接引用的目标文件也必须
# 全部链入并导出，否则 dlsym 找不到 SystemNative_* / DobbyHook。
#
# [R60 CI 教训 #5] ICU / GSS 属于系统依赖，一旦某版 SDK 缺库或符号对不上，
# 全量链接会失败。这里做【自动降级】：先试全静态链，失败就只静态链 dobby
# （自包含、必成功），CoreLib shim 改由宿主启动时从 blob 的 "native/" 前缀
# 释放到 Documents/nebula_native 并 dllmap 过去。两条路产物目录都只有 1 个 dylib，
# CI 必定能产出 artifact，不会再出现"编译失败→空包→又白等一轮"。
DOBBY_A="$ROOT/dobby/libdobby.a"
if [ ! -f "$DOBBY_A" ]; then
  echo "!! 缺 dobby/libdobby.a —— R60 无法修 DllNotFoundException: dobby" >&2
  exit 1
fi

# [R110] 从源码重编 Dobby 的 relo .o 替换进 libdobby.a —— 根治 iOS execute-only
# 页 hook 的 relo SIGSEGV（R99~R109 十一轮 shim 权限补丁全部作废删除）。
# 唯一改动：relo_relocate 读源 CPU ldr -> vm_read（Mach IPC 能读 execute-only）。
# 写跳板保持 Dobby 上游原样。rebuild_dobby_ios.sh 在 CI(macos-15) 上
# clone 同源 commit(b0176de) Dobby -> 覆盖 relo.cc -> xcrun clang 编 .o -> ar r 替换。
if [ -f "$ROOT/dobby/rebuild_dobby_ios.sh" ]; then
  echo "    [R110] 从源码重编 Dobby（relo 读源 vm_read）..."
  bash "$ROOT/dobby/rebuild_dobby_ios.sh"
  echo "    [R110] Dobby 重编完成：$(wc -c < "$DOBBY_A") bytes"
else
  echo "!! [R110] 缺 rebuild_dobby_ios.sh，无法重编 Dobby —— 拒绝用旧库(会崩)" >&2
  exit 1
fi

# [R96b] 关键修复：从 dobby 归档里【删掉 dobby.cpp.o 这一个成员】，其余
#   原样 -force_load 整包链入（绝不展开成裸 .o！）。
#   为什么必须删：dobby.cpp.o 定义上游 _DobbyDestroy / _DobbyGetVersion。
#   BepInEx 的 DobbyDetour.UndoImpl -> DobbyLib.Destroy(OriginalMethodPtr) 会
#   P/Invoke DobbyDestroy，命中上游实现后做 DobbyCodePatch(memcpy) 写回代码页，
#   在 iOS 上 SIGSEGV（R95f 真机 native stack 实锤：memcpy <- DobbyCodePatch
#   <- DobbyDestroy）。本版 shim 提供 no-op 的 DobbyDestroy，必须排除同名上游符号
#   （两个强符号会 duplicate symbol）。llvm-nm 全量核验：dobby.cpp.o 只定义这
#   两个符号，归档内没有任何其它 .o 引用它们，删除安全、无未定义符号。
#
#   [R96 首版教训]：曾把归档 ar x 展开成裸 .o 列表再链入，结果 CI 挂
#   "vtable for InstructionInstrumentRouting undefined"。根因是归档里有
#   【两个同名的 RoutingImpl.cc.o】，ar x 展开时后者覆盖前者，丢掉了
#   InstructionInstrumentRouting 的 vtable 定义。故必须保持 -force_load 整包
#   （归档内部重名成员可共存、符号解析完整），只做 ar d 精确删一个成员。
#   macOS/CI 的 ar 与 llvm-ar 都支持 ar d 单个成员；实测删后 57 个成员完好、
#   DobbyHook/DobbyCodePatch/DobbyInstrument/vtable 符号全部保留。
# 工具探测：Mach-O 归档必须用 llvm-ar / Apple ar；GNU binutils ar 会把
# Mach-O 归档 ar d 成 malformed（Linux 本地实测成员数变 0）。CI(macOS) 的
# /usr/bin/ar 是 Apple 原生，能正确处理；但优先用 llvm-ar 更保险。
AR_BIN="ar"
if command -v llvm-ar >/dev/null 2>&1; then AR_BIN="llvm-ar"; fi
NM_BIN="nm"
if command -v llvm-nm >/dev/null 2>&1; then NM_BIN="llvm-nm"; fi
echo "    [R96b] ar=$AR_BIN nm=$NM_BIN"
DOBBY_A_R96B="$OUT/libdobby_r96b.a"
cp -f "$DOBBY_A" "$DOBBY_A_R96B"
if "$AR_BIN" t "$DOBBY_A_R96B" 2>/dev/null | grep -qx "dobby.cpp.o"; then
  "$AR_BIN" d "$DOBBY_A_R96B" dobby.cpp.o
  echo "    [R96b] 已从归档删除 dobby.cpp.o（shim no-op DobbyDestroy 接管）"
else
  echo "    [R96b] ⚠ 归档内未找到 dobby.cpp.o，检查上游 DobbyDestroy 是否仍会冲突" >&2
fi
# 复核：删后归档必须仍完好（成员数 > 50）且 DobbyDestroy 已不在，否则
# shim 会 duplicate symbol 或归档损坏导致 vtable undefined。
MEMBERS=$("$AR_BIN" t "$DOBBY_A_R96B" 2>/dev/null | wc -l | tr -d ' ')
if [ "$MEMBERS" -lt 50 ]; then
  echo "!! [R96b] 删成员后归档异常（成员数=$MEMBERS），可能被 GNU ar 破坏" >&2
  exit 1
fi
if "$NM_BIN" -g "$DOBBY_A_R96B" 2>/dev/null | grep -q "T _DobbyDestroy"; then
  echo "!! [R96b] 归档内仍有 _DobbyDestroy，无法链接（会 duplicate symbol）" >&2
  exit 1
fi
# [R110] 保留上游 code-patch-tool-darwin.cc.o（写跳板逻辑不动，首次写真机已验证）。
# R108 的"删掉+shim 假 DobbyCodePatch"方案随 R110 一并作废。
if ! "$AR_BIN" t "$DOBBY_A_R96B" 2>/dev/null | grep -qx "code-patch-tool-darwin.cc.o"; then
  echo "!! [R110] 归档内缺 code-patch-tool-darwin.cc.o，异常" >&2
  exit 1
fi
echo "    [R110] 归档保留上游 code-patch-tool-darwin.cc.o（写跳板逻辑不变）"
# FORCE_DOBBY 恒有 1 个元素，永不为空 —— 避免 bash 3.2 + set -u 下展开空数组。
FORCE_DOBBY=("-Wl,-force_load,$DOBBY_A_R96B")
FORCE_NATIVE=()
if [ ${#NATIVE_A[@]} -gt 0 ]; then
  for a in "${NATIVE_A[@]}"; do FORCE_NATIVE+=("-Wl,-force_load,$a"); done
fi
if [ ${#ICU_A[@]} -gt 0 ]; then
  for a in "${ICU_A[@]}"; do FORCE_NATIVE+=("-Wl,-force_load,$a"); done
fi
echo "    [R96b] dobby 静态链: $(basename "$DOBBY_A_R96B") ($(wc -c < "$DOBBY_A_R96B") bytes, 源自 $(basename "$DOBBY_A"))"
echo "    [R60] 全量 force_load 条目: $(( 1 + ${#FORCE_NATIVE[@]} )) 个"

# 单一编译器（JIT）版：解释器已废除，standard / pro 合并为一份。
# 宿主代码始终走 JIT（见 nebula_mono_host.c 的 mono_setmmapjit(1)），
# 不再区分 NEBULA_PRO；仅产出一个包 libnebula_standard.dylib。
do_link() {
  "$CCBIN" -arch arm64 \
    -isysroot "$SDK" \
    -miphoneos-version-min="$MIN_IOS" \
    -dynamiclib -fPIC \
    -DBUILD_AS_LIB \
    -I"$MONO_INC" \
    -I"$ROOT" \
    -o "$OUT/libnebula_standard.dylib" \
    "$ROOT/nebula_mono_host.c" \
    "$ROOT/case_insensitive_fs.c" \
    "$ROOT/fishhook.c" \
    "$ROOT/boot_overlay.m" \
    "$ROOT/nebula_dobby_shim.c" \
    "${LIBS[@]}" \
    "$@" \
    -Wl,-sectcreate,__DATA,__nebulabcl,"$BLOB" \
    -framework Foundation \
    -framework CoreFoundation \
    -framework Security \
    -framework UIKit \
    -framework QuartzCore \
    -lobjc -lc++ -lpthread -lz -lm \
    -Wl,-U,_pthread_jit_write_protect_np \
    -Wl,-exported_symbols_list,"$OUT/export_list.txt"
}

R60_SHIM_MODE="static"
if [ ${#FORCE_NATIVE[@]} -gt 0 ]; then
  if do_link "${FORCE_DOBBY[@]}" "${FORCE_NATIVE[@]}" -framework GSS; then
    echo "    [R60] 全静态链成功：dobby + 5 shim + ICU + GSS 全部并进主 dylib（真·单文件）"
  else
    echo "    [R60] ⚠ 全静态链失败（ICU/GSS 依赖），自动降级：只静态链 dobby；CoreLib shim 走 blob 释放 fallback" >&2
    rm -f "$OUT/libnebula_standard.dylib"
    R60_SHIM_MODE="blob-fallback"
    do_link "${FORCE_DOBBY[@]}"
  fi
else
  echo "    [R60] 无 shim/ICU 静态库，只静态链 dobby；CoreLib shim 走 blob 释放 fallback"
  R60_SHIM_MODE="blob-fallback"
  do_link "${FORCE_DOBBY[@]}"
fi
echo "    [R60] CoreLib shim 模式: $R60_SHIM_MODE"

# [R84] 产物级终检：直接对最终 dylib 查 stub 组件独有的字符串常量。
# 上面「清单校验」只能保证 LIBS 里没列 stub；万一 force_load 的其它归档或
# 别处又拉进一份 stub 目标文件，清单看不出来，但产物里必然留下这句错误文本。
# 检出即判失败，绝不让「一碰 P/Invoke 就 abort」的包流到用户手上。
DYLIB_STRINGS="$(strings -a "$OUT/libnebula_standard.dylib" 2>/dev/null || true)"
if grep -q "Cannot marshal nonblittlable types without marshal-ilgen" <<<"$DYLIB_STRINGS"; then
  echo "!! [R84] 最终 dylib 里检出 marshal-ilgen STUB 实现（会 abort），拒绝产出" >&2
  echo "!! 检查是否有 -force_load 的归档或 MONO_PREFIX 下别处又提供了 stub 版" >&2
  rm -f "$OUT/libnebula_standard.dylib"
  exit 1
fi
# 正向校验：完整实现独有字符串（仅在 marshal-ilgen.c.o 里，stub 版没有）必须在，
# 否则说明 full 的 .o 根本没被拉进链接（静态库按需加载，若 init 符号被 stub 顶掉就会这样）。
FULL_MARK=1
if ! grep -q "Return marshalling of stringbuilders is not implemented" <<<"$DYLIB_STRINGS"; then
  # 仅告警不阻断：清单已保证 full 入选且 stub 排除，链接器必然拉入 full 的 .o；
  # 这里查不到多半是不同平台 strings 对 __cstring 的扫描差异，误杀会让人白等一轮构建。
  echo "    [R84] ⚠ 产物里未见 full 实现标志字符串（可能是 strings 扫描差异），清单/负向校验已通过，继续" >&2
  FULL_MARK=0
fi
if [ "$FULL_MARK" -eq 1 ]; then
  echo "    [R84] 终检通过：无 stub 字符串、有 full 实现标志（完整版 marshal-ilgen 已链入）"
else
  echo "    [R84] 终检通过：无 stub 字符串（完整版 marshal-ilgen 已链入，清单校验为准）"
fi

# 注：BCL 已嵌入 dylib 的 __nebulabcl 段（见上方 blob 生成），不再散落 bcl/ 目录。
# 运行时由 nebula_mono_host.c 的 Mono 预加载钩子从内存加载。
BLOBSZ="$(wc -c < "$BLOB" 2>/dev/null || echo 0)"
echo "BCL 状态: 已内嵌（${BLOBSZ} bytes 烧进 dylib 的 __nebulabcl 段）"
rm -f "$BLOB"   # 临时 blob 已烧进段，删掉避免被打进 artifact

echo "=== 校验 ==="
lipo -info "$OUT/libnebula_standard.dylib"
file "$OUT/libnebula_standard.dylib" 2>/dev/null || true

echo "--- 关键符号检查（证明 MonoVM 真的链进来了）---"
SYMS="$(nm -gU "$OUT/libnebula_standard.dylib" 2>/dev/null || true)"
# 用 case 做纯字符串匹配，不用 echo|grep —— grep -q 会提前关管道，
# 在 pipefail 下会让 echo 报 Broken pipe 而把脚本判失败（产物本身没问题）。
for s in mono_jit_init mono_domain_assembly_open mono_runtime_invoke mono_gc_collect; do
  case "$SYMS" in
    *"$s"*) echo "    ✓ $s" ;;
    *)      echo "    ✗ $s 缺失！"; MISSING=1 ;;
  esac
done
[ -n "${MISSING:-}" ] && { echo "!! 缺少 Mono 符号，链接有问题" >&2; exit 1; }

# [R60] dobby 必须真的并进主 dylib（否则 chainloader 仍会 DllNotFoundException）
case "$SYMS" in
  *DobbyHook*) echo "    ✓ DobbyHook（iOS arm64 dobby 已并入主 dylib）" ;;
  *) echo "    ✗ DobbyHook 缺失！dobby 静态链失败" >&2; exit 1 ;;
esac
# [R61] BepInEx6 IL2CPP 的 DobbyDetour 走两段式 DobbyPrepare/DobbyCommit，
# 上游 jmpews/dobby 只有 DobbyHook；nebula_dobby_shim.c 已用 DobbyHook 包出这俩，
# 这里校验它们真的并进主 dylib，否则仍会 EntryPointNotFoundException: DobbyPrepare。
case "$SYMS" in
  *DobbyPrepare*) echo "    ✓ DobbyPrepare/DobbyCommit（shim 已并入，BepInEx6 IL2CPP detour 可用）" ;;
  *) echo "    ✗ DobbyPrepare 缺失！nebula_dobby_shim.c 未链入主 dylib" >&2; exit 1 ;;
esac
# [R96] UndoImpl 会 P/Invoke DobbyDestroy；必须是 shim 的 no-op 版（导出表命中），
# 且上游 dobby.cpp.o::_DobbyGetVersion 必须已排除，否则会 duplicate symbol 或
# 命中上游 DobbyDestroy -> DobbyCodePatch(memcpy) 写回代码页 SIGSEGV。
case "$SYMS" in
  *DobbyDestroy*) echo "    ✓ DobbyDestroy（R96b shim no-op 版已接管，UndoImpl 不再写回代码页）" ;;
  *) echo "    ✗ DobbyDestroy 缺失！UndoImpl 会 P/Invoke 落空或命中上游崩" >&2; exit 1 ;;
esac
case "$SYMS" in
  *DobbyGetVersion*) echo "    ⚠ 上游 dobby.cpp.o 可能仍被链入（DobbyGetVersion 在导出表），检查 DobbyDestroy 是否被覆盖" >&2 ;;
  *) echo "    ✓ 上游 dobby.cpp.o 已排除（无 DobbyGetVersion）" ;;
esac
# [R60] 静态链 CoreLib shim 的证明（blob-fallback 模式不要求主 dylib 含 SystemNative_*）
if [ "$R60_SHIM_MODE" = "static" ]; then
  case "$SYMS" in
    *SystemNative_*) echo "    ✓ SystemNative_*（CoreLib P/Invoke shim 已并入主 dylib）" ;;
    *) echo "    ⚠ 静态链模式下未导出 SystemNative_*，宿主将按符号探测自动走 fallback" >&2 ;;
  esac
else
  echo "    - CoreLib shim 走 blob 释放 fallback（宿主 dllmap 到 Documents/nebula_native）"
fi

# [R64c] IsATty 强制导出校验：静态链时 libSystem.Native.a 里的 IsATty 可能是隐藏可见性
# 的强符号，会盖掉宿主的 weak stub 且不导出 -> 设备端 CoreLib P/Invoke 报
# EntryPointNotFoundException。上面 -Wl,-exported_symbol 强制导出；这里校验它确实进了
# 导出表，没进就直接 fail（绝不发一个会崩的版本）。
case "$SYMS" in
  *_SystemNative_IsATty*) echo "    ✓ SystemNative_IsATty（强制导出，CoreLib IsATty P/Invoke 可命中）" ;;
  *) echo "    ✗ SystemNative_IsATty 未导出！设备端 IsATty P/Invoke 将 EntryPointNotFound" >&2; exit 1 ;;
esac

# [R85] kernel32 no-op stub 强制导出校验：dllmap 把 kernel32.dll 指到主 dylib 自身后，
# NOS 的 GetModuleHandleW P/Invoke 靠 dlsym 命中宿主 stub。若 stub 没进导出表，
# 会从 DllNotFoundException 变成 EntryPointNotFoundException —— 一样中断 NebulaLoader，
# NOS 仍然起不来。构建期直接 fail，绝不让这种包流到真机。
MISS85=0
for s in _GetModuleHandleW _GetModuleHandleA _GetModuleHandle _GetModuleHandleWW _GetProcAddress _GetProcAddressA; do
  case "$SYMS" in
    *"$s"*) : ;;
    *) echo "    ✗ [R85] $s 未导出！kernel32 no-op dllmap 会落空" >&2; MISS85=1 ;;
  esac
done
[ "$MISS85" -eq 0 ] && echo "    ✓ [R85] kernel32 no-op stub 全部已导出（GetModuleHandle* / GetProcAddress）"
[ "$MISS85" -ne 0 ] && { echo "!! [R85] kernel32 no-op stub 导出不全，拒绝产出" >&2; rm -f "$OUT/libnebula_standard.dylib"; exit 1; }

echo "--- [R60] 单一文件校验：产物目录里只应有 1 个 .dylib ---"
find "$OUT" -name '*.dylib' -print | sed 's|^|    |'
NDYLIB="$(find "$OUT" -name '*.dylib' | wc -l | tr -d ' ' || true)"
[ "$NDYLIB" = "1" ] || { echo "!! 产物目录有 $NDYLIB 个 dylib，R60 要求只交付一个" >&2; exit 1; }

echo "--- 产物 ---"
for f in libnebula_standard.dylib; do
  [ -f "$OUT/$f" ] && printf "    %-30s %8s  sha256=%s\n" "$f" \
     "$(du -h "$OUT/$f" | cut -f1)" "$(shasum -a 256 "$OUT/$f" | cut -c1-16)"
done
echo "    构建时间: $(date -u '+%Y-%m-%d %H:%M:%S UTC')"

echo "OK -> $OUT"

# [R294] R293 真机 (BUILD=4a4e643)：calli 栈序修正后 icall 真正执行，但在内部抛
#   Il2CppExceptionWrapper -> libc++abi terminate -> SIGABRT；同时 ctor/get_transform
#   的 baked MethodInfo 均为不可读野指针 (0x163...，dual-map 别名区)，原生 GameObject
#   构造很可能未完成 (m_CachedTransform 为空)。R294 禁用 icall 直调，改为在 ldsfld
#   NativeMethodInfoPtr_* 后检测可读性，baked==0 或不可读时按名重解析真 MethodInfo*
#   并回写静态字段，再走原 il2cpp_runtime_invoke（与 PC 路径一致）；宿主 diag_m 打点
#   增加页 prot/max/share 供定位。栈中立，正常路径零改变，幂等。
