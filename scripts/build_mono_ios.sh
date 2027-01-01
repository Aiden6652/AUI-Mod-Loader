#!/usr/bin/env bash
# 从源码编译 mono for iOS arm64 —— 替换原「下载预编译包」方案。
#
# 崩溃根因（真机 .ips 栈 + mono 源码核对）：
#   mono_jit_init -> mono_arch_init -> mini_get_breakpoint_trampoline
#     -> mono_arch_create_sdb_trampoline -> mono_assertion_message_unreachable
#
#   mono/mini/mini-arm64.c 的 mono_arch_init 里是：
#       if (!mono_aot_only)
#           bp_trampoline = mini_get_breakpoint_trampoline ();
#   而 mini-trampolines.c 里：
#       #ifdef MONO_ARCH_HAVE_SDB_TRAMPOLINES
#           tramp = mono_arch_create_sdb_trampoline (...);
#       #else
#           g_assert_not_reached ();      ← iOS 官方包走这里，必崩
#       #endif
#   iOS 不允许运行时造可执行 trampoline，官方预编译包没定义
#   MONO_ARCH_HAVE_SDB_TRAMPOLINES，且条件是 !mono_aot_only（不是 debugger 开关），
#   所以任何 JIT/interp 模式都必崩，关 debug agent 也救不了。
#
# 修法：自编译 mono，并在 mono_arch_init 里让 iOS 跳过 bp_trampoline 创建。
#   代价：仅 soft-debug 断点失效，不影响 JIT/interpreter 正常执行 IL。
#
# 构建源：mono 现在在 dotnet/runtime 仓库（mono/mono 的 sdks 已不适用于 iOS 构建）。
#   ./build.sh -s mono -os ios -arch arm64 -c Release
#   产物：artifacts/bin/mono/iOS.arm64.Release/
#   BCL(.NET 8 托管程序集) 仍从官方 nuget 取，不自己编。
#
# 产出（映射到 build_ios.sh 期望的 prefix 结构）：
#   $INSTALL/include/mono-2.0/...    头文件
#   $INSTALL/lib/*.a                 静态运行时（libmonosgen-2.0 等）
#   $INSTALL/lib/net8.0/*.dll        .NET 8 BCL（来自 nuget）
set -euo pipefail

MONO_REF="${MONO_REF:-v8.0.32}"          # dotnet/runtime tag，与 MONOVM_VERSION 对齐
MONOVM_VERSION="${MONOVM_VERSION:-8.0.32}"
WORK="${WORK:-$HOME/mono-src}"
INSTALL="${INSTALL:-$HOME/mono-installs}"
MANIFEST="${MANIFEST:-$HOME/mono_ios_manifest.txt}"
# 产物结构变更时 bump 这个版本号：旧缓存即使 key 命中也会因版本不符被判定残缺、强制重编
#
# 【R92 教训】R90->R91 时本号没 bump，导致 CI 复用 R90（或更早）的缓存 mono 静态库，
#   而 R91 的 4 个 mono 侧补丁（compute_size 夹取 / decode_row_col_raw->return 0 /
#   decode_row_raw / get_marshal_info 守卫）全部没进二进制 —— 真机照样在缺兜底的旧 mono
#   上 SIGSEGV。mono 侧补丁只改 runtime/src/mono/.../metadata.c，不 bump 本号就会因
#   缓存跳过编译，白改。今后任何 mono 源码补丁都必须 bump 本号！
# [R94] 新增 loader.c 补丁（mono_method_get_marshal_info 的 g_assert(tp) 改 NULL 安全跳过），
#   必须 bump 本号强制重编，否则旧 mono 静态库仍带 g_assert 崩。
# [R222] 活跃窗口翻转：wx_block 加 set_active/flip_range，codeman reserve_align×2 +
# freelist memset 注入 set_active。不 bump 会复用旧静态库白改。42 -> 43。
CACHE_VERSION="${CACHE_VERSION:-48}"
# iOS JIT 总开关：1=放出 ARM64 JIT（pro 模式需要；standard 仍走 aot_only 不受影响）；
# 设 0 回到标准 DISABLE_JIT 构建（standard 安全，不编 JIT）。CI 默认 1。
MONO_IOS_JIT="${MONO_IOS_JIT:-1}"

# 缓存复用：CI 用 actions/cache 恢复 ~/mono-installs；产物完整就跳过全量编译
if [ -f "$INSTALL/lib/libmonosgen-2.0.a" ] && [ -d "$INSTALL/include/mono-2.0" ] && [ -n "$(ls -A "$INSTALL/lib/net8.0" 2>/dev/null)" ] && [ "$(cat "$INSTALL/.cache_version" 2>/dev/null)" = "$CACHE_VERSION" ]; then
  echo "=== [缓存命中] 复用已有 mono 产物，跳过全量编译 ==="
  echo "    prefix: $INSTALL"
  echo "    静态库: $(ls "$INSTALL/lib" | grep -c '\.a$') 个 / BCL: $(ls "$INSTALL/lib/net8.0" | wc -l) 个"
  {
    echo "REUSED_CACHE=yes"
    echo "INSTALL=$INSTALL"
    echo "--- 静态库 ---"; ls "$INSTALL/lib" | head
    echo "--- BCL 数量 ---"; ls "$INSTALL/lib/net8.0" | wc -l
  } | tee "$MANIFEST"
  exit 0
fi

echo "=== [1/5] 环境 ==="
echo "Xcode: $(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || echo 'NO iOS SDK')"
echo "clang: $(clang --version 2>/dev/null | head -1)"
echo "dotnet: $(dotnet --version 2>/dev/null || echo 'NO dotnet')"

echo "=== [2/5] 克隆 dotnet/runtime ($MONO_REF) ==="
rm -rf "$WORK"; mkdir -p "$WORK"
git clone --depth 1 --branch "$MONO_REF" https://github.com/dotnet/runtime "$WORK/runtime"
echo "    源码就位: $(du -sh "$WORK/runtime" 2>/dev/null | cut -f1)"

echo "=== [3/5] 打补丁：iOS 跳过 sdb breakpoint trampoline ==="
F="$WORK/runtime/src/mono/mono/mini/mini-arm64.c"
[ -f "$F" ] || { echo "!! 找不到 $F" >&2; exit 1; }
python3 - "$F" <<'PY'
import re, sys
p = sys.argv[1]
s = open(p, encoding='utf-8', errors='replace').read()
new = ("\t/* [Nebula iOS patch] iOS 无可执行内存可造 sdb trampoline（官方预编译包在此\n"
       "\t   assert_not_reached）。跳过 breakpoint trampoline 创建：仅 soft-debug 断点失效，\n"
       "\t   不影响 JIT / interpreter 执行 IL。 */\n"
       "\tbp_trampoline = NULL;\n")
m = re.search(r"[ \t]*if[ \t]*\(!mono_aot_only\)[ \t]*\n[ \t]*bp_trampoline[ \t]*=[ \t]*mini_get_breakpoint_trampoline[ \t]*\([ \t]*\)[ \t]*;", s)
if not m:
    # 可能已被上游改写成单行
    m2 = re.search(r"[ \t]*if[ \t]*\(!mono_aot_only\)[ \t]*\{?[ \t]*bp_trampoline[ \t]*=[ \t]*mini_get_breakpoint_trampoline[ \t]*\([ \t]*\)[ \t]*;", s)
    if not m2:
        print("!! 补丁点未匹配（mono 源码可能已改结构）", file=sys.stderr)
        sys.exit(1)
    m = m2
s = s[:m.start()] + new + s[m.end():]
open(p, 'w', encoding='utf-8').write(s)
print("    补丁已应用到 mini-arm64.c")
PY

echo "=== [3.5/5] iOS JIT 支持（参考 OpenJDK/Pojav 的 W^X 处理）==="
if [ "${MONO_IOS_JIT:-1}" = "1" ]; then
  RT="$WORK/runtime"
  python3 - "$RT" <<'PY'
import os, re, sys
rt = sys.argv[1]
mono = os.path.join(rt, 'src/mono')

# (a) 放出 JIT：在 tramp-arm64.c / mini-arm64.c 的 #include 段之后取消 DISABLE_JIT 定义，
#     让真正 的 ARM64 JIT 实现（generic trampoline + emit 后端）参与编译，而不是 g_assert_not_reached 占位。
for fn in ('mini/mini-arm64.c', 'mini/tramp-arm64.c'):
    p = os.path.join(mono, 'mono', fn)
    if not os.path.exists(p):
        print("!! 找不到", p, file=sys.stderr); continue
    s = open(p, encoding='utf-8', errors='replace').read()
    last = -1
    for m in re.finditer(r'^\s*#\s*include\b.*$', s, re.M):
        last = m.end()  # 匹配整行（含换行），插在最后一个 #include 行之后，避免拼到同行
    if last < 0: last = 0
    # 注释独占一行，#undef 独占一行且后不跟注释，规避“#undef 后跟注释”被某些预处理实现误判
    ins = ("\n"
           "/* [Nebula iOS JIT] 放出 ARM64 JIT 实现：原本被 iOS 构建的 DISABLE_JIT 排除，只剩 g_assert_not_reached 占位 */\n"
           "#undef DISABLE_JIT\n")
    s = s[:last] + ins + s[last:]
    open(p, 'w', encoding='utf-8').write(s)
    print("    #undef DISABLE_JIT 已插入:", fn)

# (a1) 根治：直接中和 config.h.in 的 #cmakedefine DISABLE_JIT，使生成的 config.h 不再
#      #define DISABLE_JIT。这是 DISABLE_JIT 的真正源头：编译期由 cmake 把 config.h.in
#      生成 config.h 并 #define DISABLE_JIT，所有 #include config.h 的文件都受影响
#      （含 arch/arm64/arm64-codegen.c 的 emit helper，之前只给 mini/tramp 注入 #undef 会漏）。
#      去掉后整个 iOS mono 放出完整 JIT 实现，不必逐文件 #undef。逐文件 #undef 仅作冗余安全网。
cfg = os.path.join(mono, 'cmake', 'config.h.in')
if os.path.exists(cfg):
    s = open(cfg, encoding='utf-8', errors='replace').read()
    if '#cmakedefine DISABLE_JIT' in s:
        s2 = s.replace('#cmakedefine DISABLE_JIT 1',
                       '/* [Nebula iOS JIT] 不在 iOS 定义 DISABLE_JIT，放出完整 JIT 实现 */')
        open(cfg, 'w', encoding='utf-8').write(s2)
        print("    config.h.in: 已移除 DISABLE_JIT 的 cmakedefine（iOS 放出完整 JIT）")
    else:
        print("    !! config.h.in 未匹配到 #cmakedefine DISABLE_JIT", file=sys.stderr)

# (a1b) [Nebula iOS 第二十轮 2026-10-29] 中和 DISABLE_DLLMAP：
#   dotnet/runtime 的 mono CMakeLists 顶层默认 set(DISABLE_DLLMAP 1)，使生成的 config.h
#   #define DISABLE_DLLMAP 1。这会让 mono_dllmap_insert 直接 g_assert_not_reached()，且
#   P/Invoke 解析链（native-library.c:1066）完全不查 dllmap。本工程需要在 mono_jit_init 前
#   用 mono_dllmap_insert 把 CoreLib 的 libSystem.Native 等原生库名重映射到 iOS 版 shim 的
#   磁盘绝对路径（.NET 8 CoreLib 的 getenv/文件IO/加密/压缩/TLS 全走这些 shim，缺则
#   DllNotFoundException）。去掉 DISABLE_DLLMAP 定义以放出 dllmap 能力（与 (a1) 同机制）。
cfg = os.path.join(mono, 'cmake', 'config.h.in')
if os.path.exists(cfg):
    s = open(cfg, encoding='utf-8', errors='replace').read()
    if '#cmakedefine DISABLE_DLLMAP' in s:
        s2 = s.replace('#cmakedefine DISABLE_DLLMAP 1',
                       '/* [Nebula iOS] 不在 iOS 定义 DISABLE_DLLMAP，放出 dllmap 以重映射 libSystem.* 原生 shim */')
        open(cfg, 'w', encoding='utf-8').write(s2)
        print("    config.h.in: 已移除 DISABLE_DLLMAP 的 cmakedefine（放出 dllmap）")
    else:
        print("    !! config.h.in 未匹配到 #cmakedefine DISABLE_DLLMAP", file=sys.stderr)

# (a3) [Nebula iOS 第八轮 2026-10-27 反转定案] 强制【不定义】HAVE_PTHREAD_JIT_WRITE_PROTECT_NP：
#      真机 5faa94b 轮实锤：强制 #define 后 mono-codeman.c 上游函数体的
#      pthread_jit_write_protect_np 直调被编译进去，而本机 dlsym 解析不到该符号
#      （wx-init toggle=n 实证）→ supported_np 实测返回 1 → 上游必然调 pjwp(0)
#      → 符号桩 br 0 → SIGSEGV (signal 11 @ mono_jit_init，死点紧跟 set_write(1)
#      done，被 host signal handler 抓到——与此前 SIGKILL 无 .ips 表现互斥，定性吻合)。
#      全局 APRR 翻转路线整体废除，W^X 统一走 nebula 每页 mprotect（fb188cb 真机
#      16 轮 set_write(1/0) 翻转全程稳 + host 冒烟路线 F 执行 OK，双重实证）。
#      cross-compile 下 cmake check_symbol_exists 本来就是 no，这里把 cmakedefine
#      显式改写为 #undef 注释，防止任何构建路径把它带回来。
cfg = os.path.join(mono, 'cmake', 'config.h.in')
if os.path.exists(cfg):
    s = open(cfg, encoding='utf-8', errors='replace').read()
    # 用整行正则替换：.in 原始行形如「#cmakedefine HAVE_... 1」（行尾带残值），
    # 若只 replace 子串会把行尾「 1」残留在注释 /* */ 之外 → config.h 生成
    # 「... */ 1」→ clang 报 expected identifier or '('（真机 40503382253 即死于此）。
    # 整行吃尽，彻底消除该宏（defined() 与 #if 下均不可见）。
    _re_pat = re.compile(r'^#(?:cmakedefine|define)\s+HAVE_PTHREAD_JIT_WRITE_PROTECT_NP\b.*$', re.M)
    if _re_pat.search(s):
        s2 = _re_pat.sub(
            '/* #undef HAVE_PTHREAD_JIT_WRITE_PROTECT_NP  [Nebula iOS] 第八轮强制剔除 pjwp 直调，见 build_mono_ios.sh (a3) */',
            s)
        open(cfg, 'w', encoding='utf-8').write(s2)
        print("    config.h.in: HAVE_PTHREAD_JIT_WRITE_PROTECT_NP → 整行 #undef（吃掉行尾残值）")
    else:
        print("    config.h.in: 无 HAVE_PTHREAD_JIT_WRITE_PROTECT_NP 残留，跳过")

# (a2) 兜底：中和构建系统里可能存在的 -DDISABLE_JIT / add_compile_definitions(DISABLE_JIT) / add_definitions(...DISABLE_JIT...)
for root, dirs, files in os.walk(os.path.join(mono, 'mono')):
    for f in files:
        if not (f == 'CMakeLists.txt' or f.endswith('.cmake') or f.endswith('.txt')):
            continue
        p = os.path.join(root, f)
        try: s = open(p, encoding='utf-8', errors='replace').read()
        except: continue
        if 'DISABLE_JIT' not in s: continue
        s2 = re.sub(r'-DDISABLE_JIT\b', '', s)
        s2 = re.sub(r'\badd_compile_definitions\s*\(\s*DISABLE_JIT\s*\)', '', s2)
        s2 = re.sub(r'\badd_definitions\s*\([^)]*DISABLE_JIT[^)]*\)', '', s2)
        if s2 != s:
            open(p,'w').write(s2)
            print("    中和 DISABLE_JIT 定义:", os.path.relpath(p, mono))

# (b) [Nebula iOS] plain-RWX 模式（94f5693 真机 .ips 实证后的定案）：
#     不再把 MAP_JIT 扩展到 iOS，iOS 上 mono_valloc 走 plain mmap RWX。
#     依据：StikDebug 调试型 JIT 给进程 CS_DEBUGGED，内核直接允许 RWX 匿名映射
#     （本次崩溃 run 里 mono_global_codeman_reserve 的 plain RWX mmap 已实测成功）。
#     mono 自建 MAP_JIT/W^X（翻转可写/可执行）在 iOS 上有两个死穴：
#       1) iOS SDK 的 libpthread.tbd 不导出 pthread_jit_write_protect_np，
#          -Wl,-U 只让链接通过；运行时懒绑定解析失败 → 符号桩 br 到 0 →
#          mono_trampolines_init 首次翻转即 SIGSEGV pc=0（.ips: lr=
#          mono_arch_create_generic_trampoline+88，与反汇编完全吻合）；
#       2) plain RWX 本来就可用，W^X 纯属多余。
#     mono_setmmapjit(1)（host 对 standard 的调用）在 iOS 变为无害 no-op。
# ⚠️ 上一版（c0c500a/d324ae1）这里只有注释没有代码，真机实测（2026-10-24 log）：
#     host 仍强制 MAP_JIT → mono-mmap.c 原版代码在 iOS 照样加 MAP_JIT：
#       - L284: (flags & MONO_MMAP_JIT) && (use_mmap_jit || hardened)——host 调
#         mono_setmmapjit(1) 后 use_mmap_jit=1 直接命中；
#       - L286-291: HOST_ARM64 && !HOST_MACCAT 时无条件 mflags |= MAP_JIT。
#     MAP_JIT 页默认「可执行不可写」，翻转已被 (c) no-op → 写 trampoline 必崩。
# (b-code) [Nebula iOS] 保留 MAP_JIT：iOS 上 mono_valloc 继续走 MAP_JIT 分配
#     （撤掉此前"整体禁 MAP_JIT"的做法）。理由（用户 2026-10-24 指正）：
#       开 MAP_JIT + 运行时探测翻转，能同时兼容两条路——
#         · 真机官方 JIT（allow-jit / dynamic-codesigning entitlement）：
#           pthread_jit_write_protect_np 能解析到 → 走官方 W^X 翻转；
#         · StikDebug 调试型 JIT（CS_DEBUGGED，tbd 不导出该符号）：
#           解析不到 → 跳过翻转，内核已把 MAP_JIT 页当 RWX 给，可直接写。
#     翻转的 NULL 安全由 (c) 的 dlsym 探测保证，本 (.b) 块不再改 mono-mmap.c。

# (c) [Nebula iOS 第八轮 2026-10-27 定案] W^X 单线路：nebula 每页 mprotect 翻转。
#     真机 5faa94b 轮实锤：全局 APRR 翻转（pthread_jit_write_protect_np 直连）在
#     本机不可用——dlsym 解析不到（wx-init toggle=n），supported_np 却返回 1，
#     上游 if(supported) pjwp(0) 必进死桩 → SIGSEGV (signal 11 @ mono_jit_init)。
#     修复三板斧：
#       1) (a3) config.h.in 强制 #undef，上游 HAVE_... 守卫的 pjwp 调用编译剔除；
#       2) 本 TU 顶部宏废除 pthread_jit_write_protect_np / supported_np（防其它
#          守卫组合漏网；supported_np 真机实测返回 1，必须一并废除）；
#       3) mono-mmap.c wx_block 提供 pjwp no-op 强符号兜底（防其它 TU 残留引用，
#          dyld 两级命名空间下优先解析到同 dylib 的强符号，永不踩桩）。
#     W^X 全线 = nebula_mono_wx_set_write 每页 mprotect（fb188cb 真机 16 轮翻转
#     全程稳 + host 冒烟路线 F RW 写→R-X 执行 OK 反复折磨通过，双重实证）。
import re as _re
cm = os.path.join(mono, 'mono', 'utils', 'mono-codeman.c')
if os.path.exists(cm):
    s = open(cm, encoding='utf-8', errors='replace').read()
    # 可用性检查：显式列出 iOS 14（macOS 分支用，iOS 分支已被 dlsym 探测短路）
    s2 = _re.sub(r'__builtin_available\s*\(\s*macOS\s+11[^)]*\)',
                '__builtin_available (macOS 11, iOS 14, *)', s)
    # [Nebula iOS] mprotect W^X 翻转：真机路线 F 已验证（RW 写 → mprotect R-X → 执行 OK）。
    # enable_write → 翻 RW；disable_write → 翻 R-X + icache（实现见 mono-mmap.c (b3)）。
    probe = ('#if defined(__APPLE__)\n'
             '\t/* [Nebula iOS] 双保险 W^X（.NET/Pojav 同款）：① 每页 mprotect 翻 RW\n'
             '\t   （路线 F，真机已验证；非 MAP_JIT 普通页靠它）；② 下游原始\n'
             '\t   pthread_jit_write_protect_np 全局 APRR 翻转（HAVE_... 守卫，iOS 14+\n'
             '\t   直连，dyld 从 libSystem 绑定）——不再 return 短路，恢复上游翻转。 */\n'
             '\tnebula_mono_wx_set_write (1);\n'
             '\tneb_cd_epoch ++;   /* [R234] 每个 enable_write 窗口递增：窗口页隔离每轮最多推挤一次 */\n'
             '#endif\n')
    probe_off = ('#if defined(__APPLE__)\n'
                '\t/* [Nebula iOS] 双保险：① 每页 mprotect 翻 R-X + 刷 icache；\n'
                '\t   ② 下游原始 pthread_jit_write_protect_np 全局翻转（不再短路）。 */\n'
                '\tnebula_mono_wx_set_write (0);\n'
                '#endif\n')
    n1 = _re.sub(r'(mono_codeman_enable_write \(void\)\s*\{\n)',
                 lambda m: m.group(1) + probe, s2, count=1)
    n2 = _re.sub(r'(mono_codeman_disable_write \(void\)\s*\{\n)',
                 lambda m: m.group(1) + probe_off, n1, count=1)
    # 声明 + 本 TU 宏废除 pjwp：supported_np 真机实测返回 1（host 冒烟实锤），
    # 上游 if (supported) pjwp(0) 会放行进死桩，两个符号必须一起废。
    decl = ('\n'
            '#if defined(__APPLE__)\n'
            '/* [Nebula iOS] mprotect W^X 翻转（实现在 mono-mmap.c (b3)：登记的 JIT 区全局\n'
            '   mprotect 翻 RW/R-X，真机 fb188cb 16 轮 set_write 翻转 + 路线 F 执行实证） */\n'
            'extern void nebula_mono_wx_set_write (int writable);\n'
            '/* [Nebula iOS 第八轮 2026-10-27 定案] 本机 dlsym 解析不到\n'
            '   pthread_jit_write_protect_np（wx-init toggle=n 实证），supported_np 却返回 1，\n'
            '   上游直调 pjwp 即符号桩 SIGSEGV（signal 11 @ mono_jit_init，死点紧跟\n'
            '   set_write(1) done）。全局 APRR 翻转整体废除，本 TU 全部调用点宏废除；\n'
            '   其它 TU 残留引用由 mono-mmap.c wx_block 的 no-op 强符号兜底。 */\n'
            'static inline void nebula_pjwp_disabled (int enabled) { (void)enabled; }\n'
            '#define pthread_jit_write_protect_np(...) nebula_pjwp_disabled (__VA_ARGS__)\n'
            '#define pthread_jit_write_protect_supported_np() 0\n'
            '#endif\n')
    _incs = list(_re.finditer(r'(?m)^#\s*include\b.*$', n2))
    if _incs:
        _end = _incs[-1].end()
        n2 = n2[:_end] + decl + n2[_end:]
    else:
        n2 = decl + n2
    # [R222] reserve_align 是所有代码分配唯一入口（reserve 转发它）。返回前记录
    # 活跃写窗口 -> enable_write 只翻该窗口页。两处 return ptr（current 分支 + 新 chunk 分支）。
    decl2 = ('\n'
             '#if defined(__APPLE__)\n'
             '/* [R222] 活跃写窗口：见 mono-mmap.c nebula_mono_wx_set_active 实现 */\n'
             'extern void nebula_mono_wx_set_active (void *ptr, unsigned int size);\n'
             'extern void nebula_memnote (const char *msg);\n'
             '/* [R234] 窗口轮次计数：每轮 enable_write 递增，reserve_align 每轮最多推挤一次，\n'
             '   修 R232 每次分配都推 16KB 导致 1MB chunk 仅 64 次即耗尽回退老路的 bug。 */\n'
             'static unsigned neb_cd_epoch = 0;\n'
             '#endif\n')
    _incs2 = list(_re.finditer(r'(?m)^#\s*include\b.*$', n2))
    if _incs2:
        _end2 = _incs2[-1].end()
        n2 = n2[:_end2] + decl2 + n2[_end2:]
    else:
        n2 = decl2 + n2
    # 主路径 return ptr（1-tab 缩进，reserve_align 末尾）加推挤；freelist 路径（3-tab）
    # 是固定复用指针不推挤（推了破坏 freelist 不变量），只由 pat_mem 的 set_active 兜底。
    pat_ret = ('\tptr = (void*)((((uintptr_t)chunk->data + align_mask) & ~(uintptr_t)align_mask) + chunk->pos);\n'
               '\tchunk->pos = GPTRDIFF_TO_INT (((char*)ptr - chunk->data) + size);\n'
               '\treturn ptr;')
    rep_ret = ('\tptr = (void*)((((uintptr_t)chunk->data + align_mask) & ~(uintptr_t)align_mask) + chunk->pos);\n'
               '#if defined(__APPLE__)\n'
               '\t{ /* [R232] 窗口页隔离：发布代码是 chunk 前缀 [data, data+pos)，窗口若与\n'
               '\t   已发布代码同 16KB 页，enable_write 翻 RW 时执行线程取指必 fault——\n'
               '\t   R231 真机页 0x33355c000 卡 RW ≥10s 死锁铁证（页内既有跳板又有 JIT\n'
               '\t   序言，spin 线程与写窗口线程互等）。推挤到下一页边界后窗口页全是\n'
               '\t   处女页，翻 RW 永不打断执行线程。仅当首页含发布代码且空间够才推。 */\n'
               '\t\tstatic long neb_ps232 = 0;\n'
               '\t\tstatic unsigned neb_iso_epoch = 0;\n'
               '\t\tif (!neb_ps232) { neb_ps232 = sysconf (_SC_PAGESIZE); if (neb_ps232 <= 0) neb_ps232 = 16384; }\n'
               '\t\tuintptr_t neb_pub_end = (uintptr_t)chunk->data + (uintptr_t)chunk->pos;\n'
               '\t\tuintptr_t neb_pg0 = (uintptr_t)ptr & ~((uintptr_t)neb_ps232 - 1);\n'
               '\t\t/* [R234] 每轮编译窗口最多推挤一次：R232 原判据 neb_pg0 < neb_pub_end\n'
               '\t\t   在推挤后依然成立（新 pub_end = 新页 + size > 新页），导致每次\n'
               '\t\t   reserve_align 都推 16KB，1MB chunk 仅 64 次分配即耗尽并回退老路。\n'
               '\t\t   同一窗口内的连续分配都落在推挤出的处女页，无需重复推。 */\n'
               '\t\tif (neb_pg0 < neb_pub_end && neb_cd_epoch != neb_iso_epoch) {\n'
               '\t\t\tneb_iso_epoch = neb_cd_epoch;\n'
               '\t\t\tuintptr_t neb_npg = neb_pg0 + (uintptr_t)neb_ps232;\n'
               '\t\t\tif ((uintptr_t)neb_npg + (uintptr_t)size <= (uintptr_t)chunk->data + (uintptr_t)chunk->size) {\n'
               '\t\t\t\tptr = (void *)neb_npg;\n'
               '\t\t\t\t{ static int neb_pad_c = 0; if ((++neb_pad_c & 63) == 1) nebula_memnote ("[R234] 窗口页隔离: 已推挤到下一页边界(每轮1次,每64记1)"); }\n'
               '\t\t\t} else {\n'
               '\t\t\t\tnebula_memnote ("[R234] 窗口页隔离: chunk 空间不足放弃推挤(靠handler兜底)");\n'
               '\t\t\t}\n'
               '\t\t}\n'
               '\t}\n'
               '#endif\n'
               '\tchunk->pos = GPTRDIFF_TO_INT (((char*)ptr - chunk->data) + size);\n'
               '#if defined(__APPLE__)\n'
               '\tnebula_mono_wx_set_active (ptr, size);   /* [R222] 记录活跃写窗口 */\n'
               '#endif\n'
               '\treturn ptr;')
    n_ret = n2.count(pat_ret)
    n3 = n2.replace(pat_ret, rep_ret)
    # freelist 命中：memset 前 set_active（该窗口来自已释放 chunk，处于 RX，需翻 RW 才能 memset）
    pat_mem = ('\t\tmono_codeman_enable_write ();\n'
               '\t\tmemset (ptr, 0, size);')
    rep_mem = ('#if defined(__APPLE__)\n'
               '\t\tnebula_mono_wx_set_active (ptr, size);   /* [R222] freelist memset 窗口 */\n'
               '#endif\n'
               '\t\tmono_codeman_enable_write ();\n'
               '\t\tmemset (ptr, 0, size);')
    n_mem = n2.count(pat_mem)
    n3 = n3.replace(pat_mem, rep_mem)
    if n3 != n2:
        open(cm, 'w', encoding='utf-8').write(n3)
        print("    mono-codeman.c: 翻转注入(enable/disable) + [R222] set_active(ret=%d,memset=%d) 注入" % (n_ret, n_mem))
        if n_ret != 1 or n_mem != 1:
            print("    !! [R222] set_active 命中数异常: ret=%d (期望1,主路径) memset=%d (期望1,freelist)" % (n_ret, n_mem), file=sys.stderr)
    else:
        print("    !! mono-codeman.c 未匹配到翻转函数（mono 版本可能已改结构）", file=sys.stderr)
else:
    print("    !! 找不到 mono-codeman.c", file=sys.stderr)

# (b2) [Nebula iOS] 已撤销：恢复 mono 原版 MAP_JIT 行为（2026-10-25 最新实证）。
#      真机多轮实测证明：iOS 18 codesigning monitor 只对 MAP_JIT 标记的页面放行执行权限
#      —— plain/RWX + mprotect 即使 mprotect 返回 0，执行仍 SIGBUS（内核在更底层压住执行位）。
#      故不再剥 MAP_JIT；MAP_JIT 页的「可写↔可执行」翻转由 (c) 的 dlsym 探测负责：
#      多源解析 pthread_jit_write_protect_np（RTLD_DEFAULT → libsystem_pthread.dylib）。
#      调试态（StikDebug/CS_DEBUGGED）与官方 allow-jit 直签都能解析到并正确翻转。
#      本块不再修改 mono-mmap.c（保持与上游一致，避免引入未覆盖的代码路径）。

# (b3) [Nebula iOS] mono 代码页改走「plain RW + mprotect W^X 翻转」——真机 2026-10-25
#      冒烟路线 F 已验证：plain(RW) mmap → 写入 → mprotect R-X（cur 真实变 r-b）→
#      执行 OK。MAP_JIT 在此真机内核上 mmap 直接 EPERM errno=1（无 JIT entitlement，
#      CS_DEBUGGED 不豁免 MAP_JIT 检查）。
#      实现：
#        1) iOS 上短路 mono_valloc 的 MAP_JIT 块（MAP_JIT 申请必被拒，还会让
#           hardened-runtime 探测误判）；
#        2) mono_valloc 成功且请求含 EXEC → 登记 (addr,len) 进翻转表（内核对
#           RWX 请求只给 rw-，写入天然可行）；
#        3) 导出 nebula_mono_wx_set_write(writable)：遍历登记区全局 mprotect——
#           (1)=翻 RW 供 mono 写代码；(0)=翻 R-X + sys_icache_invalidate 供执行；
#        4) mono_vfree 注销，防地址复用后误翻数据页。
#      mono-codeman.c 的 enable/disable_write（(c2)）改调此函数，替代已不存在的
#      pthread_jit_write_protect_np —— 与 macOS 上 MAP_JIT 翻转的调用纪律完全一致
#      （enable 写代码 / disable 执行代码），只是把「每线程 pthread 翻转」换成
#      「每进程 mprotect 翻转」。CACHE_VERSION 联动升版。
mm = None
for _cand in (os.path.join(mono, 'mono', 'utils', 'mono-mmap.c'),
              os.path.join(mono, 'mono', 'metadata', 'mono-mmap.c')):
    if os.path.exists(_cand):
        mm = _cand
        break
if mm:
    print("    mono-mmap.c 位置:", mm)
    s = open(mm, encoding='utf-8', errors='replace').read()
    _old_guard = '#if defined(__APPLE__) && defined(MAP_JIT) && defined(TARGET_OSX)'
    _new_guard = ('#if defined(__APPLE__) && defined(MAP_JIT) && defined(TARGET_OSX)'
                  ' && !(defined(TARGET_IOS) && TARGET_IOS)')
    if _old_guard not in s:
        print("    !! mono-mmap.c: MAP_JIT 块守卫未命中（mono 结构变化，需人工适配）", file=sys.stderr)
        sys.exit(1)
    wx_block = (
        '#if defined(__APPLE__)\n'
        '/* [Nebula iOS] W^X 翻转表（真机 2026-10-26 实测定案）。\n'
        '   host 冒烟实证：plain(RW) mmap → 写入 → mprotect R-X + icache → 执行 OK，\n'
        '   循环反复翻转也 OK（路线 F 畅通）；而执行 rw- 页被 codesigning monitor 秒杀\n'
        '   （SIGKILL 无 .ips——此前 jit_toggle=no 的 no-flip 分支即死于这个）。\n'
        '   故唯一策略：全线每页 mprotect 翻转（可写↔可执行），执行前必须 R-X。\n'
        '   pthread_jit_write_protect_np 解析与否仅记录日志（dlopen libsystem_pthread\n'
        '   回退兜住 RTLD_DEFAULT 搜不到的情况），不再依赖全局 APRR 翻转。 */\n'
        '#include <sys/mman.h>\n'
        '#include <pthread.h>\n'
        '#include <libkern/OSCacheControl.h>\n'
        '\n'
        'typedef struct { void *addr; size_t len; int active; } neb_wx_region_t;\n'
        'static neb_wx_region_t neb_wx_regions[4096];\n'
        'static int neb_wx_nregions = 0;\n'
        'static pthread_mutex_t neb_wx_mutex = PTHREAD_MUTEX_INITIALIZER;\n'
        'static int neb_wx_debugger = -1;        /* -1 未探测, 0 否, 1 是(CS_DEBUGGED 调试态) */\n'
        'typedef void (*neb_jit_toggle_fn) (int);\n'
        'static neb_jit_toggle_fn neb_jit_toggle = NULL;  /* pthread_jit_write_protect_np */\n'
        'static int neb_wx_level = 0;             /* 嵌套层级（镜像上游 write_level_tls_id） */\n'
        '\n'
        '/* [Nebula iOS] 内存操作追踪：mono 侧 JIT 页 mmap/mprotect/翻转全部落盘，\n'
        '   进程被 SIGKILL（无 .ips 无 signal handler 输出）时，本文件最后一行即死前\n'
        '   最后一个内存操作。写 $TMPDIR/nebula_mono_mem.log（Documents 与 nebula_host.txt\n'
        '   同级可取）。*/\n'
        '#include <stdio.h>\n'
        '#include <stdlib.h>\n'
        '#include <string.h>\n'
        '#include <time.h>\n'
        '#include <stdarg.h>\n'
        '#include <errno.h>\n'
        '#include <stdint.h>\n'
        '#include <unistd.h>\n'
        '#include <dlfcn.h>\n'
        'extern int csops (int pid, unsigned int ops, void *useraddr, unsigned long usersize);\n'
        '#ifndef CS_OPS_STATUS\n'
        '#define CS_OPS_STATUS 0\n'
        '#endif\n'
        '#ifndef CS_DEBUGGED\n'
        '#define CS_DEBUGGED 0x10000000\n'
        '#endif\n'
        'static void neb_wx_log (const char *fmt, ...)\n'
        '{\n'
        '\tstatic pthread_mutex_t neb_log_mutex = PTHREAD_MUTEX_INITIALIZER;\n'
        '\tstatic FILE *fp = NULL;\n'
        '\tpthread_mutex_lock (&neb_log_mutex);\n'
        '\tif (!fp) {\n'
        '\t\t/* 路径优先级：NEBULA_MONO_MEM_LOG → $HOME/Documents（文件 App 可取，\n'
        '\t\t   与 nebula_host.txt 同级）→ $TMPDIR → /tmp */\n'
        '\t\tconst char *env = getenv ("NEBULA_MONO_MEM_LOG");\n'
        '\t\tconst char *home = getenv ("HOME");\n'
        '\t\tconst char *tmp = getenv ("TMPDIR");\n'
        '\t\tchar path [1024];\n'
        '\t\tif (env && *env) {\n'
        '\t\t\tsnprintf (path, sizeof (path), "%s", env);\n'
        '\t\t} else if (home && *home) {\n'
        '\t\t\tsnprintf (path, sizeof (path), "%s/Documents/nebula_mono_mem.log", home);\n'
        '\t\t} else {\n'
        '\t\t\tsnprintf (path, sizeof (path), "%s/nebula_mono_mem.log", tmp && *tmp ? tmp : "/tmp");\n'
        '\t\t}\n'
        '\t\tfp = fopen (path, "w");\n'
        '\t}\n'
        '\tif (fp) {\n'
        '\t\tstruct timespec ts;\n'
        '\t\tclock_gettime (CLOCK_MONOTONIC, &ts);\n'
        '\t\tfprintf (fp, "[%ld.%03ld] [t%llx] ", (long)ts.tv_sec, ts.tv_nsec / 1000000, (unsigned long long)(uintptr_t)pthread_self ());\n'
        '\t\tva_list ap; va_start (ap, fmt);\n'
        '\t\tvfprintf (fp, fmt, ap);\n'
        '\t\tva_end (ap);\n'
        '\t\tfputc (10, fp);\n'
        '\t\tfflush (fp);\n'
        '\t}\n'
        '\tpthread_mutex_unlock (&neb_log_mutex);\n'
        '}\n'
        '\n'
        'static void neb_wx_init (void)\n'
        '{\n'
        '\tstatic int done = 0;\n'
        '\tif (done) return;\n'
        '\tdone = 1;\n'
        '\t/* iOS 真机实证：host 直调 pthread_jit_write_protect_np 成功(返回0)，但\n'
        '\t   RTLD_DEFAULT 搜不到该导出——dlopen 具体 dylib 再试一次 */\n'
        '\tneb_jit_toggle = (neb_jit_toggle_fn) dlsym (RTLD_DEFAULT, "pthread_jit_write_protect_np");\n'
        '\tif (!neb_jit_toggle) {\n'
        '\t\tvoid *h = dlopen ("/usr/lib/system/libsystem_pthread.dylib", RTLD_NOW);\n'
        '\t\tif (h) neb_jit_toggle = (neb_jit_toggle_fn) dlsym (h, "pthread_jit_write_protect_np");\n'
        '\t}\n'
        '\tint _flags = 0;\n'
        '\tneb_wx_debugger = (csops (getpid (), CS_OPS_STATUS, &_flags, sizeof (_flags)) == 0 && (_flags & CS_DEBUGGED)) ? 1 : 0;\n'
        '\tneb_wx_log ("wx-init jit_toggle=%s dbg=%d", neb_jit_toggle ? "yes" : "no", neb_wx_debugger);\n'
        '}\n'
        '\n'
        'static void\n'
        'nebula_wx_register (void *addr, size_t len)\n'
        '{\n'
        '\tif (!addr || !len) return;\n'
        '\tneb_wx_init ();\n'
        '\tpthread_mutex_lock (&neb_wx_mutex);\n'
        '\tif (neb_wx_nregions < (int)(sizeof (neb_wx_regions) / sizeof (neb_wx_regions [0]))) {\n'
        '\t\tneb_wx_regions [neb_wx_nregions].addr = addr;\n'
        '\t\tneb_wx_regions [neb_wx_nregions].len = len;\n'
        '\t\tneb_wx_regions [neb_wx_nregions].active = 1;\n'
        '\t\tneb_wx_nregions++;\n'
        '\t\tneb_wx_log ("register addr=%p len=%zu (n=%d)", addr, len, neb_wx_nregions);\n'
        '\t}\n'
        '\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '}\n'
        '\n'
        '/* [Nebula iOS] 若 addr 已在表内返回 1；否则补登记并返回 0（用于 mono_mprotect\n'
        '   直接翻 R-X 的可执行块——绕过 mono_valloc 的路径也能纳入翻转表）。*/\n'
        'static int\n'
        'nebula_wx_ensure (void *addr, size_t len)\n'
        '{\n'
        '\tif (!addr || !len) return 1;\n'
        '\tpthread_mutex_lock (&neb_wx_mutex);\n'
        '\tfor (int i = 0; i < neb_wx_nregions; i++) {\n'
        '\t\tif (neb_wx_regions [i].active && neb_wx_regions [i].addr == addr) { pthread_mutex_unlock (&neb_wx_mutex); return 1; }\n'
        '\t}\n'
        '\tif (neb_wx_nregions < (int)(sizeof (neb_wx_regions) / sizeof (neb_wx_regions [0]))) {\n'
        '\t\tneb_wx_regions [neb_wx_nregions].addr = addr;\n'
        '\t\tneb_wx_regions [neb_wx_nregions].len = len;\n'
        '\t\tneb_wx_regions [neb_wx_nregions].active = 1;\n'
        '\t\tneb_wx_nregions++;\n'
        '\t\tneb_wx_log ("ensure-register addr=%p len=%zu (n=%d)", addr, len, neb_wx_nregions);\n'
        '\t}\n'
        '\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '\treturn 0;\n'
        '}\n'
        '\n'
        'static void\n'
        'nebula_wx_unregister (void *addr, size_t len)\n'
        '{\n'
        '\t(void)len;\n'
        '\tpthread_mutex_lock (&neb_wx_mutex);\n'
        '\tfor (int i = 0; i < neb_wx_nregions; i++) {\n'
        '\t\tif (neb_wx_regions [i].active && neb_wx_regions [i].addr == addr) {\n'
        '\t\t\tneb_wx_regions [i].active = 0;\n'
        '\t\t\tbreak;\n'
        '\t\t}\n'
        '\t}\n'
        '\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '}\n'
        '\n'
        '/* [R222] 活跃写窗口集合：mono 写代码前由 reserve_align / codechunk_valloc (freelist)\n'
        '   调本函数记录「当前正在写的窗口」。enable_write 只翻这些窗口覆盖的页，\n'
        '   其余全部登记 JIT 页保持 R-X —— 后台线程取指永不撞 RW/X=0，根治全局翻页竞态\n'
        '   （R219/R220/R221 fault 页 = 全局翻页瞬态）。窗口为空或溢出时回退全局翻\n'
        '   （= 旧行为，绝不比 R221 差）。常驻 RWX 已被 R211 铁律证伪（1 秒崩），不可用。 */\n'
        '#define NEB_WX_ACT_MAX 16\n'
        'static void *neb_wx_act_addr [NEB_WX_ACT_MAX];\n'
        'static size_t neb_wx_act_len [NEB_WX_ACT_MAX];\n'
        'static int neb_wx_act_n = 0;\n'
        'static int neb_wx_act_overflow = 0;   /* 本轮 enable 窗口内 set_active 超过 16 槽 */\n'
        '#define NEB_WX_RWED_MAX 16\n'
        'static void *neb_wx_rwed_addr [NEB_WX_RWED_MAX];\n'
        'static size_t neb_wx_rwed_len [NEB_WX_RWED_MAX];\n'
        'static int neb_wx_rwed_n = 0;\n'
        '\n'
        'void\n'
        'nebula_mono_wx_set_active (void *ptr, unsigned int size)\n'
        '{\n'
        '\tif (!ptr || !size) return;\n'
        '\tpthread_mutex_lock (&neb_wx_mutex);\n'
        '\tuintptr_t a = (uintptr_t)ptr, e = a + size;\n'
        '\tfor (int i = 0; i < neb_wx_act_n; i++) {\n'
        '\t\tuintptr_t s = (uintptr_t)neb_wx_act_addr [i], w = s + neb_wx_act_len [i];\n'
        '\t\tif (a >= s && e <= w) { pthread_mutex_unlock (&neb_wx_mutex); return; }  /* 已包含 */\n'
        '\t}\n'
        '\tif (neb_wx_act_n >= NEB_WX_ACT_MAX) {\n'
        '\t\t/* 不丢窗口：置溢出标志，本轮 enable_write 回退全局翻（丢窗口=写 RX 崩） */\n'
        '\t\tneb_wx_act_overflow = 1;\n'
        '\t\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tneb_wx_act_addr [neb_wx_act_n] = ptr;\n'
        '\tneb_wx_act_len [neb_wx_act_n] = size;\n'
        '\tneb_wx_act_n++;\n'
        '\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '}\n'
        '\n'
        '/* [R222] 把窗口所在页区间翻 RW(1)/R-X(0)；区间必须整体落在登记 JIT region 内\n'
        '   （防误翻数据页）。翻回时刷 icache。 */\n'
        'static int\n'
        'neb_wx_flip_range (void *waddr, size_t wlen, int rw)\n'
        '{\n'
        '\tif (!waddr || !wlen) return -1;\n'
        '\tlong ps = sysconf (_SC_PAGESIZE);\n'
        '\tif (ps <= 0) ps = 16384;\n'
        '\tuintptr_t s = (uintptr_t)waddr & ~((uintptr_t)ps - 1);\n'
        '\tuintptr_t e = (((uintptr_t)waddr + wlen) + ps - 1) & ~((uintptr_t)ps - 1);\n'
        '\tint ok = 0;\n'
        '\tfor (int i = 0; i < neb_wx_nregions && !ok; i++) {\n'
        '\t\tif (!neb_wx_regions [i].active) continue;\n'
        '\t\tuintptr_t rs = (uintptr_t)neb_wx_regions [i].addr, re = rs + neb_wx_regions [i].len;\n'
        '\t\tif (s >= rs && e <= re) ok = 1;\n'
        '\t}\n'
        '\tif (!ok) return -1;\n'
        '\tint mr = mprotect ((void *)s, e - s, rw ? (PROT_READ | PROT_WRITE) : (PROT_READ | PROT_EXEC));\n'
        '\tneb_wx_log ("flip-range %p+%zu -> prot=%d ret=%d errno=%d", (void *)s, (size_t)(e - s), rw ? 3 : 5, mr, mr ? errno : 0);\n'
        '\tif (!rw && mr == 0)\n'
        '\t\tsys_icache_invalidate ((void *)s, e - s);\n'
        '\treturn mr;\n'
        '}\n'
        '\n'
        '/* [R232] 看门狗前置声明（实现在 nebula_memnote 前） */\n'
        'static pthread_t neb_wx_wdtid;\n'
        'static int neb_wx_wd_started = 0;\n'
        'static long neb_wx_last_act_ms = 0;\n'
        'static int neb_wx_force_close_n = 0;\n'
        '/* [R232-hotfix] neb_wx_wc 从 set_write 函数内 static 提升到文件作用域：\n'
        '   R232 看门狗线程要读它判断卡窗，函数内 static 对看门狗不可见\n'
        '   （CI 实证 use of undeclared identifier neb_wx_wc ×3）。语义不变。 */\n'
        'static int neb_wx_wc = 0;  /* [Nebula iOS 第十九轮 2026-10-29] 引用计数：恢复上游\n'
        '   enable/disable_write 的 level 语义。第八轮把 HAVE_PTHREAD_JIT_WRITE_PROTECT_NP\n'
        '   强制 #undef 后，上游 TLS level 计数代码被编译掉；本 patch 又无条件每页翻转，\n'
        '   嵌套编译（编译方法 -> 触发编译 helper）时内层 disable 提前翻 R-X，外层 emit\n'
        '   写 R-X 页 -> 18 轮 str w9,[x19] SIGSEGV。现进程级计数：0->1 翻 RW，归零翻\n'
        '   R-X(+icache)。runtime_init 单线程阶段安全（mprotect/APRR 翻转本就进程级）。 */\n'
        'static void neb_wx_touch (void);\n'
        'static void *neb_wx_watchdog_main (void *arg);\n'
        '/* [Nebula iOS] W^X 翻转（由 mono-codeman.c 的 enable/disable_write 调用）：\n'
        '   writable=1 → [R222] 只翻活跃窗口页为 RW（mono 写代码）；窗口空/溢出回退全局翻；\n'
        '   writable=0 → 翻回 R-X + 刷 icache（rwed ∪ act 集合；回退模式全局翻回）。 */\n'
        'void\n'
        'nebula_mono_wx_set_write (int writable)\n'
        '{\n'
        '\tneb_wx_init ();\n'
        '\tpthread_mutex_lock (&neb_wx_mutex);\n'
        '\tneb_wx_touch ();   /* [R232] 任何 set_write 调用都算窗口活动 */\n'
        '\tif (!neb_wx_wd_started) { neb_wx_wd_started = 1; if (pthread_create (&neb_wx_wdtid, NULL, neb_wx_watchdog_main, NULL) != 0) neb_wx_wd_started = 0; }\n'
        '\tneb_wx_log ("set_write(%d) enter, n=%d wc=%d act=%d ovf=%d dbg=%d toggle=%s", writable, neb_wx_nregions, neb_wx_wc, neb_wx_act_n, neb_wx_act_overflow, neb_wx_debugger, neb_jit_toggle ? "y" : "n");\n'
        '\t/* [真机 2026-10-26 定案] 废除 no-flip 分支：执行 rw- 页 = codesigning monitor\n'
        '\t   秒杀（16 轮 set_write 只是写代码没真执行，真正执行即崩）。host 冒烟已实证\n'
        '\t   路线 F（mprotect R-X + icache 后执行 OK，循环折磨 OK），故不再区分调试态，\n'
        '\t   全线 mprotect 翻转（R222 起窗口化）。 */\n'
        '\tif (writable) {\n'
        '\t\tneb_wx_wc++;\n'
        '\t\tif (neb_wx_wc == 1) {\n'
        '\t\t\tneb_wx_rwed_n = 0;\n'
        '\t\t\tneb_wx_act_overflow = 0;\n'
        '\t\t\tif (neb_wx_act_n > 0) {\n'
        '\t\t\t\t/* [R222] 只翻活跃窗口页，其余登记页保持 R-X */\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_act_n && neb_wx_rwed_n < NEB_WX_RWED_MAX; i++) {\n'
        '\t\t\t\t\tif (neb_wx_flip_range (neb_wx_act_addr [i], neb_wx_act_len [i], 1) == 0) {\n'
        '\t\t\t\t\t\tneb_wx_rwed_addr [neb_wx_rwed_n] = neb_wx_act_addr [i];\n'
        '\t\t\t\t\t\tneb_wx_rwed_len [neb_wx_rwed_n] = neb_wx_act_len [i];\n'
        '\t\t\t\t\t\tneb_wx_rwed_n++;\n'
        '\t\t\t\t\t}\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t\tif (neb_wx_rwed_n == 0) {\n'
        '\t\t\t\t/* 窗口空/溢出/校验失败 -> 回退全局翻（= R221 行为，安全兜底） */\n'
        '\t\t\t\tneb_wx_log ("  [R222] act窗口不可用(act=%d ovf=%d) -> 全局回退翻 RW", neb_wx_act_n, neb_wx_act_overflow);\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_nregions; i++) {\n'
        '\t\t\t\t\tif (!neb_wx_regions [i].active) continue;\n'
        '\t\t\t\t\tint mr = mprotect (neb_wx_regions [i].addr, neb_wx_regions [i].len, PROT_READ | PROT_WRITE);\n'
        '\t\t\t\t\tneb_wx_log ("  mprotect %p len=%zu prot=3 ret=%d errno=%d", neb_wx_regions [i].addr, neb_wx_regions [i].len, mr, mr ? errno : 0);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t} else {\n'
        '\t\tif (neb_wx_wc > 0) neb_wx_wc--;\n'
        '\t\tif (neb_wx_wc == 0) {\n'
        '\t\t\tif (neb_wx_rwed_n > 0) {\n'
        '\t\t\t\t/* [R222] 翻回 rwed ∪ act（act 里可能混入 handler 手翻页，并集兜住） */\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_rwed_n; i++)\n'
        '\t\t\t\t\tneb_wx_flip_range (neb_wx_rwed_addr [i], neb_wx_rwed_len [i], 0);\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_act_n; i++)\n'
        '\t\t\t\t\tneb_wx_flip_range (neb_wx_act_addr [i], neb_wx_act_len [i], 0);\n'
        '\t\t\t\tneb_wx_rwed_n = 0;\n'
        '\t\t\t} else {\n'
        '\t\t\t\t/* 回退模式：全局翻回 R-X + icache */\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_nregions; i++) {\n'
        '\t\t\t\t\tif (!neb_wx_regions [i].active) continue;\n'
        '\t\t\t\t\tint mr = mprotect (neb_wx_regions [i].addr, neb_wx_regions [i].len, PROT_READ | PROT_EXEC);\n'
        '\t\t\t\t\tneb_wx_log ("  mprotect %p len=%zu prot=5 ret=%d errno=%d", neb_wx_regions [i].addr, neb_wx_regions [i].len, mr, mr ? errno : 0);\n'
        '\t\t\t\t\tif (mr == 0)\n'
        '\t\t\t\t\t\tsys_icache_invalidate (neb_wx_regions [i].addr, neb_wx_regions [i].len);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t\tneb_wx_act_n = 0;      /* 编译窗口结束，清活跃集合 */\n'
        '\t\t\tneb_wx_act_overflow = 0;\n'
        '\t\t}\n'
        '\t}\n'
        '\tneb_wx_log ("set_write(%d) done wc=%d rwed=%d act=%d", writable, neb_wx_wc, neb_wx_rwed_n, neb_wx_act_n);\n'
        '\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '}\n'
        '\n'
        '/* [R251] 给 host 取指 fault 判断「mono 写窗口是否仍开着」：\n'
        '   R250 实测 per-thread TLS 在 mono_jit_init 多线程早期不配对 -> 页停留 RW\n'
        '   无 X, 不到 1s 裸崩; 故回退进程级窗口, 并把消乒乓改到 host 侧——\n'
        '   窗口开着时 host spin 等窗口自然关闭(mono disable_write 自己翻回 R-X),\n'
        '   绝不在写入中途强行翻回 R-X, 消除 RW/R-X 乒乓。 */\n'
        'int\n'
        'nebula_mono_wx_window_open (void)\n'
        '{\n'
        '\treturn (neb_wx_wc > 0 || neb_wx_rwed_n > 0) ? 1 : 0;\n'
        '}\n'
        '\n'
        '/* [R232] 窗口看门狗：enable/disable_write 不配对（编译中途异常、线程互等）\n'
        '   会让 wc>0 永不归零，窗口页停留 RW -> 执行线程取指 fault spin 永锁\n'
        '   （R231 真机：页 0x33355c000 停留 RW ≥10s，197 次同 pc fault 冻死）。\n'
        '   每 300ms 检查：wc>0 且距上次 set_write 活动 >3s -> 强制翻回 R-X + 清零\n'
        '   窗口状态，spin 线程恢复；写线程后续写由 host case-3 放行兜住(256/页)。\n'
        '   纯 mono 侧自包含，无跨模块符号。 */\n'
        'static double neb_wx_now_ms (void)\n'
        '{\n'
        '\tstruct timespec ts;\n'
        '\tclock_gettime (CLOCK_MONOTONIC, &ts);\n'
        '\treturn ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;\n'
        '}\n'
        '\n'
        'static void neb_wx_touch (void)\n'
        '{\n'
        '\tneb_wx_last_act_ms = (long) neb_wx_now_ms ();\n'
        '}\n'
        '\n'
        'static void *\n'
        'neb_wx_watchdog_main (void *arg)\n'
        '{\n'
        '\t(void)arg;\n'
        '\tfor (;;) {\n'
        '\t\tusleep (300000);\n'
        '\t\tpthread_mutex_lock (&neb_wx_mutex);\n'
        '\t\t/* [R234] 补 rwed_n>0：wc 已归零但 rwed 残留 RW 页同样必须翻回，\n'
        '\t\t   覆盖异常窗口关闭路径，避免页停留 RW 触发取指 fault。 */\n'
        '\t\tif ((neb_wx_wc > 0 || neb_wx_rwed_n > 0) && (long) neb_wx_now_ms () - neb_wx_last_act_ms > 3000) {\n'
        '\t\t\tneb_wx_log ("[R234] watchdog: wc=%d rwed=%d 卡窗>3s(act=%d) -> 强制翻回R-X (第%d次)", neb_wx_wc, neb_wx_rwed_n, neb_wx_act_n, ++neb_wx_force_close_n);\n'
        '\t\t\tif (neb_wx_rwed_n > 0) {\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_rwed_n; i++)\n'
        '\t\t\t\t\tneb_wx_flip_range (neb_wx_rwed_addr [i], neb_wx_rwed_len [i], 0);\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_act_n; i++)\n'
        '\t\t\t\t\tneb_wx_flip_range (neb_wx_act_addr [i], neb_wx_act_len [i], 0);\n'
        '\t\t\t} else {\n'
        '\t\t\t\tfor (int i = 0; i < neb_wx_nregions; i++) {\n'
        '\t\t\t\t\tif (!neb_wx_regions [i].active) continue;\n'
        '\t\t\t\t\tif (mprotect (neb_wx_regions [i].addr, neb_wx_regions [i].len, PROT_READ | PROT_EXEC) == 0)\n'
        '\t\t\t\t\t\tsys_icache_invalidate (neb_wx_regions [i].addr, neb_wx_regions [i].len);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t\tneb_wx_wc = 0;\n'
        '\t\t\tneb_wx_rwed_n = 0;\n'
        '\t\t\tneb_wx_act_n = 0;\n'
        '\t\t\tneb_wx_act_overflow = 0;\n'
        '\t\t\tneb_wx_touch ();\n'
        '\t\t}\n'
        '\t\tpthread_mutex_unlock (&neb_wx_mutex);\n'
        '\t}\n'
        '\treturn NULL;\n'
        '}\n'
        '\n'
        '/* [Nebula iOS] 给其它翻译单元留的日志口（如 mono-threads-posix.c 的屏障退化）：\n'
        '   一行备注落进 nebula_mono_mem.log，死前最后操作序列里能看到它。 */\n'
        'void\n'
        'nebula_memnote (const char *msg)\n'
        '{\n'
        '\tneb_wx_log ("%s", msg);\n'
        '}\n'
        '\n'
        '/* [Nebula iOS 第八轮] pjwp no-op 强符号兜底：真机实锤本机 dlsym 解析不到\n'
        '   pthread_jit_write_protect_np（wx-init toggle=n），任何 TU 残留引用一旦\n'
        '   走到 dyld 绑定即踩符号桩 SIGSEGV（signal 11 @ mono_jit_init 实锤）。\n'
        '   本 dylib 内定义强符号后，两级命名空间下所有引用优先绑定到此 no-op，\n'
        '   永不踩桩。codeman 主调用点已宏废除，此定义纯为链接兜底。 */\n'
        'void pthread_jit_write_protect_np (int enabled) { (void)enabled; }\n'
        '#endif /* __APPLE__ */\n'
        '\n')
    # 守卫只做短路改写（iOS 不编译 MAP_JIT 块）；wx_block（函数定义+全局变量）
    # 单独置于文件顶层最前，绝不能塞进 mono_valloc 函数体（否则函数定义嵌套报错 +
    # 内部调用的 register/unregister 对外不可见）。
    s2 = s.replace(_old_guard, _new_guard, 1)
    s2 = wx_block + s2

    # (b5) [Nebula iOS 第九轮] mmap 剥 EXEC——真机 b103e3a 定案：
    #      mmap 直接带 EXEC 的匿名页执行即被 codesigning monitor 秒杀（SIGKILL 无
    #      .ips，死点=mono_runtime_init 首次 mono_object_new 调 JIT trampoline）；
    #      而 mmap RW 起步 + mprotect 加 EXEC 的页执行 OK（host 冒烟路线 F 双循环
    #      实证）。两者走内核不同校验路径：mprotect-EXEC 走调试态豁免，mmap-EXEC
    #      被当静态代码段走签名校验。故 iOS 上 EXEC 一律剥离，mmap 成功后 mprotect
    #      加回。macOS 分支原样保留。
    _mmap_old = ('\tptr = mmap (addr, length, prot, mflags, -1, 0);\n'
                 '\tif (ptr == MAP_FAILED) {\n'
                 '\t\tint fd = open ("/dev/zero", O_RDONLY);\n'
                 '\t\tif (fd != -1) {\n'
                 '\t\t\tptr = mmap (addr, length, prot, mflags, fd, 0);\n'
                 '\t\t\tclose (fd);\n'
                 '\t\t}\n'
                 '\t}\n')
    _mmap_new = (
        '#if defined(TARGET_IOS)\n'
        '\t/* [Nebula iOS 第九/十一轮] mmap 剥 EXEC + 剥 MAP_JIT：\n'
        '\t   - mmap-EXEC 匿名页执行即被 codesigning monitor 秒杀（第九轮定案），\n'
        '\t     EXEC 剥离后 mmap，成功再 mprotect 加回（冒烟路线 F 实证可执行）；\n'
        '\t   - MAP_JIT 剥除（第十一轮）：真机冒烟实证 MAP_JIT mmap 必 EPERM\n'
        '\t     （无 JIT entitlement），带着只会 MAP_FAILED；防御上游任意块注入。 */\n'
        '\t{\n'
        '\t\tint _neb_prot_noexec = prot & ~PROT_EXEC;\n'
        '\t\tunsigned _neb_flags = mflags & ~MAP_JIT;\n'
        '\t\tptr = mmap (addr, length, _neb_prot_noexec, _neb_flags, -1, 0);\n'
        '\t\tif (ptr == MAP_FAILED) {\n'
        '\t\t\tint fd = open ("/dev/zero", O_RDONLY);\n'
        '\t\t\tif (fd != -1) {\n'
        '\t\t\t\tptr = mmap (addr, length, _neb_prot_noexec, _neb_flags, fd, 0);\n'
        '\t\t\t\tclose (fd);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tif (ptr != MAP_FAILED && (prot & PROT_EXEC)) {\n'
        '\t\t\tif (mprotect (ptr, length, prot) == 0) {\n'
        '\t\t\t\tneb_wx_log ("valloc EXEC re-add OK %p len=%zu prot=%d", ptr, length, prot);\n'
        '\t\t\t} else {\n'
        '\t\t\t\tneb_wx_log ("valloc EXEC re-add FAILED %p len=%zu errno=%d", ptr, length, errno);\n'
        '\t\t\t\tmunmap (ptr, length);\n'
        '\t\t\t\tptr = MAP_FAILED;\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '#else\n'
        + _mmap_old +
        '#endif\n')
    if s2.count(_mmap_old) != 1:
        print("    !! mono-mmap.c: mono_valloc mmap 锚点未唯一命中 (%d)" % s2.count(_mmap_old), file=sys.stderr)
        sys.exit(1)
    s2 = s2.replace(_mmap_old, _mmap_new, 1)
    print("    mono_valloc: iOS mmap 剥 EXEC + mprotect 加回（第九轮）")

    # mono_valloc 成功 → 登记（含 EXEC 请求的才登记；内核对 RWX 实际只给 rw-，
    # mono 随后的写入天然可行，执行交给 disable_write 翻 RX）
    _va_anchor = '\tEND_CRITICAL_SECTION;\n\n\tif (ptr == MAP_FAILED)\n\t\treturn NULL;'
    if s2.count(_va_anchor) != 1:
        print("    !! mono-mmap.c: mono_valloc 锚点未唯一命中 (%d)" % s2.count(_va_anchor), file=sys.stderr)
        sys.exit(1)
    _va_repl = (_va_anchor + '\n'
        '#if defined(__APPLE__)\n'
        '\tif (ptr != MAP_FAILED && (prot & PROT_EXEC)) {\n'
        '\t\tneb_wx_log ("valloc EXEC addr=%p len=%zu prot=%d flags=%d", ptr, length, prot, mflags);\n'
        '\t\tnebula_wx_register (ptr, length);   /* [Nebula iOS] JIT 页登记进翻转表 */\n'
        '\t} else if (ptr == MAP_FAILED && (prot & PROT_EXEC)) {\n'
        '\t\tneb_wx_log ("valloc EXEC FAILED len=%zu prot=%d errno=%d", length, prot, errno);\n'
        '\t}\n'
        '#endif')
    s2 = s2.replace(_va_anchor, _va_repl, 1)

    # mono_vfree → 注销（防地址复用后误翻数据页）
    _vf_old = ('mono_vfree (void *addr, size_t length, MonoMemAccountType type)\n'
               '{\n\tint res;\n\tBEGIN_CRITICAL_SECTION;')
    _vf_new = ('mono_vfree (void *addr, size_t length, MonoMemAccountType type)\n'
               '{\n\tint res;\n'
               '#if defined(__APPLE__)\n'
               '\tnebula_wx_unregister (addr, length);   /* [Nebula iOS] 注销翻转表 */\n'
               '#endif\n\tBEGIN_CRITICAL_SECTION;')
    if _vf_old not in s2:
        print("    !! mono-mmap.c: mono_vfree 锚点未命中", file=sys.stderr)
        sys.exit(1)
    s2 = s2.replace(_vf_old, _vf_new, 1)

    # mono_mprotect → 埋点（codeman 等绕过翻转表直接改保护位的路径全可见）
    _mp_old = '\treturn mprotect (addr, length, prot);\n}'
    if s2.count(_mp_old) != 1:
        print("    !! mono-mmap.c: mono_mprotect 锚点未唯一命中 (%d)" % s2.count(_mp_old), file=sys.stderr)
        sys.exit(1)
    _mp_new = ('\tint _r = mprotect (addr, length, prot);\n'
               '#if defined(__APPLE__)\n'
               '\t/* 调用方：返回地址经 dladdr 映射回 libmono 内偏移 + 函数名，无需离线符号化即可钉死调用者 */\n'
               '\tunsigned long _coff = 0; const char *_cfn = "?";\n'
               '\t{ Dl_info _di; void *_ra = __builtin_return_address (0);\n'
               '\t  if (_ra && dladdr (_ra, &_di)) { _coff = (unsigned long)((char *)_ra - (char *)_di.dli_fbase); if (_di.dli_sname) _cfn = _di.dli_sname; } }\n'
               '\tif (prot & PROT_EXEC) {\n'
               '\t\tint was = nebula_wx_ensure (addr, length);\n'
               '\t\tneb_wx_log ("mprotect-EXEC %p len=%zu prot_out=%d ret=%d errno=%d registered_before=%d caller=%s+0x%lx", addr, length, prot, _r, _r ? errno : 0, was, _cfn, _coff);\n'
               '\t} else {\n'
               '\t\tneb_wx_log ("mprotect %p len=%zu flags_in=%d prot_out=%d ret=%d errno=%d caller=%s+0x%lx", addr, length, flags, prot, _r, _r ? errno : 0, _cfn, _coff);\n'
               '\t\t/* [Nebula iOS 第十一轮] 写读探针：RW 翻转 ret=0 后立即实测可写性。\n'
               '\t   若下轮真机日志无 probeRW 行 → 死在这写页一步（mprotect 假成功/内核延迟效应）；\n'
               '\t   若 probeRW OK 出现 → 写页没问题，死点在之后（mono_jit_init 首次执行 JIT 代码）。 */\n'
               '\t\tif (_r == 0 && (prot & PROT_WRITE) && (prot & PROT_READ) && length <= 65536) {\n'
               '\t\t\tvolatile int *_pp = (volatile int *) addr;\n'
               '\t\t\tint _oldv = *_pp; *_pp = 0x4E45425A; int _rb = *_pp; *_pp = _oldv;\n'
               '\t\t\tneb_wx_log ("probeRW %p len=%zu OK rb=%d", addr, length, _rb == 0x4E45425A);\n'
               '\t\t}\n'
               '\t}\n'
               '#endif\n'
               '\treturn _r;\n}')
    s2 = s2.replace(_mp_old, _mp_new, 1)

    open(mm, 'w', encoding='utf-8').write(s2)
    print("    mono-mmap.c: MAP_JIT 短路 + 翻转表 + mprotect W^X 已注入")
else:
    print("    !! 找不到 mono-mmap.c", file=sys.stderr)
    sys.exit(1)

# (b4) [Nebula iOS] mono_memory_barrier_process_wide 退化——真机 2026-10-26 四轮
#      定案：mono_jit_init 首次 GC (sgen stop-the-world) 调用本函数，Apple 平台
#      原版 IPI 技巧（posix_memalign 助手页 → mprotect RW → 原子写脏 → mprotect
#      NONE）在此内核触发 codesigning monitor SIGKILL：
#      nebula_mono_mem.log 四轮恒定终于 "mprotect addr len=16384 flags_in=3
#      prot_out=3 ret=0"（iOS 16K 大页 = mono_pagesize()，正是本函数第一条
#      mprotect；第二条 mprotect NONE 从未出现；写脏页的原子写之前进程已被杀）。
#      host 冒烟路线 F 畅通证明 JIT 页翻转无罪，嫌疑只剩这条非 JIT 页保护游戏。
#      处理：iOS 上跳过页保护游戏，退化为 __sync_synchronize 全屏障。
#      代价：失去全核 IPI/TLB 冲刷（Apple 多核线程挂起顺序性 hack），若后续出现
#      GC 挂起竞态再评估。nebula_memnote 落日志便于确认走到了这里。
#      CACHE_VERSION 联动升版。
tp = os.path.join(mono, 'mono', 'utils', 'mono-threads-posix.c')
if os.path.exists(tp):
    s = open(tp, encoding='utf-8', errors='replace').read()
    _bw_anchor = 'mono_memory_barrier_process_wide (void)\n{\n\tint status;\n'
    if s.count(_bw_anchor) != 1:
        print("    !! mono-threads-posix.c: barrier 锚点未唯一命中 (%d)" % s.count(_bw_anchor), file=sys.stderr)
        sys.exit(1)
    _bw_new = (_bw_anchor +
        '\t/* [Nebula iOS] 真机 2026-10-26 定案：本函数的 Apple IPI 技巧（助手页\n'
        '\t   mprotect RW→写脏→NONE）在此内核被 codesigning monitor SIGKILL（五轮\n'
        '\t   复现，无 .ips，死点恒定在两条 mprotect 之间）。iOS 跳过页保护游戏，\n'
        '\t   退化为全屏障。详见 scripts/build_mono_ios.sh (b4)。\n'
        '\t   注意：本脚本只服务 iOS 交叉构建，此处【无条件】注入，不加宏守卫——\n'
        '\t   上一版用 TARGET_IOS/TARGET_OSX 守卫被证明整段编译剔除（真机无 barrier\n'
        '\t   日志、死点不变），mono 宏体系在自定义交叉构建下的定义不可靠。 */\n'
        '\t{\n'
        '\t\textern void nebula_memnote (const char *msg);\n'
        '\t\tnebula_memnote ("barrier: iOS fallback, page-trick skipped, sync only");\n'
        '\t\t__sync_synchronize ();\n'
        '\t\treturn;\n'
        '\t}\n')
    s = s.replace(_bw_anchor, _bw_new, 1)
    open(tp, 'w', encoding='utf-8').write(s)
    print("    mono-threads-posix.c: iOS 屏障退化已注入 (page-trick skipped)")
else:
    print("    !! 找不到 mono-threads-posix.c", file=sys.stderr)
    sys.exit(1)

# (d) iOS 链接：pthread_jit_write_protect_np 在 iOS SDK 的 libpthread.tbd 不导出该符号，
#     链接器报 undefined symbol。weak_import 声明只解决编译期；链接期必须显式
#     -Wl,-U 允许该符号在运行时由 dyld 从 libSystem（umbrella libpthread）解析
#     （iOS 14+ libpthread 实际导出，配 StikDebug/JIT entitlement 运行时可用）。
#     注意：add_library(monosgen-shared SHARED) 在文件里出现两次（Windows 分支 + iOS/macOS 分支），
#     find() 会命中第一个（Windows）导致加错目标。改用 iOS 分支里已生效的
#     add_linker_flag(-Wl,-hidden-licudata) 作为锚点（ICU flags 已证明该分支的 add_linker_flag 进链接命令）。

# (a4) [Nebula iOS 第十七轮 2026-10-28] 修正第十六轮的错误方案。
#   第十六轮误以为 mono_aot_only 是编译期宏（由 cmake -D 注入），用 -include 头
#   #define mono_aot_only 0 想切换编译期分支。实测：
#   1) mono_aot_only 是【运行时变量】（extern gboolean mono_aot_only;，无 #ifdef 保护），
#      #define 会把它变成 extern gboolean 0; → 编译报 "expected identifier" 直接挂；
#   2) 源码里 mono_aot_only 从未出现在任何 #if 中，根本不存在可切换的编译期分支。
#   真正的 rva 崩根因：iOS AOT 包（microsoft.netcore.app.runtime.mono.ios-arm64）把
#   System.Private.CoreLib 等程序集做成 AOT 预编译镜像，调用其方法时发射 rva 立即数，
#   PIE dylib + ASLR 下 dyld 无法对指令内立即数重定位 → ldr x17,[rva] 读未映射区 SIGSEGV。
#   正确修法（见下方 step[6/6] 与 host）：BCL 改用纯 IL 包（osx-arm64，零 AOT 模块），
#   运行时在 mono_jit_init 前 mono_jit_set_aot_only(0) 放行 JIT，让所有程序集由 JIT 从
#   IL 编译、走全指针引用（已为 ASLR 打过补丁），从根上消除 rva 问题。
#   本段只保留 iOS 必需的链接修复：允许 _pthread_jit_write_protect_np 运行时解析。
mini_cmake = os.path.join(mono, 'mono', 'mini', 'CMakeLists.txt')
if os.path.exists(mini_cmake):
    s = open(mini_cmake, encoding='utf-8', errors='replace').read()
    anchor = 'add_linker_flag(-Wl,-hidden-licudata)'
    idx = s.find(anchor)
    if idx >= 0:
        ins = ('\n'
               '# [Nebula iOS] 允许 _pthread_jit_write_protect_np 运行时解析（iOS SDK 不导出该符号）\n'
               'add_linker_flag(-Wl,-U,_pthread_jit_write_protect_np)\n')
        nl = s.find('\n', idx)
        s = s[:nl+1] + ins + s[nl+1:]
        open(mini_cmake, 'w', encoding='utf-8').write(s)
        print("    mono/mini/CMakeLists.txt: iOS 分支加 add_linker_flag(-Wl,-U,_pthread_jit_write_protect_np)")
    else:
        print("    !! 找不到 add_linker_flag(-Wl,-hidden-licudata) 锚点（iOS 分支可能已改结构）", file=sys.stderr)
else:
    print("    !! 找不到 mono/mini/CMakeLists.txt", file=sys.stderr)
PY
  echo "    [JIT] DISABLE_JIT 已放出 + W^X 走路线 F（每页 mprotect 翻转，host 冒烟实证畅通）"
else
  echo "    MONO_IOS_JIT 未开启，保留标准 DISABLE_JIT 构建（standard 安全）"
fi

echo "=== [3.7/5] R91: 元数据损坏兜底（列宽非法不再 g_assert_not_reached 崩）===
# [R91 更正] 之前认定的根因（169 个 DLL 缺失 256 字节 size_bitfield / 表布局损坏）
#   是【误判】：tools/scan_metadata_integrity.py 把 mono 表结构写错了（表 35 AssemblyRef
#   少算 12 字节/行、表 38/39/40/42 全错、漏掉 30/31/33/34/36/37、HasCustomAttribute
#   目标表多写）。用 mono 8.0 真实 TableSchemas 重算后 169 个 DLL 全部合法、零损坏。
#   且 ECMA-335 的 #~ 流里根本不存在「256 字节 size_bitfield」——size_bitfield 是 mono
#   在内存里由 mono_metadata_compute_size() 从内置 TableSchemas 算出来的，不存于文件。
#   所以「给 DLL 插入 256 字节」既无效又会把合法元数据改坏，该方案作废。
# R90 兜底仍然必要（真机可能加载设备端 out-of-date 的旧 interop dll），但 R90 自身有两处 bug：
#   ① get_marshal_info 守卫写成 `_nw == 0 || _nw > 4`，而 mono_metadata_table_size 宏值域
#      恒为 1/2/4（=((bf>>(col*2))&3)+1），条件永远为假 -> 死代码，告警永远打不出来。
#      真正的非法值是 3（2bit 编码为 2）。
#   ② 只兜底了 decode_row_col_raw，decode_row_raw 里同样的 g_assert_not_reached 没覆盖。
# R91 加第 ③ 层【源头校正】：compute_size 生成 size_bitfield 后，把所有非法的 2bit 编码
#   夹到合法值，一处修复覆盖全部 decode 调用点，而不是逐个打补丁。"
# 真机 R89 崩点（nebula_host.txt）：Harmony 给游戏类型(EndGameManager)打补丁 ->
# Il2CppClassPointerStore<T>.cctor -> il2cpp_class_from_name -> 宿主 JIT 编译某方法 ->
# mono_marshal_get_native_wrapper -> mono_method_get_marshal_info -> mono_metadata_get_marshal_info
# -> mono_metadata_decode_row_col_raw.cold.2(g_assert_not_reached) 直接 SIGSEGV。
# 根因：被 JIT 的方法所属 assembly 的 FieldMarshal(0x0D) 表列宽非法（元数据损坏 /
# 堆尺寸错位 / 表行列布局算错），decode_row_col_raw 解 NativeType 列宽不是 1/2/4 就 assert。
# 这套程序集多为 Il2CppInterop 运行时生成 / Cecil 重写产物，元数据不完美是常态。
# 修法：
#   (1) 全局兜底：decode_row_col_raw 列宽非法(default) 由 g_assert_not_reached() 改 return 0，
#       不崩、不野指针（switch 在 n 非法时直接 return 0 不读 data）。
#   (2) 定向诊断：get_marshal_info 在 NativeType 列宽非法时先告警打出 image 名再 return NULL
#       （=该字段无封送信息），既能定位是哪个程序集损坏，又不崩。
F="$WORK/runtime/src/mono/mono/metadata/metadata.c"
[ -f "$F" ] || { echo "!! 找不到 $F" >&2; exit 1; }
python3 - "$F" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding='utf-8', errors='replace').read()
T = "\t"

# ---------- (0)【R91 源头校正】compute_size 写 size_bitfield 前，夹掉非法列宽编码 ----------
# mono_metadata_table_size(bf,col) = ((bf >> (col*2)) & 3) + 1，值域恒为 1/2/3/4。
# compute_size 只写 (field_size-1) ∈ {0,1,3}（对应列宽 1/2/4）。若某列出现编码 2，
# 解码得 n=3，decode_row* 的 switch 落 default -> g_assert_not_reached 直接崩。
# 在源头把编码 2 夹成 1(=2 字节)，一处修复覆盖全部 decode 调用点，并打出表号+image 名。
old0 = (T+"*result_bitfield = (i << 24) | bitfield;\n"+T+"return size;\n}")
assert old0 in s, "compute_size 结尾未匹配（mono 源码可能已改结构）"
new0 = (T+"/* [Nebula iOS R91] 源头校正：非法列宽编码(2)夹成合法值，杜绝 decode_row* 崩 */\n"
        +T+"{\n"
        +T+T+"guint32 _bf = bitfield;\n"
        +T+T+"for (int _c = 0; _c < 12; _c++) {\n"
        +T+T+T+"if (((_bf >> (_c * 2)) & 3) == 2) {\n"
        +T+T+T+T+'g_warning ("[Nebula] 表 %d 列 %d 列宽编码非法(n=3)，已夹为 2 字节 (image=%s)", tableindex, _c, meta->name ? meta->name : "?");\n'
        +T+T+T+T+"_bf = (_bf & ~(3u << (_c * 2))) | (1u << (_c * 2));\n"
        +T+T+T+"}\n"
        +T+T+"}\n"
        +T+T+"bitfield = _bf;\n"
        +T+"}\n"
        +T+"*result_bitfield = (i << 24) | bitfield;\n"
        +T+"return size;\n}")
s = s.replace(old0, new0, 1)

# ---------- (1) decode_row_col_raw 的 default：g_assert_not_reached() -> return 0 ----------
old1 = (T+"switch (n) {\n"+T+"case 1:\n"+T+T+"return *data;\n"
        +T+"case 2:\n"+T+T+"return read16 (data);\n"
        +T+"case 4:\n"+T+T+"return read32 (data);\n"
        +T+"default:\n"+T+T+"g_assert_not_reached ();\n"+T+"}")
assert old1 in s, "decode_row_col_raw switch 未匹配"
new1 = (T+"switch (n) {\n"+T+"case 1:\n"+T+T+"return *data;\n"
        +T+"case 2:\n"+T+T+"return read16 (data);\n"
        +T+"case 4:\n"+T+T+"return read32 (data);\n"
        +T+"default:\n"+T+T+"/* [Nebula iOS R91] 列宽非法=元数据损坏，按 0 处理而非崩 */\n"
        +T+T+"return 0;\n"+T+"}")
s = s.replace(old1, new1, 1)

# ---------- (1b)【R91 新增】decode_row_raw 里同样的 g_assert_not_reached 也要兜底 ----------
# R90 只改了 decode_row_col_raw，漏了这个批量解码函数；n=3 时 data += 3 还会错位。
old1b = (T+T+"switch (n){\n"+T+T+"case 1:\n"+T+T+T+"res [i] = *data; break;\n"
         +T+T+"case 2:\n"+T+T+T+"res [i] = read16 (data); break;\n"
         +T+T+"case 4:\n"+T+T+T+"res [i] = read32 (data); break;\n"
         +T+T+"default:\n"+T+T+T+"g_assert_not_reached ();\n"+T+T+"}")
assert old1b in s, "decode_row_raw switch 未匹配"
new1b = (T+T+"switch (n){\n"+T+T+"case 1:\n"+T+T+T+"res [i] = *data; break;\n"
         +T+T+"case 2:\n"+T+T+T+"res [i] = read16 (data); break;\n"
         +T+T+"case 4:\n"+T+T+T+"res [i] = read32 (data); break;\n"
         +T+T+"default:\n"+T+T+T+"/* [Nebula iOS R91] 列宽非法，按 2 字节 0 处理，避免崩与指针错位 */\n"
         +T+T+T+"n = 2; res [i] = 0; break;\n"+T+T+"}")
s = s.replace(old1b, new1b, 1)

# ---------- (2) get_marshal_info 定向诊断，修正恒假条件 ----------
# 旧条件 `_nw == 0 || _nw > 4` 永远不成立（宏值域 1..4）。真正的非法值是 3。
old2 = (T+"return mono_metadata_blob_heap (meta, mono_metadata_decode_row_col (tdef, loc.result, MONO_FIELD_MARSHAL_NATIVE_TYPE));\n"
        +"}\n\nMonoMethod*")
assert old2 in s, "get_marshal_info return 未匹配"
new2 = (T+"{\n"+T+T+"guint32 _nw = mono_metadata_table_size (tdef->size_bitfield, MONO_FIELD_MARSHAL_NATIVE_TYPE);\n"
        +T+T+"/* [Nebula iOS R92] 源头守卫：FieldMarshal.NativeType 是 blob 列，合法宽度只可能是 2 或 4。\n"
        +T+T+"   若被运行时重写/污染成其它值（如编码 2 -> 宽度 3），decode 会 g_assert_not_reached 崩。\n"
        +T+T+"   这里在解码前先拦下，告警打出 image 名再 return NULL（=该字段无封送信息），\n"
        +T+T+"   不依赖 decode_row_col_raw 改 switch 是否生效，双保险。 */\n"
        +T+T+"if (_nw != 2 && _nw != 4) {\n"
        +T+T+T+'g_warning ("[Nebula] FieldMarshal.NativeType 列宽非法(%u)，跳该 marshal 信息(image=%s)", _nw, meta->name ? meta->name : "?");\n'
        +T+T+T+"return NULL;\n"+T+T+"}\n"+T+"}\n"
        +old2)
s = s.replace(old2, new2, 1)

open(p, 'w', encoding='utf-8').write(s)
print("    R92 补丁已应用：compute_size 源头校正 + decode_row_col_raw/decode_row_raw 双兜底 + get_marshal_info 源头守卫(宽度非2/4即跳)")
PY

echo "=== [3.8/5] R94: loader.c 元数据损坏兜底（g_assert(tp) 改 NULL 安全跳过）==="
# R93 真机 nebula_host.txt 复盘：崩点根本不在 mono_metadata_decode_row_col_raw，而在
# loader.c 的 mono_method_get_marshal_info：它为标注 HAS_FIELD_MARSHAL 的参数调
# mono_metadata_get_marshal_info，原版随后 g_assert(tp)——只要 tp 为 NULL（该 param 的
# FieldMarshal 表无匹配行 / 块越界 / EnC 路径）就 SIGSEGV。R90/R91/R92 全改在 metadata.c
# 的 decode 层，从未碰这个 g_assert。某参数元数据损坏（Il2CppInterop/Cecil 重写程序集）
# 标注了 HAS_FIELD_MARSHAL 却取不到合法 marshal 信息时，原版必崩。
# 修法：tp 为 NULL 时告警打出 image 名 + param 序号，跳过该参数（mspecs 保持 NULL），不崩。
F="$WORK/runtime/src/mono/mono/metadata/loader.c"
[ -f "$F" ] || { echo "!! 找不到 $F" >&2; exit 1; }
python3 - "$F" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding='utf-8', errors='replace').read()
T = "\t"

# mono_method_get_marshal_info 里：param 标注 HAS_FIELD_MARSHAL 时取 marshal 信息，原版 g_assert(tp) 崩
old3 = (T*4 + "tp = mono_metadata_get_marshal_info (klass_image, i - 1, FALSE);\n"
        + T*4 + "g_assert (tp);\n"
        + T*4 + "mspecs [cols [MONO_PARAM_SEQUENCE]]= mono_metadata_parse_marshal_spec (klass_image, tp);\n")
assert old3 in s, "loader.c g_assert(tp) 块未匹配（mono 源码可能已改结构）"
new3 = (T*4 + "tp = mono_metadata_get_marshal_info (klass_image, i - 1, FALSE);\n"
        + T*4 + "/* [Nebula iOS R94] 元数据损坏兜底：param 标注 HAS_FIELD_MARSHAL 但 FieldMarshal\n"
        + T*4 + "   表无匹配行/块越界导致 mono_metadata_get_marshal_info 返回 NULL 时，原版\n"
        + T*4 + "   g_assert(tp) 直接 SIGSEGV（R93 真机：EndGameManager:.cctor -> il2cpp_class_from_name\n"
        + T*4 + "   -> mono_marshal_get_native_wrapper -> mono_method_get_marshal_info -> g_assert(tp)）。\n"
        + T*4 + "   改为跳过该参数(mspecs 保持 NULL)不崩，由 Il2CppInterop/Cecil 重写程序集元数据损坏触发。 */\n"
        + T*4 + "if (!tp) {\n"
        + T*4 + T + 'g_warning ("[Nebula] param %d 标注 HAS_FIELD_MARSHAL 但 marshal 信息 NULL(元数据损坏)，跳该参数(image=%s)", (int)(i-1), klass_image->name ? klass_image->name : "?");\n'
        + T*4 + T + "continue;\n"
        + T*4 + "}\n"
        + T*4 + "mspecs [cols [MONO_PARAM_SEQUENCE]]= mono_metadata_parse_marshal_spec (klass_image, tp);\n")
s = s.replace(old3, new3, 1)
open(p, 'w', encoding='utf-8').write(s)
print("    R94 补丁已应用：loader.c mono_method_get_marshal_info 的 g_assert(tp) 改 NULL 安全跳过")
PY

echo "=== [3.9/5] R115: object.c class_init cctor name print (forensics + InjectorHelpers diag) ==="
# R114 BUILD=0d0d67428e: heartbeat mute worked but mono still writes no managed stack. native chain:
#   FieldInfo.GetValueInternal -> class_init_full -> RunClassConstructor -> class_init_full
#   -> JIT native code (UnityFramework 0x11639bd4c) -> SIGSEGV, at Harmony.PatchAll patch #156 (seq=160 ok=155).
# Missing only WHICH class cctor. Instead of betting on crash dump, print the class name directly at
# mono_runtime_class_init_full entry via fprintf(stderr)+fflush. mono is built from source so this is 100% in the binary.
# R118: 真机 5236cb9c 证明 g_warning 被 iOS 的 GLib log handler 吞掉(cctor-init 0 条但 SIGSEGV 用 fprintf 能进日志)，
#        改用 fprintf(stderr) 直写，确保崩溃前最后一条 cctor-init = 元凶类一定可见。
# The last [Nebula][cctor-init] before crash = culprit patch class.
# Also covers InjectorHelpers..cctor() (Il2CppInterop module lookup fail chain) -> one run tests both.
F="$WORK/runtime/src/mono/mono/metadata/object.c"
[ -f "$F" ] || { echo "!! $F not found" >&2; exit 1; }
python3 - "$F" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding='utf-8', errors='replace').read()
T = "\t"
old = ("mono_runtime_class_init_full (MonoVTable *vtable, MonoError *error)\n"
       "{\n"
       +T+"MONO_REQ_GC_UNSAFE_MODE;\n"
       "\n"
       +T+"error_init (error);\n"
       "\n"
       +T+"if (vtable->initialized)\n"
       +T+T+"return TRUE;\n"
       "\n"
       +T+"MonoClass *klass = vtable->klass;\n")
assert old in s, "object.c anchor not matched"
new = ("mono_runtime_class_init_full (MonoVTable *vtable, MonoError *error)\n"
       "{\n"
       +T+"MONO_REQ_GC_UNSAFE_MODE;\n"
       "\n"
       +T+"error_init (error);\n"
       "\n"
       +T+"if (vtable->initialized)\n"
       +T+T+"return TRUE;\n"
       "\n"
       +T+"MonoClass *klass = vtable->klass;\n"
       +T+"/* [Nebula iOS R115] cctor forensics: print image + full name on every class init.\n"
       +T+"   Last [Nebula][cctor-init] before crash = culprit patch class.\n"
       +T+"   Skip only corelib (mscorlib/System.Private.CoreLib.dll) to cut noise;\n"
       +T+"   keep System.* because InjectorHelpers/Linq live in System.* assemblies. */\n"
       +T+"{\n"
       +T+T+"MonoImage *_ci = m_class_get_image (klass);\n"
       +T+T+"const char *_img = _ci ? _ci->name : \"?\";\n"
       +T+T+"int _skip = _img && (!strcmp (_img, \"System.Private.CoreLib.dll\") || !strcmp (_img, \"mscorlib.dll\"));\n"
       # [R303] 加载提速：cctor-init 每次 fprintf+fflush 落盘，真机一次启动 13017 行/4MB。
       #   加载链已通，默认静音；定位新问题时设 NEBULA_CCTOR_LOG=1 一键恢复全量。
       +T+T+'static int _r303_clog = -1; if (_r303_clog < 0) { const char *_e = getenv ("NEBULA_CCTOR_LOG"); _r303_clog = (_e && !strcmp (_e, "1")) ? 1 : 0; }\n'
       +T+T+"if (!_skip && _r303_clog) {\n"
       +T+T+T+'fprintf (stderr, "[Nebula][cctor-init] image=%s class=%s.%s\\n", _img, m_class_get_name_space (klass) ? m_class_get_name_space (klass) : "", m_class_get_name (klass) ? m_class_get_name (klass) : "?"); fflush (stderr);\n'
       +T+T+"}\n"
       +T+"}\n"
       # [R197] 坏链类二次拦截：DEFER 只拦 icall.c RunClassConstructor（托管显式调用），
       # 拦不住 JIT 内部 newobj/静态字段访问直接调本函数。R195 真机铁证：放行 String 后
       # Il2CppSystem.Object(15次)/UnityEngine.Object(94次)/Il2CppSystem.Type(168次) cctor
       # 反复失败重试=活锁，并拉出 Il2CppInteropDetour brk#1 坏链。这3类 cctor 只碰 metadata，
       # 在 R193 全 DEFER 下本就不执行且 seq=160 跑满，故这里直接标记 initialized 跳过，
       # 既堵住 JIT 内部路径又不破坏 String pointer 补齐。纯类名判断跨版本通用。
       +T+"{\n"
       +T+T+'const char *_r198_skip = getenv ("NEBULA_CCTOR_SKIP_BAD");\n'
       +T+T+'int _r198_skip_on = (!_r198_skip || strcmp (_r198_skip, "0") != 0); /* 默认开 */\n'
       +T+T+"if (_r198_skip_on) {\n"
       +T+T+T+'const char *_r197ns = m_class_get_name_space (klass) ? m_class_get_name_space (klass) : "";\n'
       +T+T+T+'const char *_r197cn = m_class_get_name (klass) ? m_class_get_name (klass) : "";\n'
       +T+T+T+"int _r197_bad = 0;\n"
       +T+T+T+'/* [R301] UnityEngine.Object 不再 SKIP：R300 真机证实 86 个 NativeMethodInfoPtr_*\n'
       +T+T+T+'   回填后 op_Inequality 仍 NRE——cctor 还负责 NativeClassPtr +\n'
       +T+T+T+'   il2cpp_runtime_class_init(native UnityEngine.Object) + 4 个 NativeFieldInfoPtr_*，\n'
       +T+T+T+'   缺 native 类初始化导致 AOT op_Inequality 抛 NRE。R207 拆坏 hook 环、R205 修 image\n'
       +T+T+T+'   映射、R208 放开 Il2CppSystem.Type 已真机证伪活锁前提，故恢复原样执行 cctor。 */\n'
       +T+T+T+'if (!strcmp (_r197ns, "Il2CppSystem") && !strcmp (_r197cn, "Object")) _r197_bad = 1;\n'
       +T+T+T+'/* [R208] Il2CppSystem.Type 移出 SKIP: R207拆坏hook环+R205修image映射后活锁前提已消失;\n'
       +T+T+T+'   继续SKIP会使其 NativeClassPtr=0 -> Il2CppReferenceArray<Type>断言崩。放开执行设指针。 */\n'
       +T+T+T+"if (_r197_bad) {\n"
       +T+T+T+'fprintf (stderr, "[Nebula][R197] SKIP bad-chain cctor %s.%s\\n", _r197ns, _r197cn); fflush (stderr);\n'
       # [R300] 跳过前由本文件 self-contained C 回填 UnityEngine.Object 全部
       # NativeMethodInfoPtr_*，避免 R299 托管 IL 首次 JIT 触发 iOS W^X SIGBUS。
       +T+T+T+'if (!strcmp (_r197ns, "UnityEngine") && !strcmp (_r197cn, "Object")) {\n'
       +T+T+T+T+"nebula_r300_backfill_object (klass);\n"
       +T+T+T+"}\n"
       +T+T+T+"vtable->initialized = TRUE;\n"
       +T+T+T+"return TRUE;\n"
       +T+T+T+"}\n"
       +T+T+"}\n"
       +T+"}\n")
s = s.replace(old, new, 1)

# [R300] self-contained C 回填：编进 libmonosgen 自身，不引用宿主 dylib 符号。
# R197 SKIP UnityEngine.Object cctor 时直接回填全部 NativeMethodInfoPtr_*；
# 避开 R299 托管 IL 首次 JIT 新代码页触发的 iOS W^X SIGBUS。
if '#include <dlfcn.h>' not in s:
    if '#include <config.h>' in s:
        s = s.replace('#include <config.h>',
                      '#include <config.h>\n#include <dlfcn.h>\n#include <mach/mach.h>', 1)
    else:
        s = '#include <dlfcn.h>\n#include <mach/mach.h>\n' + s
_r300_fn = r'''
/* [R300] R197 SKIP UnityEngine.Object cctor 后，在本编译单元内一次性回填
   Mono 侧全部 NativeMethodInfoPtr_* 静态字段。零宿主符号依赖、零新 JIT 页、
   不重启坏链 cctor、不动 UnityFramework。 */
#define R300_LOG(...) do { fprintf (stderr, "[R300] " __VA_ARGS__); fflush (stderr); } while (0)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int r300_readable (const void *p)
{
    if (!p) return 0;
    unsigned char probe[16];
    vm_size_t out = 0;
    return vm_read_overwrite (mach_task_self (), (vm_address_t)(uintptr_t)p,
                              sizeof (probe), (vm_address_t)probe, &out) == KERN_SUCCESS
           && out == sizeof (probe);
}
static void nebula_r300_backfill_object (MonoClass *klass)
{
    static int done = 0;
    if (done || !klass) return;
    done = 1;

    typedef const void *(*fn_domain_get) (void);
    typedef void *(*fn_domain_get_assemblies) (const void *, int *);
    typedef const void *(*fn_assembly_get_image) (const void *);
    typedef const void *(*fn_class_from_name) (const void *, const char *, const char *);
    typedef const void *(*fn_by_name) (const void *, const char *, int);
    typedef const void *(*fn_get_methods) (const void *, void **);
    typedef const char *(*fn_method_name) (const void *);
    typedef int (*fn_method_argc) (const void *);
    static fn_domain_get p_domain = NULL;
    static fn_domain_get_assemblies p_assemblies = NULL;
    static fn_assembly_get_image p_image = NULL;
    static fn_class_from_name p_class = NULL;
    static fn_by_name p_byname = NULL;
    static fn_get_methods p_methods = NULL;
    static fn_method_name p_mname = NULL;
    static fn_method_argc p_margc = NULL;
    static int ready = 0;
    if (!ready) {
        p_domain     = (fn_domain_get)dlsym (RTLD_DEFAULT, "il2cpp_domain_get");
        p_assemblies = (fn_domain_get_assemblies)dlsym (RTLD_DEFAULT, "il2cpp_domain_get_assemblies");
        p_image      = (fn_assembly_get_image)dlsym (RTLD_DEFAULT, "il2cpp_assembly_get_image");
        p_class      = (fn_class_from_name)dlsym (RTLD_DEFAULT, "il2cpp_class_from_name");
        p_byname     = (fn_by_name)dlsym (RTLD_DEFAULT, "il2cpp_class_get_method_from_name");
        p_methods    = (fn_get_methods)dlsym (RTLD_DEFAULT, "il2cpp_class_get_methods");
        p_mname      = (fn_method_name)dlsym (RTLD_DEFAULT, "il2cpp_method_get_name");
        p_margc      = (fn_method_argc)dlsym (RTLD_DEFAULT, "il2cpp_method_get_param_count");
        ready = 1;
        R300_LOG ("il2cpp symbols domain=%p assemblies=%p image=%p class=%p byname=%p methods=%p mname=%p margc=%p\n",
                  (void *)p_domain, (void *)p_assemblies, (void *)p_image,
                  (void *)p_class, (void *)p_byname, (void *)p_methods,
                  (void *)p_mname, (void *)p_margc);
    }
    if (!p_domain || !p_assemblies || !p_image || !p_class || !p_byname) {
        R300_LOG ("symbol missing, backfill skipped\n");
        return;
    }
    const void *domain = p_domain ();
    int acount = 0;
    void **assemblies = domain ? p_assemblies (domain, &acount) : NULL;
    const void *nklass = NULL;
    if (assemblies) {
        for (int i = 0; i < acount && !nklass; i++) {
            const void *img = assemblies[i] ? p_image (assemblies[i]) : NULL;
            if (!img) continue;
            const void *c = p_class (img, "UnityEngine", "Object");
            if (c) {
                const void *m = p_byname (c, "op_Inequality", 2);
                if (m && r300_readable (m) && r300_readable (*(const void * const *)((const char *)m + 0)))
                    nklass = c;
            }
        }
    }
    if (!nklass) {
        R300_LOG ("native UnityEngine.Object not found (assemblies=%d)\n", acount);
        return;
    }
    R300_LOG ("native UnityEngine.Object=%p assemblies=%d\n", nklass, acount);

    struct r300_m { char name[96]; int argc; const void *info; };
    static struct r300_m tbl[512];
    int tcount = 0;
    if (p_methods && p_mname && p_margc) {
        void *miter = NULL;
        const void *m;
        while ((m = p_methods (nklass, &miter)) != NULL && tcount < 512) {
            if (!r300_readable (m)) continue;
            if (!r300_readable (*(const void * const *)((const char *)m + 0))) continue;
            const char *nm = p_mname (m);
            if (!nm || strlen (nm) >= sizeof (tbl[0].name)) continue;
            strcpy (tbl[tcount].name, nm);
            tbl[tcount].argc = p_margc (m);
            tbl[tcount].info = m;
            tcount++;
        }
    }
    R300_LOG ("native bound method table tcount=%d\n", tcount);

    static const char *const marks[] = {
        "_Public_", "_Private_", "_Internal_", "_Protected_",
        "_FamORAssem_", "_FamAndAssem_", "_Assembly_", "_Fam_", NULL
    };
    void *iter = NULL;
    MonoClassField *field;
    int total = 0, ok = 0, miss = 0;
    while ((field = mono_class_get_fields (klass, &iter)) != NULL) {
        const char *fn = mono_field_get_name (field);
        if (!fn || strncmp (fn, "NativeMethodInfoPtr_", 20) != 0) continue;
        total++;
        const char *mn = fn + 20;
        const char *end = NULL;
        for (int k = 0; marks[k]; k++) {
            const char *p = strstr (mn, marks[k]);
            if (p && (!end || p < end)) end = p;
        }
        if (!end || end == mn || (size_t)(end - mn) >= 128) { miss++; continue; }
        char mname[128];
        size_t mlen = (size_t)(end - mn);
        memcpy (mname, mn, mlen);
        mname[mlen] = '\0';

        int ov = -1;
        {
            const char *tail = strrchr (fn, '_');
            if (tail && tail[1]) {
                int allnum = 1;
                for (const char *q = tail + 1; *q; q++)
                    if (*q < '0' || *q > '9') { allnum = 0; break; }
                if (allnum) ov = atoi (tail + 1);
            }
        }
        const void *best = NULL;
        if (ov >= 0 && tcount > 0) {
            int seen = 0;
            for (int i = 0; i < tcount && !best; i++) {
                if (strcmp (tbl[i].name, mname) != 0) continue;
                if (seen == ov) best = tbl[i].info;
                seen++;
            }
        }
        if (!best) {
            for (int a = 0; a <= 8 && !best; a++) {
                const void *f = p_byname (nklass, mname, a);
                if (!f || !r300_readable (f)) continue;
                if (r300_readable (*(const void * const *)((const char *)f + 0))) best = f;
            }
        }
        if (best) {
            mono_field_set_value (NULL, field, (void *)&best);
            ok++;
        } else {
            miss++;
            R300_LOG ("unresolved %s (method=%s ov=%d)\n", fn, mname, ov);
        }
    }
    R300_LOG ("backfill UnityEngine.Object: fields=%d ok=%d miss=%d\n", total, ok, miss);
}
#pragma clang diagnostic pop
'''
_anchor = "gboolean\nmono_runtime_class_init_full (MonoVTable *vtable, MonoError *error)"
assert _anchor in s, "R300 anchor missing"
s = s.replace(_anchor, _r300_fn + "\n" + _anchor, 1)
open(p,'w',encoding='utf-8').write(s)
print("    R115/R300 patch applied: cctor-init + R197 skip + self-contained R300 backfill")
PY

echo "=== [3.9b/5] R119: icall.c RunClassConstructor -> DEFER (确定性根治 cctor JIT SIGSEGV) ==="
# 崩链(native 栈实证): FieldInfo.GetValueInternal -> class_init_full(类A) ->
#   Helpers.RunStaticConstructor (NOS 唯一 icall 调用方) -> RunClassConstructor ->
#     class_init_full(类B) -> JIT code(UnityFramework) -> SIGSEGV.
# R114 证明调毫秒无效(时序竞态); R115/R118 只做取证.
# R119 根治: NOS 的 RunStaticConstructor 是 iOS 上 RunClassConstructor 的唯一调用者,
#   而它强制初始化的类B cctor 在 PatchAll 时刻访问尚未注册的 il2cpp 类型 -> JIT 崩.
#   这里不执行 cctor 且不标记 initialized: CLR 会在该类首次真正被访问(读静态字段/
#   newobj)时经正常 class_init 路径触发 cctor —— 那时 il2cpp 类型已注册完,不再崩.
#   语义等价(RunClassConstructor 本就只保证"使用前已初始化"),功能保留,确定性消竞态,
#   不依赖类名(5 个调用方全是 GetTypes() 运行时枚举,类名无法静态预判).
#   BepInEx 核心 / 正常 cctor 都不走这条 icall,影响面仅限 NOS 强制初始化这一个点.
F="$WORK/runtime/src/mono/mono/metadata/icall.c"
[ -f "$F" ] || { echo "!! $F not found" >&2; exit 1; }
python3 - "$F" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding='utf-8', errors='replace').read()
T = "\t"
old = (T+"vtable = mono_class_vtable_checked (klass, error);\n"
       +T+"return_if_nok (error);\n"
       +"\n"
       +T+"/* This will call the type constructor */\n"
       +T+"mono_runtime_class_init_full (vtable, error);\n")
assert old in s, "icall.c RunClassConstructor anchor not matched"
new = (T+"vtable = mono_class_vtable_checked (klass, error);\n"
       +T+"return_if_nok (error);\n"
       +"\n"
       +T+"/* [Nebula iOS R129] R128 regression fix: un-deferring ALL system classes let\n"
       +T+"   generic interop cctor (AsyncOperationHandle`1 / UnityAction`2 /\n"
       +T+"   Il2CppClassPointerStore`1) run MakeGenericType+get_TypeHandle ->\n"
       +T+"   Il2CppObjectBaseToPtrNotNull(null) -> HarmonyException -> PatchAll aborted\n"
       +T+"   at seq=35 (R128 real device). R127 full-DEFER reached seq=160. Fix:\n"
       +T+"   DEFER game assembly AND any generic class (name contains backtick);\n"
       +T+"   only NON-generic system classes run cctor so Scene/SceneManager/GameObject\n"
       +T+"   NativeClassPtr get set (fixes R127 Scene.NativeClassPtr==0 handle SIGSEGV). */\n"
       +T+"{\n"
       +T+T+"MonoImage *_r119img = m_class_get_image (klass);\n"
       +T+T+'const char *_r130cname = m_class_get_name (klass) ? m_class_get_name (klass) : "";\n'
       +T+T+'const char *_r130cns = m_class_get_name_space (klass) ? m_class_get_name_space (klass) : "";\n'
       +T+T+"/* R130: DEFER ALL cctor (R127 full-DEFER keeps Harmony detour healthy, seq=160).\n"
       +T+T+"   Whitelist ONLY pure-native Scene pipeline classes whose cctor just does\n"
       +T+T+"   GetIl2CppClass/GetIl2CppField/GetIl2CppMethodByToken + runtime_class_init\n"
       +T+T+"   (NO MakeGenericType/get_TypeHandle/internal_from_handle bad chain), so\n"
       +T+T+"   Scene.NativeClassPtr/SceneManager/LoadSceneMode get set for sceneLoaded.\n"
       +T+T+"   R129 wrongly let 134 non-generic system classes run cctor -> polluted\n"
       +T+T+"   Il2CppSystem.Type metadata -> Harmony detour il2cpp_class_value_size\n"
       +T+T+"   got wild class -> SIGSEGV at seq=35. */\n"
       +T+T+'int _r130_ns = (_r130cns && !strcmp (_r130cns, "UnityEngine.SceneManagement"));\n'
       +T+T+"/* [R205] 治本：取消 R119 全局 DEFER（假加载根源——所有 interop 类 NativeClassPtr=0）。\n"
       +T+T+"   R119 上 DEFER 的三个前提已被 R99b 信号闸门(类型已注册)/R200 匿名页(代码页可写)\n"
       +T+T+"   /R122-125 null 守卫 全部解决；R203/R204 给 0 指针打补丁越补越早崩(seq=8)。\n"
       +T+T+"   现改为默认【全放行 cctor】恢复 PC 语义，让类型系统完整初始化(正常加载)。\n"
       +T+T+"   仅对 R128/R129/R195 实证会崩的坏链类保留 DEFER 兜底(MakeGenericType/\n"
       +T+T+"   get_TypeHandle/internal_from_handle 死链)，其余一律真执行 cctor 设指针。\n"
       +T+T+"   NEBULA_CCTOR_MODE=r193 可切回旧全 DEFER 做 A/B 对比。 */\n"
       +T+T+'const char *_r205_mode = getenv ("NEBULA_CCTOR_MODE");\n'
       +T+T+'int _r205_full = (!_r205_mode || strcmp (_r205_mode, "r193") != 0); /* 默认全放行 */\n'
       +T+T+'int _r130_allow = _r205_full; /* R205: 默认放行，不再默认 DEFER */\n'
       +T+T+"(void)_r130_ns; /* R205: Scene 白名单已废，避免 -Werror unused */\n"
       +T+T+'if (_r205_full && _r130cname) {\n'
       +T       +T+T+'/* [R208] 坏链黑名单：放行会触发 iOS JIT 内部 class_init_full 活锁(R195 铁证)。\n'
       +T+T+T+'   R208: Il2CppSystem.Type 移出黑名单——R195 活锁前提(坏hook环 image映射断裂)已被\n'
       +T+T+T+'   R207(拆坏detour)+R205(image别名映射)修复; 保留它DEFER反致CPS<Il2CppSystem.Type>\n'
       +T+T+T+'   .NativeClassPtr=0 -> Il2CppReferenceArray<Il2CppSystem.Type>断言崩 ->\n'
       +T+T+T+'   AsyncOperationHandle`1.cctor TypeInitializationException -> NebulaLoader patch中止seq=83。\n'
       +T+T+T+'   Type.cctor 首条即 GetIl2CppClass("mscorlib.dll","System","Type")设NativeClassPtr,放行即补齐。\n'
       +T+T+T+'   注意：绝不能 DEFER 泛型类——CPS`1(NebulaResolveImageName 配套)必须执行才能设 NativeClassPtr；\n'
       +T+T+T+'   UnityAction`2 等泛型坏链已由 R132/R134 IL patch 单点修复，可安全放行。 */\n'
       +T+T+T+'if (!strcmp (_r130cname, "Il2CppSystem.Object")) _r130_allow = 0;\n'
       +T+T+T+'if (!strcmp (_r130cname, "UnityEngine.Object")) _r130_allow = 0;\n'
       +T+T+"}\n"
       +'/* [R195/R196/R197] 历史踩坑记录(放行逻辑见下方 R198, 由 NEBULA_CCTOR_MODE 控制):\n'
       +'   R195 放行 String+Object+ObjectBase -> Il2CppSystem.Object cctor 15次活锁;\n'
       +'   R196 放行 String+ObjectBase -> brk#1 Il2CppInteropDetour 宿主崩;\n'
       +'   R197 只放行 String + object.c 拦坏链; R198 把这套做成运行时开关免重编译。\n'
       +'   栈铁证: ClassPointerStore<string>.NativeClassPtr==0 -> DataSaver/DebugTools cctor fail\n'
       +'   -> NOS 加载卡死(动画后黑屏). 只放行 String 补 pointer, 其余 DEFER 防 metadata 污染;\n'
       +'   铁证(HOST=f1d1e1a R195): cctor-init 打点在 object.c `if(vtable->initialized) return` 之后,\n'
       +'   同类重复必是 cctor 反复失败重试: Il2CppSystem.Object 连续 15 次 -> 紧跟\n'
       +'   UnityEngine.Object 94 次 + Il2CppSystem.Type 168 次, 卡在 Execute seq=5.\n'
       +'   R195 放行 Il2CppSystem.Object.cctor 真实执行, 内部 GetIl2CppClass("System.Object")\n'
       +'   拉出 UnityEngine.Object/Il2CppSystem.Type 的 JIT 内部 class_init_full 坏链;\n'
       +'   DEFER 只拦 icall.c RunClassConstructor, 拦不住 JIT 内部 class_init_full(R122/R123 已证),\n'
       +'   于是这些类 cctor 永远失败重试 -> 活锁. R193 全 DEFER 从不执行它故 seq=160 跑满.\n'
       +'   String pointer missing 用 System.String/Il2CppSystem.String 放行即可修(R195 实测 0 次),\n'
       +'   不需要 Il2CppSystem.Object. 去掉断链, 其余 DEFER 不变防 R129 metadata 污染. */\n'
       +'/* [R197] 去掉 R195/R196 对 Il2CppObjectBase 的放行——它是 brk#1 坏链的入口。\n'
       +'   R196 真机：放行 String+ObjectBase 后卡在 brk#1.0 PRE（Il2CppInteropDetour 初始化），\n'
       +'   R193 全 DEFER 从无此问题。坏链类改由 object.c R197 在 class_init_full 层拦截。\n'
       +'   本层只放行 System.String/Il2CppSystem.String 补 NativeClassPtr（修 String pointer missing），\n'
       +'   其余全 DEFER 防 R129 metadata 污染。 */\n'
       +'/* [R198] 运行时配置化：一个 dylib 秒切放行策略，免每晚重编译。\n'
       +'   NEBULA_CCTOR_MODE=r193 -> 只放行 Scene 5 类 (R193 基线, 全 DEFER);\n'
       +'   NEBULA_CCTOR_MODE=r197 (默认) -> R193 + 放行 System.String/Il2CppSystem.String 补 pointer.\n'
       +'   读 cfg: nebula_host.cfg 里加 cctor.mode=r193 或 r197 即可, load_cfg 会 setenv. */\n'
       +T+T+'const char *_r198_mode = getenv ("NEBULA_CCTOR_MODE");\n'
       +T+T+'int _r198_string_allow = (!_r198_mode || strcmp (_r198_mode, "r193") != 0); /* 默认放行 String */\n'
       +T+T+'if (_r198_string_allow && _r130cname && !strcmp (_r130cname, "String")) {\n'
       +T+T+T+'if (!strcmp (_r130cns, "System") || !strcmp (_r130cns, "Il2CppSystem")) _r130_allow = 1;\n'
       +T+T+"}\n"
       +'/* [R201] 运行时放行 Il2CppClassPointerStore`1.cctor（修 NOS 委托注册 fatal）:\n'
       +'   RegisterTypeInIl2Cpp(Il2CppToMonoDelegateReference) 递归基类链到顶要求\n'
       +'   Il2CppClassPointerStore<System.Object>.NativeClassPtr != 0, 但全 DEFER 使其=0\n'
       +'   -> "Class System.Object does not inherit ..." fatal -> NOS 加载失败进原版。\n'
       +'   R129 把 ClassPointerStore`1 与 UnityAction`2/AsyncOperationHandle`1 一起 DEFER,\n'
       +'   但 IL 实证前者 cctor 只有 GetIl2CppClass/GetIl2CppNestedType + stsfld(纯 native\n'
       +'   直取, 3处 get_TypeHandle 都是 RunClassConstructor 机制非坏链), 不含\n'
       +'   MakeGenericType/get_TypeHandle(null)/internal_from_handle 坏链——单独放行安全。\n'
       +'   只放行这一个类; UnityAction`2 等坏链泛型继续 DEFER 防 R128/R129 detour 崩。\n'
       +'   直接写死放行(无 cfg 开关): 按 namespace+类名匹配, 不碰任何 IL/偏移。 */\n'
       +T+T+'if (_r130cname && !strcmp (_r130cname, "Il2CppClassPointerStore`1")) {\n'
       +T+T+T+'if (!strcmp (_r130cns, "Il2CppInterop.Runtime")) _r130_allow = 1;\n'
       +T+T+"}\n"
       +T+T+"if (!_r130_allow) {\n"
       +T+T+T+'fprintf (stderr, "[Nebula][r119] DEFER RunClassConstructor image=%s class=%s.%s\\n", _r119img ? _r119img->name : "?", m_class_get_name_space (klass) ? m_class_get_name_space (klass) : "", m_class_get_name (klass) ? m_class_get_name (klass) : "?"); fflush (stderr);\n'
       +T+T+T+"(void)vtable;\n"
       +T+T+"} else {\n"
       +T+T+T+"mono_runtime_class_init_full (vtable, error);\n"
       +T+T+"}\n"
       +T+"}\n")
s = s.replace(old, new, 1)
open(p,'w',encoding='utf-8').write(s)
print("    R195 patch applied: DEFER ALL except Scene pipeline + Il2CppInterop base classes (fix String-pointer-missing hang)")
PY

echo "=== [4/5] 编译 iOS arm64 mono 运行时 ==="
cd "$WORK/runtime"
./build.sh -s mono -os ios -arch arm64 -c Release 2>&1 | tail -60

echo "=== [5/5] 整理产物（头文件 + 静态库）==="
rm -rf "$INSTALL"; mkdir -p "$INSTALL/include" "$INSTALL/lib"
# 公共嵌入 API 头：dotnet/runtime 放在 src/native/public/mono（布局 mono/jit/jit.h 等）
INC="$WORK/runtime/src/native/public/mono"
if [ ! -d "$INC" ]; then
  # fallback：构建产物里找生成好的 mono-2.0 目录
  INC="$(find "$WORK/runtime/artifacts" -type d -name 'mono-2.0' 2>/dev/null | head -1 || true)"
fi
if [ -n "$INC" ] && [ -d "$INC" ]; then
  if [ -f "$INC/mono/jit/jit.h" ]; then
    cp -R "$INC" "$INSTALL/include/mono-2.0"
  elif [ -f "$INC/jit/jit.h" ]; then
    mkdir -p "$INSTALL/include/mono-2.0"
    cp -R "$INC" "$INSTALL/include/mono-2.0/mono"
  else
    echo "!! $INC 里没有 jit.h" >&2; exit 1
  fi
  echo "    头文件: $INC"
else
  echo "!! 未找到 mono 头文件目录（public 与 artifacts 都没有）" >&2
  exit 1
fi
# 校验只告警不阻断：编译已成功，别因为校验没过让整轮白跑、缓存也不落盘
if [ ! -f "$INSTALL/include/mono-2.0/mono/jit/jit.h" ]; then
  echo "    ⚠ 警告：头文件布局缺 mono/jit/jit.h（宿主编译会失败，但不阻断 mono 构建）" >&2
  HDR_WARN=1
fi
find "$WORK/runtime/artifacts/bin/mono" -name 'libmonosgen-2.0.a' 2>/dev/null | head -1 | while read -r f; do
  cp "$f" "$INSTALL/lib/"; echo "    $(basename "$f")"
done
# 全部 iOS 目标静态库（排除 cross/ 里的 host 工具）。
# 必须带上 libSystem.Globalization.Native.a：mono 的 native-library.c 里
# lookup_pinvoke_call_impl 会调 GlobalizationResolveDllImport（定义在
# src/native/libs/System.Globalization.Native/entrypoints.c），漏了链接期必缺符号。
find "$WORK/runtime/artifacts/bin/mono" -name '*.a' -not -path '*/cross/*' 2>/dev/null | while read -r f; do
  cp -n "$f" "$INSTALL/lib/" 2>/dev/null || true
done
echo "    静态库: $(ls "$INSTALL/lib" 2>/dev/null | wc -l) 个"
[ -n "$(ls -A "$INSTALL/lib" 2>/dev/null)" ] || { echo "!! 未产出任何静态库" >&2; exit 1; }

# 校验：GlobalizationResolveDllImport 必须能在收集到的库里找到，否则宿主链接必挂
OK=0
for f in "$INSTALL"/lib/*.a; do
  if nm "$f" 2>/dev/null | grep -q 'GlobalizationResolveDllImport'; then
    echo "    ✓ GlobalizationResolveDllImport 来自 $(basename "$f")"
    OK=1; break
  fi
done
if [ "$OK" != "1" ]; then
  # 同样只告警：真正缺符号会在宿主链接期暴露，这里不扼杀已编译好的产物
  echo "    ⚠ 警告：收集到的静态库里没找到 GlobalizationResolveDllImport（宿主链接可能缺符号）" >&2
  ls "$INSTALL/lib" >&2 || true
fi

echo "=== [6/6] 取 .NET 8 BCL（托管程序集，纯 IL，不自己编）==="
echo "    [Nebula iOS 第十七轮] 改用 microsoft.netcore.app.runtime.mono.osx-arm64："
echo "    该包零 AOT 模块（验证过 native/System.Private.CoreLib.dll 不含 MONO_AOT_MODULE/#AOT 标记，"
echo "    是纯 IL），避免 iOS AOT 包把 CoreLib 做成 AOT 预编译镜像、调用时发射 rva 立即数、"
echo "    在 PIE+ASLR dylib 下无法重定基导致的 SIGSEGV。配合 host 的 mono_jit_set_aot_only(0)，"
echo "    所有程序集（含 CoreLib）由 JIT 从 IL 编译、走全指针引用。"
mkdir -p "$INSTALL/lib/net8.0"
PKG="microsoft.netcore.app.runtime.mono.osx-arm64"
URL="https://api.nuget.org/v3-flatcontainer/$PKG/$MONOVM_VERSION/$PKG.$MONOVM_VERSION.nupkg"
curl -sL --max-time 300 -o "$WORK/monoios.nupkg" "$URL"
python3 - "$WORK/monoios.nupkg" "$INSTALL" <<'PY'
import zipfile, sys, os
z = zipfile.ZipFile(sys.argv[1]); inst = sys.argv[2]
n = 0
for i in z.infolist():
    if i.is_dir(): continue
    # 纯 IL 托管程序集（167 个，零 AOT）
    if i.filename.startswith('runtimes/osx-arm64/lib/net8.0/'):
        rel = i.filename[len('runtimes/osx-arm64/lib/net8.0/'):]
        out = os.path.join(inst, 'lib', 'net8.0', rel)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        open(out, 'wb').write(z.read(i)); n += 1
    # System.Private.CoreLib：osx-arm64 包里只在 native/ 下、且是纯 IL（无 AOT），直接采用
    if i.filename.endswith('runtimes/osx-arm64/native/System.Private.CoreLib.dll'):
        open(os.path.join(inst, 'lib', 'net8.0', 'System.Private.CoreLib.dll'), 'wb').write(z.read(i)); n += 1
print("    BCL 提取 %d 个文件（纯 IL，零 AOT 模块）" % n)
PY

# [Nebula iOS 第二十轮 2026-10-29] 提取 iOS 版原生 interop shim（libSystem.*.dylib）。
#   背景：.NET 8 CoreLib 的 P/Invoke 全走 libSystem.Native / libSystem.Globalization.Native
#   等原生 shim（getenv/文件IO/加密/压缩/TLS），由 .NET 运行时提供。osx-arm64 的 shim
#   为 macOS 链接、iOS 上 dlopen 可能缺框架；ios-arm64 包的 shim 是【为 iOS 链接
#   libSystem.B.dylib 编的】，且它们是原生 C 代码（非 AOT 托管），与本工程避 AOT 的策略
#   不冲突。宿主在 mono_jit_init 前用 mono_dllmap_insert 把这些名字重映射到磁盘绝对路径。
#   注意：排除 libmonosgen-2.0.dylib（我们自编译 mono 已提供，同名会冲突）。
mkdir -p "$INSTALL/lib/net8.0/native"
PKG_IOS="microsoft.netcore.app.runtime.mono.ios-arm64"
URL_IOS="https://api.nuget.org/v3-flatcontainer/$PKG_IOS/$MONOVM_VERSION/$PKG_IOS.$MONOVM_VERSION.nupkg"
curl -sL --max-time 300 -o "$WORK/iosmono.nupkg" "$URL_IOS"
python3 - "$WORK/iosmono.nupkg" "$INSTALL" <<'PY'
import zipfile, sys, os
z = zipfile.ZipFile(sys.argv[1]); inst = sys.argv[2]
native_dir = os.path.join(inst, 'lib', 'net8.0', 'native')
n = 0
for i in z.infolist():
    if i.is_dir(): continue
    fn = os.path.basename(i.filename)
    # 只取 iOS 原生 interop shim，排除自编译的 libmonosgen-2.0.dylib
    if fn.startswith('libSystem.') and fn.endswith('.dylib'):
        out = os.path.join(native_dir, fn)
        open(out, 'wb').write(z.read(i)); n += 1
print("    iOS 原生 shim 提取 %d 个 -> lib/net8.0/native/" % n)
PY

{
  echo "MONO_REF=$MONO_REF"
  echo "MONOVM_VERSION=$MONOVM_VERSION"
  echo "INSTALL=$INSTALL"
  echo "--- 头文件 ---"; ls "$INSTALL/include/mono-2.0" 2>/dev/null | head -3 || true
  echo "--- 静态库 ---"; ls "$INSTALL/lib" 2>/dev/null | head
  echo "--- BCL 数量 ---"; ls "$INSTALL/lib/net8.0" 2>/dev/null | wc -l
  echo "--- 校验（非阻断）---"
  echo "GLOBALIZATION_SYM_FOUND=$OK"
  echo "HDR_JIT_H_MISSING=${HDR_WARN:-0}"
} | tee "$MANIFEST"

echo "$CACHE_VERSION" > "$INSTALL/.cache_version"
echo "OK: 自编译 mono iOS 就位 -> $INSTALL"
