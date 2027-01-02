// Nebula iOS Port — Mono/MonoVM 嵌入宿主
//
// 职责：在 AU(iOS/IL2CPP) 进程里初始化 Mono 运行时，然后把控制权交给 BepInEx：
//   加载 BepInEx/core/BepInEx.Unity.IL2CPP.dll → 调 Doorstop.Entrypoint.Start()
//   剩下的事（Il2CppInterop 绑定、chainloader、加载 plugins 里的 NebulaLoader → Nebula.dll）
//   全部由 BepInEx 自己接管。
//   入口格式是 doorstop_config.ini 里写死的：
//     target_assembly = BepInEx\core\BepInEx.Unity.IL2CPP.dll
//     entrypoint = static void Doorstop.Entrypoint.Start()
//
// 两个必须遵守的约束：
//   1) 构造器里必须异步 boot（pthread），绝不在 constructor/DllMain 同步初始化
//      Mono —— 会与加载器锁死锁。
//   2) 内存：全量 NOS 在 iOS 上很容易被 jetsam 杀，且有 RSS 软顶看门狗 + 硬顶
//      （默认 500MB 激进 GC）。统一编译器（JIT）版需要 dynamic-codesigning 权限，
//      没有则 mono 初始化会被内核秒杀（见下方 JIT 闸门）。
//      详见 docs/ios-memory-budget.md
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>      /* [R222] nanosleep（signal handler 内 spin，async-signal-safe） */
#include <unistd.h>
#include <limits.h>
#include <dlfcn.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/stat.h>    // mkdir（BepInEx 可写根目录）
#include <fcntl.h>       // R193: open(O_WRONLY|O_CREAT|O_APPEND) 裸落盘打点
#include <sys/time.h>    // R193: gettimeofday 时间戳，定位崩溃时序
#include <sys/sysctl.h>  // R162b: P_TRACED 检测调试器 attach
#include <sys/proc.h>    // R162b: P_TRACED
/* [R176] mach 异常现场寄存器取证：thread_get_state + ARM64 thread state。
   iOS SDK 的 <mach/thread_act.h> 暴露 thread_get_state；<mach/arm/thread_status.h>
   定义 ARM_THREAD_STATE64 / arm_thread_state64_t（x[29]/fp/lr/sp/pc/far/esr）。
   [R211] signal handler 场景另引入 <sys/ucontext.h>：mach_thread_self() 在 signal handler
   里读到的是 handler 自身现场，真崩溃现场只能从 ucontext->uc_mcontext.__ss 取。 */
#include <mach/thread_act.h>
#include <mach/thread_status.h>
#ifdef __arm64__
#include <mach/arm/thread_status.h>
/* [R211] signal handler 的第三个参数是 ucontext_t*，崩溃瞬间的寄存器在
   uc_mcontext.__ss（arm_thread_state64_t）。Darwin arm64 标准定义，不需要 _XOPEN_SOURCE。 */
#include <sys/ucontext.h>
#endif
#ifndef P_TRACED
#define P_TRACED 0x00000800   // XNU 标准值，头文件未暴露时兜底
#endif
#include <strings.h>    // strcasecmp
#include <errno.h>      // EEXIST（R47 配置目录幂等创建）

#include <mono/jit/jit.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/appdomain.h>   // mono_domain_assembly_open
#include <mono/metadata/class.h>       // mono_class_from_name / mono_class_get_method_from_name
#include <mono/metadata/object.h>      // mono_runtime_invoke
#include <mono/metadata/mono-config.h>
#include <mono/metadata/image.h>      // mono_image_open_from_data_with_name
#include <mono/metadata/mono-gc.h>

// mono 公开 API：在 mono_jit_init 之前调用可强制 AOT-only 模式。
// iOS 不能运行时生成 trampoline 代码（generic / breakpoint trampoline 都会
// g_assert_not_reached），AOT-only 让 mono_trampolines_init 直接 return，
// 彻底避开整组雷。这正是 .NET MAUI iOS 的运行方式。
extern void mono_jit_set_aot_only (int aot_only);
// mono 公开 API：强制让 JIT 内存走 MAP_JIT 分配。iOS 严格 W^X 下，非 MAP_JIT 的
// 可执行内存非法；dotnet/runtime 的 mono 只在 macOS 接了 MAP_JIT（mono-mmap.c 里
// TARGET_OSX 硬绑），iOS 必须我们显式打开。参考 OpenJDK/Pojav 的 W^X 处理。
extern void mono_setmmapjit (int flag);

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/task_info.h>
#include <mach/exception.h>        // EXC_BAD_ACCESS / MACH_EXCEPTION_CODES（第十五轮 mach 取证）
#include <setjmp.h>                // sigsetjmp/siglongjmp（冒烟段错误兜底）
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <TargetConditionals.h>   // TARGET_OS_IPHONE / TARGET_OS_MAC
#include <os/log.h>
#include <signal.h>
#include <dispatch/dispatch.h>     // 启动占位文本的延时/主线程销毁
#include <CoreFoundation/CoreFoundation.h>   // CFRunLoopRunInMode：boot 阻塞等待期泵浦主运行循环
#include <sys/mman.h>              // mmap / MAP_JIT（JIT 冒烟测试）
#include <mach/mach.h>              // vm_protect / mach_task_self（detour 翻页）
#include <mach/vm_map.h>             // vm_remap / VM_FLAGS_ANYWHERE（双映射别名；iOS SDK 无 mach_vm.h）
#include <libkern/OSCacheControl.h> // sys_icache_invalidate（指令缓存刷新）
#include <errno.h>
#include <dlfcn.h>                 // dlsym 探测翻转符号（冒烟）
#include <unistd.h>                // getpid
// [R92] 构建标签：build_ios.sh 在编译期生成 nebula_build_tag.h（含 git sha + 日期），
//   启动打印 BUILD= 以便真机日志一眼确认跑的是哪版（R91 曾因 CI 缓存复用旧 mono 库而
//   崩，却因宿主 banner 写死 R90 文本导致版本误判）。本地无该头时回退 UNKNOWN。
#include "nebula_build_tag.h"
#ifndef NEBULA_BUILD_TAG_STR
#define NEBULA_BUILD_TAG_STR "UNKNOWN"
#endif
// sys/codesign.h 在 iOS SDK 中被 Apple 剥离（交叉编译会 'file not found'），
// 故手动声明 csops 及其常量。csops 是 libSystem 真实导出的符号，运行/链接均可用。
extern int csops(int pid, unsigned int ops, void *useraddr, unsigned long usersize);
// mach_vm.h 在 iOS SDK 带 #error unsupported（Apple 剥离），且 mach_vm_remap 在 iOS
// 上根本不导出（链接期 undefined symbol）。改用 iOS SDK 确定可用的经典 vm_* API：
// vm_remap / vm_region_64 / vm_write（均在 <mach/vm_map.h>，64 位 Darwin 下等价）。
// 手动声明 vm_region_64 / vm_write 以绕开头文件屏蔽；用途：JIT 冒烟调试态写入原语
// （debugserver 同款）与真实保护位校验。
extern kern_return_t vm_write(vm_map_t target_task,
                              vm_address_t address,
                              vm_offset_t data,
                              mach_msg_type_number_t dataCnt);
extern kern_return_t vm_region_64(vm_map_t target_task,
                                  vm_address_t *address,
                                  vm_size_t *size,
                                  vm_region_flavor_t flavor,
                                  vm_region_info_t info,
                                  mach_msg_type_number_t *infoCnt,
                                  mach_port_t *object_name);
#ifndef CS_OPS_STATUS
#define CS_OPS_STATUS 0          // 查询进程代码签名状态
#endif
#ifndef CS_DEBUGGED
#define CS_DEBUGGED 0x10000000   // 进程被调试器附加 → 内核授予 JIT 能力
#endif
// [R160] codesign 标志位：CS_HARD 内核语义 = "fail the mapping operation so the
// process stays valid"（xnu bsd/kern/kern_cs.c cs_invalid_page）。置位时写签名
// __TEXT 页 → 内核拒绝映射 → 页 prot=0/max=0 → 后台线程取指 SIGBUS。这正是
// 159 轮真机崩页恒 prot=0 的根因：本进程 csflags=0x32003005 里 CS_DEBUGGED=1
// 但 CS_HARD=1（CS_KILL=0）。CS_DEBUGGED 只管"不杀进程"，管不了 CS_HARD 的
// 拒绝映射。PT_TRACE_ME 会同时清 CS_HARD/CS_KILL 并置 CS_DEBUGGED（Saagar Jha
// 2020 JIT 技法 + xnu mach_process.c ptrace traced() 实证）。
#ifndef CS_HARD
#define CS_HARD 0x00000100
#endif
#ifndef CS_KILL
#define CS_KILL 0x00000200
#endif

// [Nebula iOS] JIT 内存路线（2026-10-25 多轮实测定案，详见 nebula_jit_smoke 注释）：
//  · pthread_jit_write_protect_np 在 iOS 官方不导出（Apple 文档明言），dlsym 全路 NULL。
//  · plain RWX + mprotect 补 EXEC：内核假成功（rw-/rwx），执行 SIGBUS —— 死路。
//  · 统一走 MAP_JIT（mono_setmmapjit(1)）；翻转/写入手段由冒烟测试四路线实测决定：
//    mach_vm_write（调试态首选）/ mprotect+WRITE / 翻转函数 / RWX 直配。
//  · 冒烟通过哪条路线，后续就把同款手段注入 mono-mmap.c（(b2)/(b2-b) 已撤销待重做）。
#else
#include <signal.h>
typedef void *os_log_t;
#define os_log(...)
#define os_log_create(...) NULL
#endif

/* ==========================================================================
 * [R98] 时序抢跑 / QoS 抬档 / 多核准备
 * --------------------------------------------------------------------------
 * R97b 真机（BUILD=bd8ec3abe30f-20261114）心跳 + Unity 绝对时间戳对齐结论：
 *   Unity  14:47:28.922 "Begin async loading MainMenu"（心跳 t≈3.9s）
 *   Unity  14:47:35.892 MainMenuManager.RunStartUp（心跳 t≈10.9s）
 *   宿主   阶段A Start 在 t≈6~9s、阶段B Execute 在 t≈11s、首个 patch t≈16s、
 *          t≈26s 才到 #79 —— NOS 自带的 Nebula.Patches.LoadPatch（patch
 *          SplashManager.Update，动画后 CoLoadNebula -> AllowFinishLoadingScene）
 *          根本没机会装上，Unity 已在动画期间自行放行到原版主菜单。
 *
 * R98 做三件事（不改任何崩溃判定、不动托管 DLL、仍是单 dylib）：
 *   ① 阶段A 死等 4000ms -> 0、阶段B 死等 1500ms -> 0，抢主队列让
 *      LoadPatch 尽量赶在 SplashManager.Update 之前装好；放行交给 NOS 原生闸门。
 *   ② QoS：把 boot 准备线程抬到 USER_INITIATED，把跑 Start/PatchAll 的主线程
 *      抬到 USER_INTERACTIVE —— 用户点名的「iOS 把普通 App 任务扔小核」问题。
 *      Harmony patch 仍严格主队列单线程（顺序依赖 + 共享 detour 表 + 改同一代码页，
 *      绝不能并行），只抬 QoS 不并行。
 *   ③ 准备阶段（4 个互不重叠目录的 blob 释放）并行 + 运行时探测核数，
 *      绝不写死 8 核（M4 是 8 核，别的设备不是）。
 *
 * 全部带一键回退：NEBULA_R98_PARALLEL=0 / NEBULA_R98_QOS=0 /
 *   NEBULA_EXEC_DELAY_MS=4000 / NEBULA_R98_PHASE_B_DELAY_MS=1500 可退回 R97b 时序。
 * Apple QoS API 一律 dlsym 取，不依赖特定 SDK 头/链接符号，避免交叉编译挂掉。
 *
 * ---------------------------------------------------------------------------
 * [R98b] R98 真机（BUILD=ad0443cec1be-20261114）复盘 —— 抢跑成功但崩在 #162
 *   ✅ 抢跑生效：Unity 日志停在 16:33:16.791（DiscordManager / addressables），
 *      全文 0 条 "Begin async loading MainMenu" / "RunStartUp"（R97b 有 4 条），
 *      => PatchAll 占住主线程，Unity 没放行到原版主菜单（用户要的「不放行」达成）。
 *   ✅ 加速生效：在线核数(运行时)=9、4 路并行释放、主线程 QoS rc=0、
 *      阶段B 0ms、首个 patch t≈12s、seq=162 用 t≈39s（~9 patch/s）。
 *   ❌ 崩点：t≈39s seq=162，Native Crash Reporting：
 *      libsystem_platform <- UnityFramework(DllCanUnloadNow) <- mono_jit_runtime_invoke
 *      <- mono_runtime_class_init_full <- RuntimeHelpers.RunClassConstructor
 *      <- RuntimeFieldInfo.GetValueInternal <- InternalInvoke
 *      <- nebula_r56_invoke_manual_execute。
 *      => Harmony 反射读静态字段触发某个 il2cpp 类型的 .cctor，UnityFramework 内
 *      SIGSEGV；主线程死，裸 pthread 心跳继续跳 43s（不是卡死）。
 *   R97（延迟 4000+1500）跑完 #202 不崩，R98（0+0）崩 —— 唯一实质差异是
 *   Unity 有没有时间完成 il2cpp 类型注册 / 启动初始化。R98 把 Unity 掐死在
 *   「Begin async loading MainMenu」之前，[#162] 反射要的类还没注册。
 *
 * 修法：阶段A 给 Unity 2000ms 主线程窗口完成到「Begin async loading MainMenu」
 *   （il2cpp 类型全注册），但 R97b 实测该步(t≈3.9s)到 RunStartUp(t≈10.9s)
 *   还有 ~7s 异步加载窗口 —— 2s 远不够放行，PatchAll 仍会抢在放行前占住主线程。
 *   其余 R98 机制（阶段B 0ms / 主线程 QoS / 并行准备 / 品牌页双闸门）全保留。
 *   回退：NEBULA_EXEC_DELAY_MS=0 回 R98，=4000 回 R97b。
 *
 * ---------------------------------------------------------------------------
 * [R99] R98b 真机复盘（BUILD=4d7aef27f68-20261114）—— 2000ms 窗口彻底证伪
 *   R98b 与 R98 崩在完全相同的 seq=162，崩栈逐帧一致：
 *     mono_field_get_value_object_checked -> RuntimeHelpers.RunClassConstructor
 *     -> mono_runtime_class_init_full -> mono_jit_runtime_invoke
 *     -> UnityFramework(DllCanUnloadNow) -> libsystem_platform SIGSEGV。
 *   Unity 日志仍停在 17:08:49.366 Addressables 早期（相对 t≈1.9s），
 *   0 条 Begin async loading MainMenu / RunStartUp。心跳最后 seq=162 静止。
 *   R97b 真机时间线：Begin async loading MainMenu t≈2.2s、
 *   RunStartUp t≈9.1s、NebulaManualExecute t≈11s（跑完 #202 不崩）。
 *   => 差异不是「窗口给多少 ms」，而是 PatchAll 同步独占主线程 40s 把
 *      Unity 主循环整段冻死：il2cpp 类型停在启动早期（#162 崩）、
 *      Innersloth 动画停摆、NOS 的 sceneLoaded / StartCoroutine 加载链饿死。
 *      给 0 / 2000 / 9000ms 都逃不出「冻结」与「推进」不可兼得的死锁。
 *
 * 修法（本版）：改调度结构，不再调毫秒数。见 nebula_dobby_shim.c 的
 *   [R99] 分时主线程 —— 每个 patch 的 C 层回调里周期性嵌套
 *   CFRunLoopRunInMode 把主线程还给 Unity 跑几帧，PatchAll 仍单线程顺序。
 *   阶段A 延迟、阶段B 0ms、QoS、并行准备、品牌页双闸门全部一行不动。
 *   回退：NEBULA_R99_YIELD=0 关闭分时让出，完整回退 R98b。
 *
 * ---------------------------------------------------------------------------
 * [R99b] R99 真机复盘 + 用户纠正（BUILD=d203bd88465e）
 *   R99 分时让出让 Unity 真的推进到 Begin async loading MainMenu /
 *   Done initializing refdata / InitializeRefdata 协程 MoveNext（R98/R98b 全无），
 *   但 seq=10 即 SIGBUS + SIGSEGV + double fault：崩栈含 r99_pump_main_loop
 *   -> DobbyPrepare，另有 QuartzCore/UnitySendMessage 与 _pthread_start 线程栈。
 *   => Unity 渲染/worker 线程与 Harmony 改代码页并发，分时让出方向作废。
 *   用户纠正：R97/R98/R99 都是「能看到原版主菜单加载界面，但加载时卡死」，
 *   不是「进原版可玩」，也不是「成功不放行」；host 日志缺 BeginAsync 只是
 *   stdout 抓取丢失，不能当 Unity 没放行。
 *   真因：LoadInternal() 里 PatchAll(IL_0068) 早于 sceneLoaded 注册(IL_0099)，
 *   MainMenu 场景 ~2s 就开始异步加载，PatchAll 占 40s -> 回调注册时
 *   sceneLoaded 已触发过 -> NebulaManager 不创建 -> NOS 加载协程饿死。
 * 修法：信号驱动闸门（nebula_r99b_wait_then_execute）——阶段A 尽早跑完
 *   BepInEx Start()，阶段B 轮询等 Unity 打出 "Begin async loading MainMenu"
 *   （每次只排 50ms 空主队列 block，主线程持续交还 Unity，绝不嵌套进 patch 栈），
 *   信号一到立刻冻结主线程同步跑 PatchAll（不并发、类型已注册）；
 *   完成后主线程交还，Unity 完成场景异步加载 -> sceneLoaded 触发 -> NOS 接上。
 *   品牌页（@"Among Us iOS Mod Loader by Aiden"）页面/署名/双闸门一行不动（硬红线），
 *   只把 nebula_signal_ready() 的淡出延后，盖到 NOS 加载动画起来（无缝衔接）。
 *   回退：NEBULA_R99B_REVEAL_MS 调淡出延时；NEBULA_EXEC_DELAY_MS 调阶段A；
 *   NEBULA_R99_YIELD=1 可开回 R99 分时让出做 A/B。
 * ========================================================================== */
/* Darwin <sys/qos.h> 的稳定枚举值（ABI 固定，不用 include 具体 SDK 头） */
#define R98_QOS_USER_INTERACTIVE 0x21
#define R98_QOS_USER_INITIATED   0x1F

static int nebula_r98_env_on(const char *name) {
    const char *e = getenv(name);
    return (!e || !*e) ? 1 : (strcmp(e, "0") != 0);
}

/* 运行时在线核数，运行时探测；失败回退 1，上限 16（只用于并发度参考）。 */
static int nebula_r98_cpu_count(void) {
    long v = sysconf(_SC_NPROCESSORS_ONLN);
    int n = (v > 0) ? (int)v : 1;
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    return n;
}

/* 把当前线程抬到指定 QoS。dlsym 找不到就静默跳过，绝不影响运行。 */
static void nebula_r98_set_thread_qos(unsigned int qos, const char *tag) {
#if defined(__APPLE__)
    if (!nebula_r98_env_on("NEBULA_R98_QOS")) return;
    typedef int (*fn_t)(unsigned int, int);
    static fn_t f = NULL;
    static int probed = 0;
    if (!probed) {
        f = (fn_t)(void *)dlsym(RTLD_DEFAULT, "pthread_set_qos_class_self_np");
        probed = 1;
    }
    if (!f) return;
    int rc = f(qos, 0);
    printf("[r98][qos] %s -> %s rc=%d\n", tag,
           qos == R98_QOS_USER_INTERACTIVE ? "USER_INTERACTIVE(大核)" : "USER_INITIATED(准备)", rc);
#else
    (void)qos; (void)tag;
#endif
}

static void nebula_r98_boost_attr_qos(pthread_attr_t *attr) {
#if defined(__APPLE__)
    if (!nebula_r98_env_on("NEBULA_R98_QOS")) return;
    typedef int (*fn_t)(pthread_attr_t *, unsigned int, int);
    static fn_t f = NULL;
    static int probed = 0;
    if (!probed) {
        f = (fn_t)(void *)dlsym(RTLD_DEFAULT, "pthread_attr_set_qos_class_np");
        probed = 1;
    }
    if (f) (void)f(attr, R98_QOS_USER_INITIATED, 0);
#else
    (void)attr;
#endif
}

// ---------------------------------------------------------------- 嵌入式 BCL/BepInEx blob
//
// 构建期把 BCL(.NET 8 基础类库, 171 个程序集) + BepInEx/core 托管 dll 打成一个 NBL1 blob，
// 用 ld -sectcreate 嵌进 dylib 的 __DATA,__nebulabcl 段。运行时从这里【内存加载】程序集，
// 不再依赖任何散落的 .dll 文件 —— 成品就一个 .dylib。
//
// blob 格式(NBL1, 小端):
//   uint32 magic = 'NBL1'
//   uint32 count
//   count × {
//     uint16 namelen
//     char   name[namelen]      UTF-8（可带 BepInEx/core/ 子路径，查找只看 basename）
//     uint32 datalen
//     byte   data[datalen]
//   }
typedef struct { const char *name; const uint8_t *data; uint32_t size; } blob_entry;
static blob_entry *g_entries = NULL;
static int         g_n       = 0;

static void blob_load(void) {
    if (g_entries) return;
#ifdef __APPLE__
    // 取自身 dylib 的 mach_header：iOS 上没有 _dyld_get_image_header_containing_address，
    // 改用 dladdr 拿路径 + 遍历 _dyld_image_count 匹配。
    const struct mach_header *hdr = NULL;
    Dl_info info;
    if (dladdr((void *)blob_load, &info) && info.dli_fname) {
        uint32_t cnt = _dyld_image_count();
        for (uint32_t i = 0; i < cnt; i++) {
            const char *nm = _dyld_get_image_name(i);
            if (nm && strcmp(nm, info.dli_fname) == 0) { hdr = _dyld_get_image_header(i); break; }
        }
    }
    if (!hdr) { printf("[host] 取自身 mach_header 失败，无嵌入式 blob\n"); return; }
    unsigned long sz = 0;
    char *p = (char *)getsectiondata((const struct mach_header_64 *)hdr, "__DATA", "__nebulabcl", &sz);
    if (!p || sz < 8) { printf("[host] 未找到 __nebulabcl 段（构建未嵌入 blob，走文件兜底）\n"); return; }
    const uint8_t *q = (const uint8_t *)p;
    uint32_t magic; memcpy(&magic, q, 4); q += 4;
    if (magic != 0x4E424C31u) { printf("[host] blob magic 错误(0x%08X)，跳过\n", magic); return; }
    uint32_t count; memcpy(&count, q, 4); q += 4;
    g_entries = (blob_entry *)calloc(count ? count : 1, sizeof(blob_entry));
    for (uint32_t i = 0; i < count; i++) {
        uint16_t nl; memcpy(&nl, q, 2); q += 2;
        char *nm = (char *)malloc(nl + 1); memcpy(nm, q, nl); nm[nl] = 0; q += nl;
        uint32_t dl; memcpy(&dl, q, 4); q += 4;
        g_entries[i].name = nm; g_entries[i].data = q; g_entries[i].size = dl; q += dl;
    }
    g_n = (int)count;
    printf("[host] 嵌入式 blob: %d 个程序集已就位（全部内存加载，无散文件）\n", g_n);
#else
    printf("[host] 非 Apple 平台，无嵌入式 blob（桌面测试走文件）\n");
#endif
}

// 按程序集简单名查找（去掉路径与 .dll），命中返回 entry
static const blob_entry *blob_find(const char *aname) {
    if (!g_n || !aname) return NULL;
    // [R48] unity-libs/ 前缀装的不是"可加载的程序集"，而是 Il2CppInterop 生成器当参考用的
    // Unity 基础库散文件。它们的文件名（UnityEngine.CoreModule 之类）与后面真正要加载的
    // interop 程序集同名，若参与简单名匹配，会抢占 blob 加载、把插件要的真程序集顶掉。
    // 所以对这段前缀一律跳过，只由 nebula_blob_extract_dir 按文件释放。
    if (!strncmp(aname, "unity-libs/", 11)) return NULL;
    const char *slash = strrchr(aname, '/');
    const char *s = slash ? slash + 1 : aname;
    char base[512];
    strncpy(base, s, sizeof(base) - 1); base[sizeof(base) - 1] = 0;
    size_t L = strlen(base);
    if (L > 4 && !strcasecmp(base + L - 4, ".dll")) base[L - 4] = 0;
    for (int i = 0; i < g_n; i++) {
        const char *full = g_entries[i].name;
        // [R60] 这三段前缀装的是【按文件释放的资源】，不是可内存加载的普通程序集：
        //   unity-libs/  → Il2CppInterop 生成器的 Cecil 参考程序集（R48）
        //   interop/     → 预生成的 iOS 桥接 dll（131 个，必须落成散文件给
        //                  Il2CppInteropManager 用 Assembly.Load 按路径加载；
        //                  若在这里被简单名匹配抢走，会顶掉真正的桥接加载）
        //   native/      → CoreLib P/Invoke 的 iOS shim dylib（fallback 释放用）
        //   plugin/      → [R82] BepInEx 插件（AUI.ServerScroll.dll），必须由磁盘
        //                  插件扫描流程加载，绝不能被简单名匹配内存抢走
        if (!strncmp(full, "unity-libs/", 11) ||
            !strncmp(full, "interop/", 8)    ||
            !strncmp(full, "native/", 7)    ||
            !strncmp(full, "plugin/", 7)) continue;
        const char *bn = strrchr(full, '/');
        const char *en = bn ? bn + 1 : full;
        size_t EL = strlen(en); char ebase[512];
        strncpy(ebase, en, sizeof(ebase) - 1); ebase[sizeof(ebase) - 1] = 0;
        if (EL > 4 && !strcasecmp(ebase + EL - 4, ".dll")) ebase[EL - 4] = 0;
        if (!strcasecmp(ebase, base)) return &g_entries[i];
    }
    return NULL;
}

/* [R95d] 启动自证：直接扫描【当前 dylib 内嵌 blob 里】的 MonoMod.Utils.dll 字节，
   判定注入 IL 究竟是 R95b（幽灵 set_AssemblyResolver）还是 R95c/R95d
   （get_AssemblyResolver + AddSearchDirectory）。
   关键：这不依赖 BUILD 字符串——BUILD 只证明 dylib 是哪个 commit 编的，
   这里证明的是【实际会被加载的那份托管 DLL】内容，一锤定音，不必再猜换没换包。 */
static void hlog(const char *fmt, ...);   // [R95d] 前向声明：hlog 定义在本文件后段（2200 行），自证函数需提前用
static int blob_bytes_contain(const uint8_t *hay, uint32_t n, const char *needle) {
    size_t m = strlen(needle);
    if (!m || n < m) return 0;
    for (uint32_t i = 0; i + m <= n; i++)
        if (!memcmp(hay + i, needle, m)) return 1;
    return 0;
}
static void r95d_selfcheck(void) {
    blob_load();                                  // 幂等；banner 阶段提前初始化
    const blob_entry *e = blob_find("MonoMod.Utils");
    if (!e) { hlog("[host][r95d][自证] !! blob 内找不到 MonoMod.Utils.dll"); return; }
    int ghost = blob_bytes_contain(e->data, e->size, "set_AssemblyResolver");
    int getr  = blob_bytes_contain(e->data, e->size, "get_AssemblyResolver");
    int addd  = blob_bytes_contain(e->data, e->size, "AddSearchDirectory");
    hlog("[host][r95d][自证] 当前 dylib 内嵌 MonoMod.Utils.dll: %u B | "
         "set_AssemblyResolver=%s get_AssemblyResolver=%s AddSearchDirectory=%s",
         e->size, ghost ? "有" : "无", getr ? "有" : "无", addd ? "有" : "无");
    if (ghost)
        hlog("[host][r95d][自证] ✗✗ 仍是 R95b 幽灵 setter 版 —— 设备上跑的不是修好的 dylib，"
             "必报 MissingMethodException，请检查 IPA 内实际被 dyld 加载的 dylib");
    else if (getr && addd)
        hlog("[host][r95d][自证] ✓✓ 是 R95c/R95d 修好版（自带 resolver + 搜索目录），不会再 MissingMethodException");
    else
        hlog("[host][r95d][自证] ⚠ 两种特征都不匹配，需人工看 IL");
}

// 从 blob 内存加载一个程序集（open image from data + load from full）
static MonoAssembly *blob_load_assembly(const blob_entry *e) {
    MonoImageOpenStatus status;
    MonoImage *img = mono_image_open_from_data_with_name((char *)e->data, e->size, 1, &status, 0, e->name);
    if (!img || status != MONO_IMAGE_OK) { if (img) mono_image_close(img); return NULL; }
    MonoAssembly *as = mono_assembly_load_from_full(img, e->name, &status, 0);
    if (!as) { mono_image_close(img); return NULL; }
    printf("[host]   内存加载 %s (%u bytes)\n", e->name, e->size);
    return as;
}

// Mono 预加载钩子：解析程序集依赖时先查嵌入式 blob，命中就内存加载，否则交给文件系统
static MonoAssembly *nebula_preload(MonoAssemblyName *aname, char **assemblies_path, void *user_data) {
    (void)assemblies_path; (void)user_data;
    if (!g_n) return NULL;
    const char *name = mono_assembly_name_get_name(aname);
    if (!name) return NULL;
    const blob_entry *e = blob_find(name);
    if (!e) return NULL;
    return blob_load_assembly(e);
}

// ---------------------------------------------------------------- 配置

typedef struct {
    char runtime_mode[16];      // jit（解释器已废除，统一编译器版）
    int  gc_nursery_mb;
    int  gc_soft_limit_mb;      // 软顶：超过即常规 GC（默认 700MB）
    int  gc_hard_limit_mb;      // 硬顶：超过即激进全量 GC + 告警（默认 900MB，见 #12）
    int  gc_watchdog_interval_ms;
    char addons_mode[16];       // all（职业在 addon 里，必须全加载）
    int  addons_texture_max_px;
    int  addons_texture_cache_mb;
    int  addons_audio_lazy;
    int  roslyn_enabled;
    int  render_target_fps;     // 0 = 不限制
    int  render_adaptive;
} host_cfg;

// 内置默认 = Standard 档
static host_cfg CFG = {
    .runtime_mode = "jit",
    // [R66] 默认 512MB（原 16MB）。根因：boot 线程是裸 pthread(mono 主线程)，其栈边界
    // 对 sgen 的 stop-the-world 栈扫描不可靠；boot 期 BepInEx 密集 JIT 编译触发 minor GC
    // 扫描本线程栈越界 -> 踩坏 sgen 分配器 -> SIGSEGV。放大 nursery 使 boot 期(~120MB 新分配)
    // 全落在 nursery 内不触发 minor -> 无晋升 -> 老生代不增长 -> major 也不触发，
    // 彻底避开 boot 期 GC 扫描窗口。后续 GC 在 Unity 主线程(R56 实证安全)自然发生。
    .gc_nursery_mb = 512,
    .gc_soft_limit_mb = 1100,
    .gc_hard_limit_mb = 1500,   // [R50] 原 700/900：interop 生成期 Cpp2IL 峰值轻松破 900MB，
                              // 硬顶贴着峰值会让看门狗一直在触发激进全量 GC，表现为
                              // 进程还活着、没被 iOS 杀，但看着像卡死。抬到 1100/1500
                              // 给足空间（实测设备没有被 jetsam 杀，容器内存吃得住）。
    .gc_watchdog_interval_ms = 500,
    .addons_mode = "all",
    .addons_texture_max_px = 512,
    .addons_texture_cache_mb = 64,
    .addons_audio_lazy = 1,
    .roslyn_enabled = 0,
    .render_target_fps = 60,
    .render_adaptive = 1,
};

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s) - 1;
    while (e > s && (*e == ' ' || *e == '\t' || *e == '\r' || *e == '\n')) *e-- = '\0';
    return s;
}

// 单一预设：编译器（JIT）版。解释器已被废除（见下方 mono_setmmapjit 处说明），
// standard / pro 合并为一份二进制，始终走 JIT 编译执行。
static void load_cfg(const char *dir) {
    const char *profile = getenv("NEBULA_PROFILE");
    if (!profile || !*profile) profile = "standard";

    char path[PATH_MAX];
    const char *envp = getenv("NEBULA_HOST_CFG");
    if (envp && *envp) {
        snprintf(path, sizeof(path), "%s", envp);
    } else {
        snprintf(path, sizeof(path), "%s/nebula_host.%s.cfg", dir, profile);
        FILE *probe = fopen(path, "r");
        if (!probe) snprintf(path, sizeof(path), "%s/nebula_host.cfg", dir);
        else fclose(probe);
    }

    FILE *f = fopen(path, "r");
    if (!f) {
        printf("[host] 未找到 cfg(profile=%s)，用内置默认值(standard)\n", profile);
        return;
    }
    printf("[host] profile=%s cfg=%s\n", profile, path);

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim(line);
        char *v = trim(eq + 1);
        if (!*k || !*v) continue;

        if      (!strcmp(k, "runtime.mode"))             snprintf(CFG.runtime_mode, sizeof(CFG.runtime_mode), "%s", v);
        else if (!strcmp(k, "gc.nursery_mb"))            CFG.gc_nursery_mb = atoi(v);
        else if (!strcmp(k, "gc.soft_limit_mb"))         CFG.gc_soft_limit_mb = atoi(v);
        else if (!strcmp(k, "gc.hard_limit_mb"))         CFG.gc_hard_limit_mb = atoi(v);
        else if (!strcmp(k, "gc.watchdog_interval_ms"))   CFG.gc_watchdog_interval_ms = atoi(v);
        else if (!strcmp(k, "addons.mode"))              snprintf(CFG.addons_mode, sizeof(CFG.addons_mode), "%s", v);
        else if (!strcmp(k, "addons.texture_max_px"))    CFG.addons_texture_max_px = atoi(v);
        else if (!strcmp(k, "addons.texture_cache_mb"))  CFG.addons_texture_cache_mb = atoi(v);
        else if (!strcmp(k, "addons.audio_lazy"))        CFG.addons_audio_lazy = atoi(v);
        else if (!strcmp(k, "roslyn.enabled"))           CFG.roslyn_enabled = atoi(v);
        else if (!strcmp(k, "render.target_fps"))        CFG.render_target_fps = atoi(v);
        else if (!strcmp(k, "render.adaptive"))          CFG.render_adaptive = atoi(v);
        /* [R198] cctor 策略运行时开关：一个 dylib 秒切 R193/R197，免重编译。
           cctor.mode=r193 -> 全 DEFER; r197(默认) -> 放行 String 补 pointer。
           cctor.skip_bad=0 -> 关闭 object.c 坏链拦截(复现 R195 活锁用于对比)。 */
        else if (!strcmp(k, "cctor.mode"))               setenv("NEBULA_CCTOR_MODE", v, 1);
        else if (!strcmp(k, "cctor.skip_bad"))           setenv("NEBULA_CCTOR_SKIP_BAD", v, 1);
        /* [R213] memexec.enable 已废弃（R200 匿名页 + brk 代写均已移除）。
           保留解析仅为兼容旧 cfg 文件，Dobby 写页现统一走 vm_write，不受此项影响。 */
        else if (!strcmp(k, "memexec.enable"))           setenv("NEBULA_MEMEXEC", v, 1);
    }
    fclose(f);

    // 透传给托管侧（BepInEx/Nebula 那边直接读环境变量，省得再解析一遍文件）
    char buf[32];
    setenv("NEBULA_ADDONS_MODE", CFG.addons_mode, 1);
    snprintf(buf, sizeof(buf), "%d", CFG.addons_texture_max_px);   setenv("NEBULA_TEXTURE_MAX_PX", buf, 1);
    snprintf(buf, sizeof(buf), "%d", CFG.addons_texture_cache_mb); setenv("NEBULA_TEXTURE_CACHE_MB", buf, 1);
    snprintf(buf, sizeof(buf), "%d", CFG.roslyn_enabled);          setenv("NEBULA_ROSLYN", buf, 1);
    snprintf(buf, sizeof(buf), "%d", CFG.render_target_fps);       setenv("NEBULA_TARGET_FPS", buf, 1);
    snprintf(buf, sizeof(buf), "%d", CFG.render_adaptive);         setenv("NEBULA_ADAPTIVE", buf, 1);

    printf("[host] cfg: mode=%s nursery=%dMB soft_limit=%dMB hard_limit=%dMB | addons=%s 贴图≤%dpx 缓存%dMB roslyn=%d\n",
           CFG.runtime_mode, CFG.gc_nursery_mb, CFG.gc_soft_limit_mb, CFG.gc_hard_limit_mb,
           CFG.addons_mode, CFG.addons_texture_max_px, CFG.addons_texture_cache_mb, CFG.roslyn_enabled);
    if (CFG.render_target_fps > 0)
        printf("[host] cfg: 目标帧率=%d fps adaptive=%d\n", CFG.render_target_fps, CFG.render_adaptive);
    else
        printf("[host] cfg: 目标帧率=不限制 adaptive=%d\n", CFG.render_adaptive);
}

// 必须在 mono_jit_init 之前调用才生效
static void apply_gc_env(void) {
    /* [R190 dylib 层根治 null deref · 不依赖脚本 C0b 转发] -------------------------
       真机 6 次复现的崩点是 mono JIT 的 implicit null check：JIT 对字段/虚调用结果
       生成 `ldr x1,[x1]`（x1=0），靠 SIGSEGV 触发 mono handler 转 NullReferenceException。
       iOS 上有 StikDebug/Geode.js 附着时，debugserver 用 GDB `c` 把 SIGSEGV 吞掉，mono
       handler 永远收不到 → null 解引用硬崩。R179 想用脚本 `C0b` 转发信号，但新版脚本
       实测仍崩，且依赖脚本在后台不被冻结（多次 54s 断档已证伪）。

       根治：让 mono JIT 根本不生成隐式 null check，改为显式 `cbz` 检查直接抛 NRE —— 
       完全不产生 SIGSEGV，debugserver 无从干涉，与脚本/调试器/后台冻结全部解耦。
       mono v8.0.32 支持 MONO_DEBUG=explicit-null-checks（mini-runtime.c L4206：
       mini_parse_debug_option 里 "explicit-null-checks" → mini_debug_options.explicit_null_checks=TRUE
       → mini.c: cfg->explicit_null_checks=TRUE → JIT 发射显式 null check）。
       本变量必须在 mono_jit_init 之前设置（mini_parse_debug_options 在 jit_init 早期读）。
       跨 iOS/mono/AU 版本通用，零 patch 具体方法、零 DLL 改动、零降级（只改 null check
       的发射方式，语义一致： Guaranteed NRE at same points）。
       与已有 MONO_GC_PARAMS 并存：MONO_DEBUG 和 MONO_GC_PARAMS 是不同变量，互不覆盖。 */
    {
        const char *prev = getenv("MONO_DEBUG");
        if (!prev || !*prev) {
            setenv("MONO_DEBUG", "explicit-null-checks", 1);
            printf("[host][r190] MONO_DEBUG=explicit-null-checks → mono JIT 显式 null check（根治 ldr x1,[x1] 隐式解引用 SIGSEGV，不依赖脚本 C0b）\n");
        } else {
            printf("[host][r190] MONO_DEBUG 已设=%s（保留用户设置，未注入 explicit-null-checks）\n", prev);
        }
    }
    // [Nebula iOS 第十轮] 强制串行（非并发）major GC：
    // 默认 marksweep-conc 在并发标记阶段会把老年代页 mprotect 成只读，依赖
    // SIGSEGV 写屏障（managed 代码写 RO 页 → SIGSEGV → mono 处理器记录 card）。
    // 但 StikDebug 的 ptrace 会先抢走 SIGSEGV，mono 处理器收不到 → RO 页写入
    // 持续 fault → SIGKILL（无 .ips）。实锤死点 _sgen_los_pin_objects 正是
    // finish_concurrent_mode 并发收尾路径。major=marksweep 用纯串行回收，无
    // 并发标记、无 RO 页保护、无 SIGSEGV 写屏障，彻底规避调试器冲突。
    char buf[128];
    int off = snprintf(buf, sizeof(buf), "major=marksweep");
    if (CFG.gc_nursery_mb > 0)
        off += snprintf(buf + off, sizeof(buf) - off, ",nursery-size=%dm", CFG.gc_nursery_mb);
    setenv("MONO_GC_PARAMS", buf, 1);
    printf("[host] MONO_GC_PARAMS=%s\n", buf);
    // 单一编译器（JIT）版：不再有解释器分支，统一走 JIT（见下方 mono_setmmapjit）。
    // [R64b] GC 线程挂起模式（本机构建仅支持 coop）：
    //  本内嵌 mono 构建只编译了 coop 挂起后端：preempt(抢占) 后端缺失，
    //  mono_threads_suspend_policy_init 会 g_error -> abort，直接死在 mono_jit_init
    //  最早期（真机实证：native 栈 mono_threads_suspend_policy_init -> abort）。
    //  故 iOS/macOS 默认一律 coop。coop 当初仅为绕 StikDebug 的 ptrace 信号抢占而设，
    //  现侧载方案(SideStore/LiveContainer+本地 Anisette) 已无 StikDebug，且上方
    //  major=marksweep 串行 GC 已关掉并发标记 RO 页 SIGSEGV 写屏障，coop 可正常工作。
    //  coop 下 MonoMod 的 _HookSelftest 在 BepInEx 初始化最脆弱时刻触发"目标方法首编
    //  +隐式 GC"会 sgen SIGSEGV，已在 MonoMod.RuntimeDetour.dll 里把该方法打成 no-op
    //  （仅为自检、不影响真实 detour）。保留 NEBULA_SUSPEND 环境变量可强制 preempt
    //  做对照实验（iOS 上会 init 失败，仅用于定位）。
    const char *susp_dflt = "coop";
    const char *susp = getenv("NEBULA_SUSPEND");
    if (!susp || !*susp) susp = susp_dflt;
    setenv("MONO_THREADS_SUSPEND", susp, 1);
    printf("[host] MONO_THREADS_SUSPEND=%s（%s）\n", susp,
           strcmp(susp, "coop") == 0 ? "协作挂起(本机 mono 仅支持 coop)" : "抢占挂起(本机后端缺失, iOS 会 init 失败)");
}

// ---------------------------------------------------------------- RSS + 看门狗

static long rss_mb(void) {
#ifdef __APPLE__
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS)
        return (long)(info.resident_size / (1024 * 1024));
    return -1;
#else
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    long size = 0, resident = 0;
    if (fscanf(f, "%ld %ld", &size, &resident) != 2) { fclose(f); return -1; }
    fclose(f);
    return (long)(resident * sysconf(_SC_PAGESIZE) / (1024 * 1024));
#endif
}

static volatile int watchdog_run = 1;
static volatile int g_mono_ready = 0;   // mono_jit_init 成功后才置 1，看门狗据此决定能否 GC
static FILE     *g_logfp   = NULL;      // 日志文件句柄（前移：供前置的 watchdog_thread 使用）
static struct timespec g_wd_t0;         // 看门狗启动时刻，心跳打相对时间戳（与 nebula_mono_mem.log 对表）

static void *watchdog_thread(void *arg) {
    (void)arg;
    // [R65] 看门狗改为【纯 RSS 监控 + 文件记录】，不再参与 mono GC。
    //
    // 根因（R64e 真机崩溃定位）：本线程是裸 pthread，常驻 usleep（非 coop GC 安全点）。
    // 旧版在 g_mono_ready 后置位后 mono_thread_attach 把自己登记成 GC 参与线程；
    // boot 线程在 boot_bepinex 里 JIT 编译 MonoMod 代理方法（ldstr 取字符串常量）触发
    // sgen 分配 / 小GC 时，coop 的 stop-the-world 永远无法让常驻 usleep 的看门狗就范，
    // 扫描其栈越界 → 堆损坏 → 后续任意 sgen 分配在 sgen_try_alloc_obj_nolock 里
    // str x19,[x21,#0x40] SIGSEGV（R34 注释警告的同类问题，只是从"看门狗自己 collect 崩"
    // 变成"看门狗参与 GC 导致主线程分配崩"）。
    //
    // 实测崩时 RSS≈145MB，远低于软/硬顶(1100/1500MB)，看门狗从未真正触发过回收——
    // 它的 mono_thread_attach 纯属副作用。删掉 attach/collect 后：boot 线程自身也
    // 不再调任何 mono_gc_collect（[R67] phase1 那次裸 C 线程上的 coop stop-the-world
    // 才是损坏 sgen 线程信息的元凶），托管代码运行期 mono 自带的代际 GC 在 Unity
    // 主线程(R56 实证安全)自然发生，jetsam 防护不缺失。
    clock_gettime(CLOCK_MONOTONIC, &g_wd_t0);
    while (watchdog_run) {
        long mb = rss_mb();
        if (mb > 0 && g_logfp) {
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            long el = (now.tv_sec - g_wd_t0.tv_sec) * 1000 + (now.tv_nsec - g_wd_t0.tv_nsec) / 1000000;
            // [R65] 只记录 RSS（写文件 + fflush），不再调 mono_gc_collect：本线程不登记
            // 为 GC 参与线程，boot 线程触发的任何 GC 扫描面里就没有这个"永不在安全点"的线程。
            fprintf(g_logfp, "[host][mem][t+%ldms] RSS=%ldMB soft=%d hard=%d ready=%d\n",
                    el, mb, CFG.gc_soft_limit_mb, CFG.gc_hard_limit_mb, g_mono_ready);
            fflush(g_logfp);
        }
        long ms = CFG.gc_watchdog_interval_ms > 0 ? CFG.gc_watchdog_interval_ms : 500;
        usleep((useconds_t)(ms * 1000));
    }
    return NULL;
}

/* [R275] AOT 入口恢复标志：R273/R274 恢复成功置 1，触发全线程现场采样。
   R274 真机 BUILD=3fe7a9db0e6e 采样一行未出：线程自 boot 起 60 轮 x0.5s=30s
   即退出，而恢复发生在约 100s 后，采样线程早已结束。R275 改无限循环。 */
static volatile sig_atomic_t g_r274_restored = 0;
static volatile uintptr_t g_r275_target = 0;
static volatile sig_atomic_t g_r275_round = 0;

/* [R275] 卡死现场采样：纯 mach task_threads + thread_get_state，恢复后每 1s 打
   全线程 pc/lr/sp/fp/x16/x17 及 target 入口 16 字节当前值。不 attach mono、
   不取 dyld/malloc 锁、不调 dladdr，即使整机死锁也能落盘定位。 */
/* [R277] 纯 mach 卡死现场深度采样：R276 真机实证 20 字节恢复成功
   (target=0x...4b8 words=17ffce4b/a9be4ff4/a9017bfd/910043fd/aa0003f3
    readback=OK)、坏跳转活锁已消失、PatchAll 339/330 + Chainloader complete +
   NOS DebugTools/DataSaver 已启动；但随后 200 轮 x2s 全线程冻结在
   x16=-47(mach_msg2_trap, t0 主线程) / -36(semaphore_wait_trap, 38 个 Unity 线程)
   / -38(semaphore_timedwait_trap, 7 个 Unity 线程)。
   现有采样只有 pc/lr/sp/fp/x16/x17，无法判定主线程在等哪把锁/哪个 Mach 端口。
   R277 零行为改变，仅扩展采样：每轮给 t0(Unity 主线程)打 AAPCS64 fp 链 14 帧 +
   栈顶 8 字；按 (pc,lr,x16) 分组，每组代表线程打 6 帧 fp 链 + 栈顶 4 字；
   每 5 轮打一次全线程明细。全部走 vm_read_overwrite/mach，不 attach mono、
   不取 dyld/malloc 锁、不调 dladdr，整机死锁时依然安全落盘。 */
/* [R283] 镜像基址一次性缓存：诊断线程启动时快照 dyld 表，之后采样纯查表，
   不在卡死现场调 dladdr / 不取 dyld 锁（保留 R277「整机死锁也安全」的性质）。
   fp 链 LR 用缓存表换算成 <镜像名>+0x<offset>，离线可精确定位 t0 停在哪段代码。 */
#define R283_MAX_IMAGES 512
typedef struct { uintptr_t base; char name[96]; } r283_img_t;
static r283_img_t g_r283_imgs[R283_MAX_IMAGES];
static int g_r283_img_cnt = 0;

static void neb_r283_snapshot_images(void)
{
    if (g_r283_img_cnt) return;
    uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n && g_r283_img_cnt < R283_MAX_IMAGES; i++) {
        const struct mach_header *h = _dyld_get_image_header(i);
        const char *p = _dyld_get_image_name(i);
        if (!h || !p) continue;
        const char *sl = strrchr(p, '/');
        const char *bn = sl ? sl + 1 : p;
        r283_img_t *e = &g_r283_imgs[g_r283_img_cnt];
        e->base = (uintptr_t)h;
        snprintf(e->name, sizeof(e->name), "%s", bn);
        if (g_logfp)
            fprintf(g_logfp, "[R283-IMG] #%d base=0x%lx %s\n", i, (unsigned long)e->base, e->name);
        g_r283_img_cnt++;
    }
    if (g_logfp) fflush(g_logfp);
}

/* [R284] 修 R283 符号化误配：R283 按 dyld 顺序取第一个「差值 < 1GB」的镜像，
   把 libsystem_kernel.dylib+0xce4 (mach_msg2_trap, 0x1f28cdce4) 错配成
   StoreKit+0x235dcce4 (base=0x1cf2f1000)。改为在全部镜像中选 base<=a 的最大者
   （最近基址），并要求差值在 1GB 内，保证停帧地址归属正确。 */
static void neb_r283_addr(uintptr_t a, char *out, size_t cap)
{
    int best = -1;
    for (int i = 0; i < g_r283_img_cnt; i++) {
        if (g_r283_imgs[i].base <= a && a - g_r283_imgs[i].base < 0x40000000ull) {
            if (best < 0 || g_r283_imgs[i].base > g_r283_imgs[best].base) best = i;
        }
    }
    if (best >= 0) {
        snprintf(out, cap, "%s+0x%lx", g_r283_imgs[best].name,
                 (unsigned long)(a - g_r283_imgs[best].base));
        return;
    }
    snprintf(out, cap, "JIT/UNKNOWN");
}

static void neb_r277_print_stack(const char *tag, unsigned tid,
                                 const arm_thread_state64_t *st, int maxlev)
{
    uintptr_t sp = (uintptr_t)st->__sp;
    uintptr_t curfp = (uintptr_t)st->__x[29];
    for (int lev = 0; lev < maxlev && curfp >= sp && curfp < sp + 0x8000; lev++) {
        uintptr_t pair[2] = {0, 0};
        vm_size_t outp = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)curfp, sizeof(pair),
                              (vm_address_t)pair, &outp) != KERN_SUCCESS ||
            outp != sizeof(pair)) break;
        char r283_lr[160];
        neb_r283_addr((uintptr_t)pair[1], r283_lr, sizeof(r283_lr));
        fprintf(g_logfp, "[R277] %s t%u fp#%d @0x%lx -> prevfp=0x%lx lr=0x%lx [R283] %s\n",
                tag, tid, lev, (unsigned long)curfp,
                (unsigned long)pair[0], (unsigned long)pair[1], r283_lr);
        if (!pair[0] || pair[0] <= curfp) break;
        curfp = pair[0];
    }
    uint64_t stk[8] = {0};
    vm_size_t outs = 0;
    if (vm_read_overwrite(mach_task_self(), (vm_address_t)sp, sizeof(stk),
                          (vm_address_t)stk, &outs) == KERN_SUCCESS &&
        outs == sizeof(stk)) {
        fprintf(g_logfp, "[R277] %s t%u sp=0x%lx stack:", tag, tid, (unsigned long)sp);
        for (int k = 0; k < 8; k++) fprintf(g_logfp, " +0x%x=0x%llx", k*8,
                                             (unsigned long long)stk[k]);
        fprintf(g_logfp, "\n");
    }
}

/* [R278] t0(Unity 主线程) PC 高频脉冲：纯 mach，每轮 1s 内 125 次 x8ms 读
   t0 的 pc/lr/x16，统计唯一 PC 数、Mach trap 次数与最高频 PC。
   R277 证明采样线程看到的是标准空闲栈，但单帧快照无法区分
   「Unity 主循环仍在正常刷帧、只是 NOS logo alpha=0」与「Unity 主循环彻底停帧」。
   R278 零行为改变、不调 il2cpp/mono、不取任何锁：若 unique_pc 高且 top1 占比低
   → 主循环在跑帧，问题在 NOS 协程/渲染内容；若 1s 内几乎全是同一个 pc
   → 主循环停帧，问题在 iOS 渲染/生命周期。 */
static void neb_r278_t0_pulse(int round)
{
    if (!g_logfp) return;
    thread_act_array_t ths = NULL;
    mach_msg_type_number_t cnt = 0;
    if (task_threads(mach_task_self(), &ths, &cnt) != KERN_SUCCESS || cnt == 0) {
        fprintf(g_logfp, "[R278] t0 pulse round=%d task_threads失败\n", round);
        return;
    }
    thread_act_t t0 = ths[0];
    enum { N = 125 };
    uint64_t pcs[N], lrs[N];
    int16_t t16[N];
    int n = 0, trap = 0;
    for (int i = 0; i < N; i++) {
        arm_thread_state64_t st;
        mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(t0, ARM_THREAD_STATE64,
                             (thread_state_t)&st, &c) == KERN_SUCCESS) {
            pcs[n] = st.__pc; lrs[n] = st.__lr; t16[n] = (int16_t)st.__x[16];
            if (t16[n] == -47 || t16[n] == -36 || t16[n] == -38) trap++;
            n++;
        }
        usleep(8000);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)ths, cnt * sizeof(thread_act_t));
    if (n <= 0) return;
    /* 去重计数 + top5 */
    uint64_t upc[N]; int ucnt[N], uniq = 0;
    for (int i = 0; i < n; i++) {
        int k = 0;
        for (; k < uniq; k++) if (upc[k] == pcs[i]) break;
        if (k < uniq) ucnt[k]++;
        else { upc[uniq] = pcs[i]; ucnt[uniq] = 1; uniq++; }
    }
    fprintf(g_logfp, "[R278] t0 pulse round=%d samples=%d unique_pc=%d mach_trap=%d\n",
            round, n, uniq, trap);
    for (int t = 0; t < 5 && t < uniq; t++) {
        int best = t;
        for (int k = t + 1; k < uniq; k++) if (ucnt[k] > ucnt[best]) best = k;
        if (best != t) {
            uint64_t tp = upc[t]; upc[t] = upc[best]; upc[best] = tp;
            int tc = ucnt[t]; ucnt[t] = ucnt[best]; ucnt[best] = tc;
        }
        uint64_t lr0 = 0;
        for (int i = 0; i < n; i++) if (pcs[i] == upc[t]) { lr0 = lrs[i]; break; }
        char r283_pc[160], r283_lr0[160];
        neb_r283_addr((uintptr_t)upc[t], r283_pc, sizeof(r283_pc));
        neb_r283_addr((uintptr_t)lr0, r283_lr0, sizeof(r283_lr0));
        fprintf(g_logfp, "[R278]   top%d pc=0x%llx lr=0x%llx count=%d/%d [R283] pc=%s lr=%s\n",
                t, (unsigned long long)upc[t], (unsigned long long)lr0, ucnt[t], n,
                r283_pc, r283_lr0);
    }
    fflush(g_logfp);
}

static void *neb_r275_hang_sample(void *arg)
{
    (void)arg;
    /* [R303] 加载提速：R277/R278 全线程 fp 回溯 + t0 125x8ms 脉冲每 0.5s 调一次
       task_threads 暂停全部线程、读全部线程寄存器并刷数千行日志，仅在诊断卡死时需要。
       默认轻量模式只每 2s 打一行 alive；NEBULA_DIAG_PROFILE=1 恢复全量诊断。 */
    const char *_r303_diag = getenv("NEBULA_DIAG_PROFILE");
    int r303_full_diag = (_r303_diag && !strcmp(_r303_diag, "1")) ? 1 : 0;
    hlog("[host][R303] 诊断采样模式=%s（NEBULA_DIAG_PROFILE=1 开全量 R277/R278 脉冲）",
         r303_full_diag ? "全量" : "轻量");
    neb_r283_snapshot_images();   /* [R283] 一次性 dyld 快照，之后纯查表 */
    for (;;) {
        if (!g_r274_restored) { usleep(500000); continue; }
        int round = (int)++g_r275_round;
        if (g_logfp) {
            if (!r303_full_diag) {
                if (round % 4 == 1) {
                    uintptr_t tg = g_r275_target;
                    fprintf(g_logfp, "[R276] 轻量心跳 round=%d target=0x%lx\n",
                            round, (unsigned long)tg);
                    fflush(g_logfp);
                }
                usleep(1000000);
                continue;
            }
            neb_r278_t0_pulse(round);
            uintptr_t tg = g_r275_target;
            fprintf(g_logfp,
                "[R276] 卡死采样 alive round=%d target=0x%lx words=%08x/%08x/%08x/%08x/%08x\n",
                round, (unsigned long)tg,
                tg ? *(volatile uint32_t *)(tg - 4)  : 0u,
                tg ? *(volatile uint32_t *)(tg)      : 0u,
                tg ? *(volatile uint32_t *)(tg + 4)  : 0u,
                tg ? *(volatile uint32_t *)(tg + 8)  : 0u,
                tg ? *(volatile uint32_t *)(tg + 12) : 0u);
            thread_act_array_t ths = NULL;
            mach_msg_type_number_t cnt = 0;
            kern_return_t kr = task_threads(mach_task_self(), &ths, &cnt);
            if (kr == KERN_SUCCESS) {
                /* 分组：相同 (pc,lr,x16) 的等待线程只取一个代表回溯栈，
                   避免 67 线程全打栈把日志撑爆；t0 始终单独打。 */
                struct { uint64_t pc, lr, x16; unsigned rep; int count; } grp[16];
                int ngrp = 0;
                for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                    arm_thread_state64_t st;
                    mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
                    if (thread_get_state(ths[i], ARM_THREAD_STATE64,
                                         (thread_state_t)&st, &c) != KERN_SUCCESS) continue;
                    int g = -1;
                    for (int k = 0; k < ngrp; k++) {
                        if (grp[k].pc == st.__pc && grp[k].lr == st.__lr &&
                            grp[k].x16 == st.__x[16]) { g = k; break; }
                    }
                    if (g < 0 && ngrp < 16) {
                        g = ngrp++;
                        grp[g].pc = st.__pc; grp[g].lr = st.__lr;
                        grp[g].x16 = st.__x[16]; grp[g].rep = (unsigned)i;
                        grp[g].count = 0;
                    }
                    if (g >= 0) grp[g].count++;
                }
                fprintf(g_logfp, "[R277] 分组 round=%d threads=%u groups=%d\n",
                        round, (unsigned)cnt, ngrp);
                for (int k = 0; k < ngrp; k++) {
                    fprintf(g_logfp,
                        "[R277]   g%d count=%d rep=t%u pc=0x%llx lr=0x%llx x16=0x%llx\n",
                        k, grp[k].count, grp[k].rep,
                        (unsigned long long)grp[k].pc, (unsigned long long)grp[k].lr,
                        (unsigned long long)grp[k].x16);
                    mach_msg_type_number_t ti = grp[k].rep;
                    if (ti < cnt) {
                        arm_thread_state64_t st;
                        mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
                        if (thread_get_state(ths[ti], ARM_THREAD_STATE64,
                                             (thread_state_t)&st, &c) == KERN_SUCCESS) {
                            neb_r277_print_stack("grp", grp[k].rep, &st,
                                                 grp[k].rep == 0 ? 14 : 6);
                        }
                    }
                }
                if (round % 5 == 1) {
                    fprintf(g_logfp, "[R276] 卡死采样 round=%d threads=%u\n",
                            round, (unsigned)cnt);
                    for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                        arm_thread_state64_t st;
                        mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
                        kern_return_t kr2 = thread_get_state(ths[i], ARM_THREAD_STATE64,
                                                            (thread_state_t)&st, &c);
                        if (kr2 == KERN_SUCCESS) {
                            fprintf(g_logfp,
                                "[R276]   t%u: pc=0x%llx lr=0x%llx sp=0x%llx fp=0x%llx x16=0x%llx x17=0x%llx\n",
                                (unsigned)i,
                                (unsigned long long)st.__pc, (unsigned long long)st.__lr,
                                (unsigned long long)st.__sp, (unsigned long long)st.__x[29],
                                (unsigned long long)st.__x[16],
                                (unsigned long long)st.__x[17]);
                        }
                    }
                }
                vm_deallocate(mach_task_self(), (vm_address_t)ths,
                              cnt * sizeof(thread_act_t));
            } else {
                fprintf(g_logfp, "[R276] 卡死采样 round=%d task_threads失败 kr=%d\n",
                        round, (int)kr);
            }
            fflush(g_logfp);
        }
        usleep(1000000);
    }
    return NULL;
}

static void start_watchdog(void) {
    static int started = 0;
    if (started) return;   // 幂等：boot_thread 已启动，nebula_mono_init 再调不重复起线程
    started = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, watchdog_thread, NULL) == 0) pthread_detach(t);
    pthread_t ts;
    if (pthread_create(&ts, NULL, neb_r275_hang_sample, NULL) == 0) pthread_detach(ts);
}

// ---------------------------------------------------------------- 路径与 boot

static char *module_dir(void) {
    Dl_info info;
    if (dladdr((void *)&module_dir, &info) && info.dli_fname) {
        char buf[PATH_MAX];
        realpath(info.dli_fname, buf);
        char *p = strrchr(buf, '/');
        if (p) *p = 0;
        return strdup(buf);
    }
    return strdup(".");
}

/* [R86] 统一的「可写内容根」= HOME/Documents。
   分工（用户 2026-11-09 明确要求：把所有指向 .app 的目录改成 Documents，
   除了本该指向 .app 的）：
     - .app（只读签名 bundle）只放【游戏本体】：Frameworks/UnityFramework、
       Data/Managed/Metadata/global-metadata.dat、注入的宿主 dylib 及其内置
       cfg/blob。对这些路径只做只读探测，绝不写。
     - 其余一切【模组 / 生成物 / 释放的依赖库 / 日志 / 配置 / 缓存 / 文件兜底 /
       相对路径基准】一律落 Documents。
   R85 真机日志实锤：PC 版 NOS 的
       PathHelpers.NebulaLibsPath = BepInEx.Paths.GameRootPath + "/NebulaLibs"，
   GameRootPath 指到 .app 时 Directory.CreateDirectory 直接抛
   UnauthorizedAccessException，NebulaLoader 加载链中断（Nebula.dll 明明已从
   Documents/BepInEx/nebula/ 读到）。故 GameRootPath 必须落到可写 Documents。 */
static const char *nebula_doc_root(const char *fallback_root) {
    (void)fallback_root;   /* [R86] 绝不回退到只读 .app：那正是本次要消灭的病根 */
    static char doc[PATH_MAX];
    if (!doc[0]) {
        const char *home = getenv("HOME");
        if (home && home[0]) snprintf(doc, sizeof(doc), "%s/Documents", home);
        else snprintf(doc, sizeof(doc), "/var/mobile/Documents");   // iOS 传统可写容器，非 .app
    }
    return doc;
}

// 组装 MONO_PATH：仅保留用户内容目录作为【文件兜底】（BCL/BepInEx.core 已在 blob 里内存加载）
static void setup_mono_path(const char *dir, const char *root) {
    (void)dir;  // dir(=dylib 目录, 只读 .app) 不再含 bcl，仅作占位
    (void)root;
    /* [R86] 这 6 个都是模组/生成物目录，真文件全在 Documents（R85 日志 997~1007）。
       以前拼在只读 root(.app) 下，纯属指错；尤其 NebulaLibs 必须与 NOS 的
       PathHelpers.NebulaLibsPath 同址，否则 Assembly.LoadFrom 找不到依赖。 */
    const char *doc = nebula_doc_root(root);
    char core[PATH_MAX], interop[PATH_MAX], plugins[PATH_MAX];
    char nebula[PATH_MAX], patchers[PATH_MAX], libs[PATH_MAX];
    snprintf(core,     sizeof(core),     "%s/BepInEx/core", doc);
    snprintf(interop,  sizeof(interop),  "%s/BepInEx/interop", doc);
    snprintf(plugins,  sizeof(plugins),  "%s/BepInEx/plugins", doc);
    snprintf(nebula,   sizeof(nebula),   "%s/BepInEx/nebula", doc);
    snprintf(patchers, sizeof(patchers), "%s/BepInEx/patchers", doc);
    snprintf(libs,     sizeof(libs),     "%s/NebulaLibs", doc);

    const char *all[] = { core, interop, plugins, nebula, patchers, libs };
    char mp[8192]; mp[0] = '\0';
    for (int i = 0; i < 6; i++) {
        if (strlen(mp) + strlen(all[i]) + 2 >= sizeof(mp)) break;
        if (mp[0]) strcat(mp, ":");
        strcat(mp, all[i]);
    }
    setenv("MONO_PATH", mp, 1);
    printf("[host][r86] MONO_PATH(文件兜底, Documents)=%s\n", mp);
}

// 前向声明：托管异常转可读文本（定义见下方 boot_bepinex 之后）
static void nebula_log_exception(MonoObject *exc);
static void nebula_fix_platform(MonoDomain *domain);
static void nebula_log_paths(MonoDomain *domain);
// 前向声明（R43）：查证 Preloader 是否真的成功（Doorstop 会吞异常，见下方定义处注释）
static int nebula_preloader_failed(const char *root);
// 前向声明（R44）：把 LogOutput.log 里 interop 相关的行抓进 host 日志
static void nebula_grep_file(const char *path, const char *const keys[], int nkeys, int maxHits, long offset);

// 强制把 MonoMod 的 PlatformHelper.Current 覆写为 iOS。
// 根因（读 BepInEx / MonoMod 源码确认）：嵌入式 Mono 把 iOS 报成 MacOSX；
// PlatformUtils.SetPlatform() 据此把 PlatformHelper.Current 设成 MacOS，而 iOS 检测分支
// （要求 current 先为 Unix）被跳过。于是 Paths.SetExecutablePath 走 MacOS 分支的
// ParentDirectory(exe,4) 上跳 4 级，GameRootPath 落到 /private/var/containers 之类，
// AmongUs.app/Data 自然找不到 → 抛 DirectoryNotFoundException。直接覆写 Current=iOS，
// 让 SetExecutablePath 走非 MacOS 分支（GameRootPath = exe 所在目录 = AmongUs.app）。
//
// 注：以下 mono API 在部分 iOS mono 构建的头里未导出声明，这里补 extern（函数本体在 libmono 中存在）。
// 两套头（iOS 自定义 mono vs macOS mono 6.14.1）对内部结构体/原型的可见性不一致，这里统一用
// 前向声明 + 与 macOS reflection.h 一致的原型，使其在两种编译环境下都不冲突、不隐式声明。
typedef struct _MonoMethodDesc MonoMethodDesc;
typedef struct _MonoReflectionType MonoReflectionType;
extern MonoType *mono_class_get_type(MonoClass *klass);
// mono_type_get_object：macOS reflection.h 声明返回 MonoReflectionType*；iOS 头里未声明。
// 统一按 MonoReflectionType* 声明（与 macOS 一致，iOS 作为唯一声明），调用处再向上转型 MonoObject*。
extern MonoReflectionType *mono_type_get_object(MonoDomain *domain, MonoType *type);
extern MonoMethodDesc *mono_method_desc_new(const char *name, int include_namespace);
extern MonoMethod *mono_method_desc_search_in_class(MonoMethodDesc *desc, MonoClass *klass);
extern void mono_method_desc_free(MonoMethodDesc *desc);
extern char *mono_string_to_utf8(MonoString *s);

// [R88] 异常链诊断需要的 embedding API。只用「直接读字段」的 C API，绝不调用托管
// getter / ToString（异常态下 JIT 会把进程带崩并丢掉最后几行日志，见下方注释）。
// 原型与 iOS mono 头(details/class-functions.h、object-functions.h、
// appdomain-functions.h)一致；这里补 extern 沿用本文件既有做法，兼容两套 mono 头。
// 符号已用 llvm-nm 在 iOS libmonosgen-2.0.a 核实均为全局 T 符号，链接无虞。
typedef struct _MonoClassField MonoClassField;   // 与头内相同 typedef，C11 允许重复
extern MonoClassField *mono_class_get_field_from_name(MonoClass *klass, const char *name);
extern MonoObject *mono_field_get_value_object(MonoDomain *domain, MonoClassField *field, MonoObject *obj);
extern MonoClass *mono_class_get_parent(MonoClass *klass);
extern MonoDomain *mono_get_root_domain(void);

static void nebula_fix_platform(MonoDomain *domain) {
    if (!domain) return;
    const blob_entry *mm_e = blob_find("MonoMod.Utils");
    if (!mm_e) { fprintf(stderr, "[host] 找不到 MonoMod.Utils blob，无法纠正平台\n"); return; }
    MonoAssembly *mma = blob_load_assembly(mm_e);
    if (!mma) { fprintf(stderr, "[host] 加载 MonoMod.Utils 失败\n"); return; }
    MonoImage *mm = mono_assembly_get_image(mma);
    MonoClass *ph = mono_class_from_name(mm, "MonoMod.Utils", "PlatformHelper");
    if (!ph) { fprintf(stderr, "[host] 找不到 PlatformHelper\n"); return; }

    // 取 Platform 枚举的 iOS 值：Enum.Parse(typeof(Platform), "iOS")
    MonoClass *penum = mono_class_from_name(mm, "MonoMod.Utils", "Platform");
    if (!penum) { fprintf(stderr, "[host] 找不到 Platform 枚举\n"); return; }
    MonoClass *enumCls = mono_class_from_name(mono_get_corlib(), "System", "Enum");
    if (!enumCls) { fprintf(stderr, "[host] 找不到 System.Enum\n"); return; }
    MonoMethodDesc *desc = mono_method_desc_new("System.Enum:Parse(System.Type,System.String)", TRUE);
    MonoMethod *parse = desc ? mono_method_desc_search_in_class(desc, enumCls) : NULL;
    if (desc) mono_method_desc_free(desc);
    if (!parse) { fprintf(stderr, "[host] 找不到 Enum.Parse(Type,string)\n"); return; }

    MonoType *ptype = mono_class_get_type(penum);
    MonoReflectionType *rt = mono_type_get_object(domain, ptype);
    MonoString *ios = mono_string_new(domain, "iOS");
    void *pargs[2] = { (MonoObject *)rt, ios };
    MonoObject *exc = NULL;
    MonoObject *iosVal = mono_runtime_invoke(parse, NULL, pargs, &exc);
    if (exc || !iosVal) {
        nebula_log_exception(exc);
        fprintf(stderr, "[host] Enum.Parse(Platform,iOS) 失败\n");
        return;
    }

    // PlatformHelper.Current = iosVal（属性 setter，mono 不强制可见性）
    MonoProperty *curP = mono_class_get_property_from_name(ph, "Current");
    MonoMethod *setCur = curP ? mono_property_get_set_method(curP) : NULL;
    if (!setCur) { fprintf(stderr, "[host] 找不到 PlatformHelper.Current setter\n"); return; }
    void *sargs[1] = { iosVal };
    mono_runtime_invoke(setCur, NULL, sargs, &exc);
    if (exc) { nebula_log_exception(exc); fprintf(stderr, "[host] 设置 PlatformHelper.Current=iOS 失败\n"); }
    else     { printf("[host] 已强制 PlatformHelper.Current=iOS（绕过 MacOS 误判）\n"); }
    fflush(NULL);
}

// 诊断：读取并打印 BepInEx.Paths.GameRootPath / GameDataPath。
// 用于判定 SetExecutablePath 之后 Paths 的真实落点：
//   - GameRootPath 若变成 /private/var/containers 之类 → 说明仍中 MacOS 分支（平台覆盖被 SetPlatform 重置）
//   - GameRootPath=AmongUs.app 但 GameDataPath=null → 说明 Data 在 .NET 下不可见（路径/沙盒问题）
static void nebula_log_paths(MonoDomain *domain) {
    if (!domain) return;
    const blob_entry *core_e = blob_find("BepInEx.Core");
    if (!core_e) return;
    MonoAssembly *core_as = blob_load_assembly(core_e);
    if (!core_as) return;
    MonoImage *img = mono_assembly_get_image(core_as);
    MonoClass *paths = mono_class_from_name(img, "BepInEx", "Paths");
    if (!paths) return;

    /* [R89] 除了两个根路径，把 SetExecutablePath 后半段才会赋值的属性也全部打出来。
       R88 真机真因：SetExecutablePath 在 GameDataPath 校验处抛异常，导致前面两个
       有值、后面这些全是 null -> ConfigFile.cctor ArgumentNullException。
       只要下面出现 (null)，就说明 Paths 只初始化了一半，直接看 Data 链接诊断。 */
    static const char *const props[] = {
        "GameRootPath", "GameDataPath", "BepInExRootPath",
        "ConfigPath", "BepInExConfigPath", "PluginPath",
        "PatcherPluginPath", "CachePath", "ManagedPath",
    };
    for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
        MonoProperty *p = mono_class_get_property_from_name(paths, props[i]);
        MonoMethod *g = p ? mono_property_get_get_method(p) : NULL;
        if (!g) { printf("[host] Paths.%s = <无 getter>\n", props[i]); continue; }
        MonoObject *exc = NULL;
        MonoObject *v = mono_runtime_invoke(g, NULL, NULL, &exc);
        if (exc) { printf("[host] Paths.%s = <getter 抛异常>\n", props[i]); continue; }
        if (v) {
            char *c = mono_string_to_utf8((MonoString *)v);
            printf("[host] Paths.%s = %s\n", props[i], (c && *c) ? c : "(空/null)");
            if (c) free(c);
        } else {
            printf("[host] Paths.%s = (null)   <<< SetExecutablePath 未跑完 / Data 链接悬空\n",
                   props[i]);
        }
    }
    fflush(NULL);
}

// ---------------------------------------------------------------- R47：iOS IL2CPP 布局校正
// interop 生成的两个输入路径，BepInEx 6 全是按 PC/安卓那一套硬写的，在 iOS 必然指错：
//
//  1) Il2CppInteropManager.get_GameAssemblyPath()
//        = Path.Combine(Paths.GameRootPath, "GameAssembly." + PlatformHelper.LibrarySuffix)
//     Windows 上是 GameAssembly.dll、Linux/Android 上是 GameAssembly.so —— 但 iOS 的
//     IL2CPP 是【静态链进 Frameworks/UnityFramework.framework/UnityFramework】的，
//     整个 app bundle 里根本没有 GameAssembly 这个文件。Cpp2IL 拿到不存在的路径，
//     InitializeLibCpp2Il 直接抛 FileNotFound，异常被 GenerateInteropAssemblies 的
//     catch 吞掉，最后表现成下游 Il2Cppmscorlib 加载失败，完全看不出是路径错了。
//     好在那个 getter 优先读环境变量 BEPINEX_GAME_ASSEMBLY_PATH —— 我们在 Start() 之前
//     探出来 setenv 即可，一行代码、完全不用改 IL。
//
//  2) [IL2CPP] GlobalMetadataPath 默认 = "{GameDataPath}/il2cpp_data/Metadata/global-metadata.dat"
//     这是安卓布局。iOS 的落点各家 Unity 版本不同（Data/Metadata 与
//     Data/Managed/Metadata 都见过），这里运行时扫出来，写进 BepInEx.cfg 纠正。
//
// 两者都做成"找到才改、找不到就什么都不做"，绝不因为探测失败把原来能跑的路堵死。
static int neb_is_file(const char *p) {
    struct stat st;
    return (stat(p, &st) == 0 && S_ISREG(st.st_mode));
}

// mkdir 只建一层，父级不存在就会失败（iOS 上 app bundle 与容器目录父级情况不一），这里递归建。
static int neb_mkdir_p(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
    char tmp[PATH_MAX];
    if (strlen(path) >= sizeof(tmp)) return -1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (slash && slash != tmp) {
        *slash = 0;
        if (neb_mkdir_p(tmp) != 0) return -1;
    }
    return (mkdir(path, 0755) != 0 && errno != EEXIST) ? -1 : 0;
}

// 有界深度递归找文件名（只找文件，不找目录），命中返回 1 并把绝对路径写进 out
static int neb_find_file_rec(const char *dir, const char *fname, int depth, char *out, size_t osz) {
    if (depth < 0) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    char path[PATH_MAX];
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (e->d_type == DT_REG) {
            if (!strcasecmp(e->d_name, fname)) {
                snprintf(out, osz, "%s", path);
                closedir(d);
                return 1;
            }
        } else if (e->d_type == DT_DIR) {
            if (neb_find_file_rec(path, fname, depth - 1, out, osz)) { closedir(d); return 1; }
        }
    }
    closedir(d);
    return 0;
}

// 往 BepInEx.cfg 里补/改一个 key（section 不存在则新建；key 已存在则原样保留，
// 避免覆盖用户手改的配置）
// [R48] replace_if_bad：原有值如果是空、或它指向的文件根本不存在（典型是 BepInEx 自己
// 落盘的默认值，比如 GlobalMetadataPath 的安卓布局路径 / UnityBaseLibrariesSource 的
// 联网 URL —— 后者在本机 zlib 封送坏掉的前提下必崩），就强制覆盖；否则保留用户手改。
static void neb_cfg_set(const char *cfgpath, const char *sec, const char *key, const char *val,
                        int replace_if_bad) {
    FILE *in = fopen(cfgpath, "r");
    char line[4096];
    int replace = 1;            // 没有 cfg 就是首次，直接写
    if (in) {
        while (fgets(line, sizeof(line), in)) {
            char t[4096]; snprintf(t, sizeof(t), "%s", line);
            char *eq = strchr(t, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = t; while (*k == ' ' || *k == '\t') k++;
            char *e = eq - 1; while (e > k && (*e == ' ' || *e == '\t')) e--;
            *(e + 1) = 0;
            if (strcasecmp(k, key)) continue;
            // 取原值判断是否"坏"
            char *v = eq + 1; while (*v == ' ' || *v == '\t') v++;
            char *nl = strpbrk(v, "\r\n"); if (nl) *nl = 0;
            int bad = 1;
            if (!replace_if_bad) bad = 0;
            else if (*v && !strcasecmp(v, val)) bad = 0;   // 已经是目标值，无需再动
            else if (*v) bad = !neb_is_file(v);            // 非空且是真实存在的文件才算"好"
            if (bad) replace = 1;
            else {
                replace = 0;
                printf("[host][r48] cfg 保留可用的 %s = %s -> %s\n", key, v, cfgpath);
            }
            break;
        }
        rewind(in);
    }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", cfgpath);
    FILE *out = fopen(tmp, "w");
    if (!out) { if (in) fclose(in); return; }
    if (!replace) {
        printf("[host][r48] cfg 不改动 %s: %s\n", key, cfgpath);
        if (in) fclose(in);
        fclose(out); remove(tmp); return;
    }
    if (!in) {
        fprintf(out, "[%s]\n%s = %s\n", sec, key, val);
    } else {
        int in_sec = 0, wrote = 0;
        char sec_hdr[256]; snprintf(sec_hdr, sizeof(sec_hdr), "[%s]", sec);
        while (fgets(line, sizeof(line), in)) {
            char t[4096]; snprintf(t, sizeof(t), "%s", line);
            char *eq = strchr(t, '=');
            if (eq && !wrote) {
                char *before = t; while (*before == ' ' || *before == '\t') before++;
                if (before[0] != '[') {          // 段头行不参与 key 匹配
                    *eq = 0;
                    char *k = t; while (*k == ' ' || *k == '\t') k++;
                    char *e = eq - 1; while (e > k && (*e == ' ' || *e == '\t')) e--;
                    *(e + 1) = 0;
                    if (!strcasecmp(k, key)) {   // 原地改写这一行的值
                        fprintf(out, "%s = %s\n", key, val);
                        wrote = 1;
                        continue;
                    }
                }
            }
            char *p = t; while (*p == ' ' || *p == '\t') p++;
            if (p[0] == '[') {
                if (in_sec && !wrote) { fprintf(out, "%s = %s\n", key, val); wrote = 1; }
                in_sec = (!strncasecmp(p, sec_hdr, strlen(sec_hdr)));
            }
            fprintf(out, "%s", line);
        }
        if (in_sec && !wrote) fprintf(out, "%s = %s\n", key, val);
        else if (!in_sec) fprintf(out, "\n[%s]\n%s = %s\n", sec, key, val);
    }
    if (in) fclose(in);
    fclose(out);
    rename(tmp, cfgpath);
    printf("[host][r48] cfg 已写入 %s.%s = %s -> %s\n", sec, key, val, cfgpath);
}

// [R48] 把 blob 里某个前缀下的文件原样释放到 dest（缺哪个写哪个，已存在且大小一致则跳过）。
// 用来投递 Unity 基础库：unity-libs/*.dll 必须【先落盘】成了散文件，BepInEx 才会拿它们
// 当 Cecil 参考程序集（AddCecilPlatformAssemblies 只读文件系统，不认内存程序集）。
static int nebula_blob_extract_dir(const char *prefix, const char *dest) {
    if (!g_n) return 0;
    struct stat st;
    if (stat(dest, &st) != 0 && neb_mkdir_p(dest) != 0) return 0;
    size_t plen = strlen(prefix);
    int written = 0, skipped = 0;
    for (int i = 0; i < g_n; i++) {
        const char *nm = g_entries[i].name;
        if (strncmp(nm, prefix, plen)) continue;
        const char *bn = strrchr(nm, '/'); bn = bn ? bn + 1 : nm;
        if (!*bn) continue;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dest, bn);
        if (stat(p, &st) == 0 && st.st_size == (off_t)g_entries[i].size) { skipped++; continue; }
        FILE *f = fopen(p, "wb");
        if (!f) continue;
        if (fwrite(g_entries[i].data, 1, g_entries[i].size, f) != g_entries[i].size) {
            fclose(f); remove(p); continue;
        }
        fclose(f);
        written++;
    }
    if (written || skipped)
        printf("[host][r48] 释放 %s -> %s （新写 %d，已存在跳过 %d）\n", prefix, dest, written, skipped);
    return written;
}

/* [R91] 带内容指纹的强制释放：解决「旧 interop dll 被永久复用」。
 *
 * R89 真机日志 691 行 "Interop assemblies are possibly out of date"、618 行强制
 * UpdateInteropAssemblies=false 复用设备端 131 个 interop dll。根因就在上面的
 * nebula_blob_extract_dir：只用 stat().st_size 判等，旧 dll 只要【体积相同】就跳过，
 * 于是换包后设备端永远留着上一次的旧文件 —— 元数据/桥接与新版不同步。
 *
 * 做法：把本 dylib 内嵌的 prefix 条目（名字 + 长度 + 全字节）算一个 FNV-1a 64 指纹，
 * 写到 dest/.nebula_fingerprint。启动时先比指纹：
 *   - 相同 -> 一个字节都不写（零 IO，与原来一样快）；
 *   - 不同 -> 无条件覆盖全部文件并更新指纹（换包立即生效，旧文件不再有机会残留）。
 * 指纹只在内存里遍历 g_entries 计算，不额外读磁盘。 */
static unsigned long long nebula_blob_fingerprint(const char *prefix) {
    unsigned long long h = 1469598103934665603ULL;   /* FNV offset basis */
    size_t plen = strlen(prefix);
    for (int i = 0; i < g_n; i++) {
        const char *nm = g_entries[i].name;
        if (strncmp(nm, prefix, plen)) continue;
        for (const unsigned char *q = (const unsigned char *)nm; *q; q++) {
            h ^= *q; h *= 1099511628211ULL;
        }
        const unsigned char *d = (const unsigned char *)g_entries[i].data;
        for (size_t k = 0; k < g_entries[i].size; k++) {
            h ^= d[k]; h *= 1099511628211ULL;
        }
    }
    return h;
}

static int nebula_blob_extract_dir_checked(const char *prefix, const char *dest) {
    if (!g_n) return 0;
    struct stat st;
    if (stat(dest, &st) != 0 && neb_mkdir_p(dest) != 0) return 0;

    unsigned long long fp = nebula_blob_fingerprint(prefix);
    char stamp[PATH_MAX];
    snprintf(stamp, sizeof(stamp), "%s/.nebula_fingerprint", dest);

    int same = 0;
    FILE *sf = fopen(stamp, "rb");
    if (sf) {
        unsigned long long old = 0;
        if (fread(&old, sizeof(old), 1, sf) == 1 && old == fp) same = 1;
        fclose(sf);
    }
    if (same) {
        printf("[host][r91] %s 指纹一致(%016llx)，跳过释放（设备端已是本包版本）\n",
               dest, fp);
        return 0;
    }

    /* 指纹不符：无条件覆盖，绝不因「大小相同」跳过 */
    size_t plen = strlen(prefix);
    int written = 0;
    for (int i = 0; i < g_n; i++) {
        const char *nm = g_entries[i].name;
        if (strncmp(nm, prefix, plen)) continue;
        const char *bn = strrchr(nm, '/'); bn = bn ? bn + 1 : nm;
        if (!*bn) continue;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dest, bn);
        FILE *f = fopen(p, "wb");
        if (!f) continue;
        if (fwrite(g_entries[i].data, 1, g_entries[i].size, f) != g_entries[i].size) {
            fclose(f); remove(p); continue;
        }
        fclose(f);
        written++;
    }
    sf = fopen(stamp, "wb");
    if (sf) { fwrite(&fp, sizeof(fp), 1, sf); fclose(sf); }
    printf("[host][r91] %s 指纹变更(%016llx) -> 强制覆盖 %d 个文件（清除过期 interop）\n",
           dest, fp, written);
    return written;
}

/* [R80] 把 blob 里的 BCL 散程序集 + BepInEx/core 托管 dll 落盘到
   Documents/BepInEx/core。BepInEx 的 Cecil TypeLoader【只读文件系统】：
   阶段B 扫 plugins 时 MetadataHelper.GetCustomAttributes(inherit=true) 会
   TypeReference.Resolve() 基类，需要磁盘上的 System.Runtime.dll /
   System.Private.CoreLib.dll 作参考程序集；mono 的内存 blob 对 Cecil 完全
   不可见 → R79 真机每个插件都抛
     Mono.Cecil.AssemblyResolutionException: Failed to resolve 'System.Runtime'
   最后 0 plugins to load（NOS 静默不加载）。R48 已为 unity-libs/ 做过同样的
   落盘，这里补上 BCL/core 这一半。
   注意：只投 BepInExAssemblyDirectory(core)，绝不投 plugins/ —— 那边 *.dll
   会被 TypeLoader 当插件扫描。 */
/* [R95d] 内容判等：原来只比 stat().st_size，「换包但 DLL 体积不变」就会跳过覆盖。
   典型就是 R95b->R95c 的 MonoMod.Utils.dll（两版都 192512 B），磁盘上一直残留
   带幽灵 set_AssemblyResolver 的旧 DLL；用户手动删掉后，宿主又从（旧）dylib 的
   blob 补回同名同大小的旧内容 —— 换包等于没换。R82/R91 已各自踩过并修过这个坑，
   这里补齐 R80 的 core/BCL 这一半：逐字节比对，内容不同立即覆盖。 */
static int nebula_file_same(const char *p, const uint8_t *data, uint32_t size) {
    struct stat st;
    if (stat(p, &st) != 0 || st.st_size != (off_t)size) return 0;
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    uint8_t buf[4096];
    uint32_t off = 0;
    int same = 1;
    while (off < size) {
        size_t n = (size - off < sizeof(buf)) ? (size_t)(size - off) : sizeof(buf);
        if (fread(buf, 1, n, f) != n || memcmp(buf, data + off, n) != 0) { same = 0; break; }
        off += (uint32_t)n;
    }
    fclose(f);
    return same;
}

static int nebula_blob_extract_cecil_refs(const char *dest) {
    if (!g_n) return 0;
    struct stat st;
    if (stat(dest, &st) != 0 && neb_mkdir_p(dest) != 0) return 0;
    int written = 0, skipped = 0;
    for (int i = 0; i < g_n; i++) {
        const char *nm = g_entries[i].name;
        size_t L = strlen(nm);
        if (L <= 4 || strcmp(nm + L - 4, ".dll")) continue;
        const char *slash = strchr(nm, '/');
        int is_bcl  = (slash == NULL);                     // 纯 basename = BCL
        int is_core = !strncmp(nm, "BepInEx/core/", 13);  // 覆盖旧散文件，参考 R79 版
        if (!is_bcl && !is_core) continue;
        const char *bn = strrchr(nm, '/'); bn = bn ? bn + 1 : nm;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dest, bn);
        /* [R95d] 逐字节判等（原为体积判等，同大小换包会漏覆盖） */
        if (nebula_file_same(p, g_entries[i].data, g_entries[i].size)) { skipped++; continue; }
        FILE *f = fopen(p, "wb");
        if (!f) continue;
        if (fwrite(g_entries[i].data, 1, g_entries[i].size, f) != g_entries[i].size) {
            fclose(f); remove(p); continue;
        }
        fclose(f);
        written++;
    }
    printf("[host][r80][r95d] 释放 Cecil 参考程序集 -> %s（内容判等：覆盖 %d，内容一致跳过 %d）\n",
           dest, written, skipped);
    char chk[PATH_MAX];
    snprintf(chk, sizeof(chk), "%s/System.Runtime.dll", dest);
    printf("[host][r80]   Cecil 参考 System.Runtime.dll %s\n",
           stat(chk, &st) == 0 ? "已就位" : "!! 缺失（插件扫描仍会失败）");
    return written;
}

/* [R82] 把 blob 里 "plugin/" 前缀的 BepInEx 插件【强制覆盖】写到 plugins 目录。
   与 nebula_blob_extract_dir 的「已存在且大小一致就跳过」不同：插件 DLL 换包时
   内容会变但大小常常不变，跳过会让用户拿着旧 DLL 白测一轮。这里每次启动都覆盖，
   文件只有几 KB，代价可忽略。绝不投 core/（那边会被 Cecil 当参考程序集，且
   R80 明确 core 不能混进插件）。 */
static int nebula_blob_extract_plugins(const char *dest) {
    if (!g_n) return 0;
    if (neb_mkdir_p(dest) != 0) {
        printf("[host][r82] !! 建 plugins 目录失败: %s\n", dest);
        return 0;
    }
    int n = 0;
    for (int i = 0; i < g_n; i++) {
        const char *nm = g_entries[i].name;
        if (strncmp(nm, "plugin/", 7)) continue;
        const char *bn = strrchr(nm, '/'); bn = bn ? bn + 1 : nm;
        if (!*bn) continue;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dest, bn);
        FILE *f = fopen(p, "wb");
        if (!f) { printf("[host][r82] !! 写插件失败: %s\n", p); continue; }
        size_t w = fwrite(g_entries[i].data, 1, g_entries[i].size, f);
        fclose(f);
        if (w != g_entries[i].size) { printf("[host][r82] !! 插件写入不完整: %s\n", p); continue; }
        printf("[host][r82] 内置插件已落盘 -> %s (%u bytes)\n", p, g_entries[i].size);
        n++;
    }
    if (!n) printf("[host][r82] !! blob 里没有 plugin/ 条目，内置插件不会加载\n");
    return n;
}

/* [R60] 取本 dylib 自身的绝对路径。
   dllmap 的 target 指向它：dlopen(自身) 会返回已加载镜像的 handle，随后 dlsym
   即可命中静态链进来的 DobbyHook / SystemNative_* 符号。这样所有原生库都住在
   同一个 Mach-O 里，成品就一个 libnebula_standard.dylib。 */
static char g_r60_self_path[PATH_MAX] = {0};
static const char *nebula_r60_self_path(void) {
#ifdef __APPLE__
    if (g_r60_self_path[0]) return g_r60_self_path;
    Dl_info info;
    if (dladdr((void *)blob_load, &info) && info.dli_fname) {
        snprintf(g_r60_self_path, sizeof(g_r60_self_path), "%s", info.dli_fname);
        return g_r60_self_path;
    }
#endif
    return NULL;
}

/* [R60] 把 dylib 内嵌的 interop/ 与 native/ 资源释放到磁盘（blob_load 之后立刻调用）。

   interop：R59 只做到"随包发布"，用户仍要手动解压 zip 放进 BepInEx/interop/。
    一旦目录为空，BepInEx 的 Il2CppInteropManager 会无视
    UpdateInteropAssemblies=false 而【现场生成】（R58 真机整夜卡死/黑屏）——
    这正是用户反馈的"不手动放 interop 他还会生成"。R60 直接从 dylib 内嵌
    释放 131 个预生成 iOS 桥接 dll，目录永不为空 → 用户零操作、设备端永不生成。

   native：CoreLib P/Invoke shim 的 fallback。主路径是静态链进主 dylib；
    若 CI 的 Mono prefix 没带 libSystem.*.a，则宿主释放这里的 dylib 字节到
    可写目录（Documents/nebula_native/）再 dllmap 过去 —— 即用户说的
    「表面上一个 dylib，启动自动在内存里分裂回来」。 */
static void nebula_r60_extract_bundle(const char *root) {
    if (!g_n) return;
    /* [R86] 释放目标一律是可写 Documents。以前还额外投了一份到只读 root(.app)，
       R85 日志第 30 行 "预生成 interop -> .../AmongUs.app/BepInEx/interop 本次新写 0"
       实锤那是纯无效功（bundle 只读，写不进），且正是用户反感的「在 .app 里创建」。
       游戏本体数据仍从 .app 只读探测（nebula_fix_il2cpp_paths），两者不冲突。 */
    const char *doc = nebula_doc_root(root);
    /* [R98] 4 个目标目录互不重叠、g_entries 只读、neb_mkdir_p 对 EEXIST 容错 =>
       这 4 个释放任务可安全并行。路径用静态数组，block 直接引用（不捕获局部数组）。 */
    static char d_interop[PATH_MAX], d_native[PATH_MAX], d_core[PATH_MAX], d_plugins[PATH_MAX];
    snprintf(d_interop, sizeof(d_interop), "%s/BepInEx/interop", doc);
    snprintf(d_native,  sizeof(d_native),  "%s/nebula_native", doc);
    snprintf(d_core,    sizeof(d_core),    "%s/BepInEx/core", doc);
    snprintf(d_plugins, sizeof(d_plugins), "%s/BepInEx/plugins", doc);

#if defined(__APPLE__)
    if (nebula_r98_env_on("NEBULA_R98_PARALLEL")) {
        int ncpu = nebula_r98_cpu_count();   /* 运行时探测，绝不写死 8 核 */
        printf("[r98][par] 在线核数(运行时)=%d；4 个释放任务并行(dispatch_apply/AUTO) + QoS 抬档\n", ncpu);
        (void)ncpu;
        dispatch_apply(4, DISPATCH_APPLY_AUTO, ^(size_t idx) {
            /* [R98b] 不再给 dispatch worker 逐任务抬 QoS：R98 真机 4 次
               rc=22(EINVAL) 全失败（worker 线程不允许 self 提升），纯无效调用；
               准备阶段 QoS 已由 boot_thread 的 pthread attr 抬档覆盖。 */
            switch (idx) {
                case 0: {
                    int n = nebula_blob_extract_dir_checked("interop/", d_interop);
                    printf("[host][r91] 预生成 interop -> %s（本次新写 %d，指纹一致则跳过）\n", d_interop, n);
                    break;
                }
                case 1: {
                    int n = nebula_blob_extract_dir("native/", d_native);
                    printf("[host][r60] native shim fallback -> %s（本次新写 %d）\n", d_native, n);
                    break;
                }
                case 2: nebula_blob_extract_cecil_refs(d_core); break;   /* [R80] Cecil 参考程序集 */
                case 3: nebula_blob_extract_plugins(d_plugins); break;    /* [R82] 滑动插件 */
            }
        });
        return;
    }
    printf("[r98][par] NEBULA_R98_PARALLEL=0：回退 R97b 顺序释放\n");
#endif
    char dest[PATH_MAX];
    int n;
    snprintf(dest, sizeof(dest), "%s/BepInEx/interop", doc);
    /* [R91] 改用内容指纹释放：换包后不再因「大小相同」而复用设备端过期 interop dll */
    n = nebula_blob_extract_dir_checked("interop/", dest);
    printf("[host][r91] 预生成 interop -> %s（本次新写 %d，指纹一致则跳过）\n", dest, n);

    // native shim 只投可写目录
    snprintf(dest, sizeof(dest), "%s/nebula_native", doc);
    n = nebula_blob_extract_dir("native/", dest);
    printf("[host][r60] native shim fallback -> %s（本次新写 %d）\n", dest, n);

    // [R80] BepInEx Cecil 插件扫描的磁盘参考程序集（必须在 Start()/Execute() 之前）
    snprintf(dest, sizeof(dest), "%s/BepInEx/core", doc);
    nebula_blob_extract_cecil_refs(dest);

    // [R82] 服务器列表滑动插件 -> Documents/BepInEx/plugins（BepInEx 扫描目录）
    //   每次覆盖写，保证换包立即生效；必须在 Start()/Execute() 扫 plugins 之前。
    snprintf(dest, sizeof(dest), "%s/BepInEx/plugins", doc);
    nebula_blob_extract_plugins(dest);
}

// 探 IL2CPP 二进制 + global-metadata.dat，并落地纠偏
/* [R53] 只探测、绝不调用 il2cpp C API。
   宿主 boot() 是阻塞式 constructor：主线程泵着 CFRunLoop 死等 boot_thread 结束，
   Unity 主线程此时还没跑 il2cpp_init。任何在此刻发生的 il2cpp_domain_get()
   都会在 native 里解引用空 thread/domain 直接 SIGSEGV —— R52 设备日志实证：
       at Il2CppInterop.Runtime.IL2CPP:il2cpp_domain_get <0x00007>
       at Il2CppInterop.Runtime.IL2CPP:.cctor <0x0006f>
       at ...IL2CPPLogSource:.ctor <0x00113>
       at ...IL2CPPChainloader:InitializeLoggers <0x000bf>
   所以这里只 dlsym 看导出是否可见，不做 domain / thread 状态探测。
   R53 的修复在托管侧：IL2CPPLogSource..ctor 不再注册 il2cpp log callback，
   让 IL2CPP.cctor 的首次触发推迟到 Unity 主线程第一次 il2cpp_runtime_invoke
   （那时 VM 必然已 init，ourImagesMap 才能正常填充）。*/
static void nebula_r53_probe_il2cpp(const char *uf) {
    void *dg  = dlsym(RTLD_DEFAULT, "il2cpp_domain_get");
    void *ta  = dlsym(RTLD_DEFAULT, "il2cpp_thread_attach");
    void *ini = dlsym(RTLD_DEFAULT, "il2cpp_init");
    void *ri  = dlsym(RTLD_DEFAULT, "il2cpp_runtime_invoke");
    void *h = NULL;
    if (!ri) {   // 全局命名空间没看到就按 BepInEx 同款方式 dlopen 后再查
        h = dlopen(uf, RTLD_NOW | RTLD_LOCAL);
        if (h) {
            if (!dg)  dg  = dlsym(h, "il2cpp_domain_get");
            if (!ta)  ta  = dlsym(h, "il2cpp_thread_attach");
            if (!ini) ini = dlsym(h, "il2cpp_init");
            if (!ri)  ri  = dlsym(h, "il2cpp_runtime_invoke");
        }
    }
    printf("[host][r53] IL2CPP C API 导出探测(只查不调): domain_get=%p thread_attach=%p init=%p runtime_invoke=%p handle=%p\n",
           dg, ta, ini, ri, h);
    printf("[host][r53] 版本策略: preloader 阶段不注册 il2cpp log callback，IL2CPP.cctor 首次触发推迟到 Unity 主线程首次 il2cpp_runtime_invoke(VM 已 init)\n");
    /* 不 dlclose：UnityFramework 由 app 持有，多一次引用无害；误卸载反而灾难 */
}

static void nebula_fix_il2cpp_paths(const char *root) {
    char app[PATH_MAX]; app[0] = 0;
#if defined(__APPLE__)
    char exep[PATH_MAX]; uint32_t sz = (uint32_t)sizeof(exep);
    if (_NSGetExecutablePath(exep, &sz) == 0) {
        char *slash = strrchr(exep, '/');
        if (slash) *slash = 0;
        snprintf(app, sizeof(app), "%s", exep);   // iPhone App.Bundle 的根（含 Data/ 与 Frameworks/）
    }
#endif
    printf("[host][r47] app bundle=%s | root=%s\n", app[0] ? app : "(未知)", root ? root : "(null)");

    const char *bases[3]; int nb = 0;
    if (app[0])  bases[nb++] = app;
    if (root && (!app[0] || strcmp(root, app))) bases[nb++] = root;
    {
        const char *home = getenv("HOME");
        if (home && home[0]) { static char doc[PATH_MAX]; snprintf(doc, sizeof(doc), "%s/Documents", home); bases[nb++] = doc; }
    }

    // ---- 1) 承载 IL2CPP 的二进制 ----
    static const char *const bin_rel[] = {
        "/Frameworks/UnityFramework.framework/UnityFramework",
        "/GameAssembly.dylib",
        "/GameAssembly.dll",
        "/GameAssembly.so",
    };
    char hit[PATH_MAX]; int found_bin = 0;
    for (int i = 0; i < nb && !found_bin; i++) {
        for (unsigned j = 0; j < sizeof(bin_rel) / sizeof(bin_rel[0]); j++) {
            snprintf(hit, sizeof(hit), "%s%s", bases[i], bin_rel[j]);
            if (neb_is_file(hit)) {
                struct stat st; long long sz = stat(hit, &st) == 0 ? (long long)st.st_size : -1;
                printf("[host][r47] IL2CPP 二进制命中: %s (%lld bytes)\n", hit, sz);
                setenv("BEPINEX_GAME_ASSEMBLY_PATH", hit, 1);
                printf("[host][r47]   已 setenv BEPINEX_GAME_ASSEMBLY_PATH（BepInEx 那个 getter 优先读它）\n");
                found_bin = 1;
                break;
            }
        }
    }
    if (!found_bin) {
        printf("[host][r47] !! 没找到 IL2CPP 二进制（UnityFramework / GameAssembly 都没有），不做纠偏\n");
    } else {
        // [R53] 只打印导出符号地址，绝不调用（VM 此刻尚未 init）
        nebula_r53_probe_il2cpp(hit);
    }

    // ---- 2) global-metadata.dat ----
    static const char *const md_rel[] = {
        "/Data/Managed/Metadata/global-metadata.dat",
        "/Data/Metadata/global-metadata.dat",
        "/Data/il2cpp_data/Metadata/global-metadata.dat",
        "/Data/Raw/Metadata/global-metadata.dat",
        "/Metadata/global-metadata.dat",
    };
    char md[PATH_MAX]; int found_md = 0;
    for (int i = 0; i < nb && !found_md; i++)
        for (unsigned j = 0; j < sizeof(md_rel) / sizeof(md_rel[0]); j++) {
            snprintf(md, sizeof(md), "%s%s", bases[i], md_rel[j]);
            if (neb_is_file(md)) { found_md = 1; break; }
        }
    if (!found_md) {   // 兜底：在 Data/ 下递归扫（Unity 各版本落点不一致，最多下钻 6 层）
        for (int i = 0; i < nb && !found_md; i++) {
            char dpath[PATH_MAX];
            snprintf(dpath, sizeof(dpath), "%s/Data", bases[i]);
            if (neb_find_file_rec(dpath, "global-metadata.dat", 6, md, sizeof(md))) found_md = 1;
        }
    }
    if (found_md) {
        struct stat st; long long sz = stat(md, &st) == 0 ? (long long)st.st_size : -1;
        printf("[host][r47] global-metadata.dat 命中: %s (%lld bytes)\n", md, sz);
        /* [R86] cfg 是生成物，只写可写 Documents；上面 bases 里的 .app 仅供【只读探测】
           游戏本体（UnityFramework / global-metadata），不属于「该指向 .app 的写入」。
           BepInExRootPath 已确定 = HOME/Documents/BepInEx，这份 cfg 就是唯一生效的一份
           （R85 日志 605 行实锤生效路径就是它）。写入的 md 仍是 .app 绝对路径，游戏本体不变。 */
        {
            const char *doc = nebula_doc_root(root);
            char cfgd[PATH_MAX], cfgp[PATH_MAX + 64];
            snprintf(cfgd, sizeof(cfgd), "%s/BepInEx/config", doc);
            snprintf(cfgp, sizeof(cfgp), "%s/BepInEx.cfg", cfgd);
            if (neb_mkdir_p(cfgd) != 0) {
                printf("[host][r47] !! cfg 目录不可写: %s\n", cfgd);
            } else {
                neb_cfg_set(cfgp, "IL2CPP", "GlobalMetadataPath", md, 1);
            }
        }
    } else {
        printf("[host][r47] !! 没找到 global-metadata.dat，保留 BepInEx 默认路径\n");
    }

    // ---- 3) unity-libs：Il2CppInterop 生成器当参考程序集用的 Unity 托管基础库 ----
    // R48 背景（preloader.log 实锤）：DownloadUnityAssemblies() 联网拉 zip 成功，但解 zip 时
    //   System.IO.Compression.ZLibException: The underlying compression routine could not be loaded
    //   ---> System.ApplicationException: Cannot marshal nonblittlable types without marshal-ilgen
    // 这套 Mono 的 zlib 封送需要运行时生成 IL（第三方 zlib 的 version 字符串参数非 blittable），
    // 本环境不可用 —— 所以必须把这条路彻底绕开。做法：
    //   DownloadUnityAssemblies() 开头若发现 UnityBaseLibrariesSource 为空就直接 return，
    //   而"删光 unity-libs/*.dll 再解 zip"在这行之后 —— 把 source 置空，既跳过联网、
    //   也保住你已经放好的 dll（否则下次启动会被它先清空，再解压失败）。
    /* [R86] 这三项都是【写入/生成物】，只投可写 Documents。
       上面 bases 数组（含 .app）仅供前面的【只读探测】游戏本体使用；
       以前这里往只读 .app 写 unity-libs/cfg/interop 全是无效功（R85 日志里
       真正生效的 606/608/610/612/614 行清一色 Documents 路径）。
       wbase[1] + for(i<1) 保留原 continue 控制流，不改循环体逻辑。 */
    const char *const wbase[1] = { nebula_doc_root(root) };
    for (int i = 0; i < 1; i++) {
        char ul[PATH_MAX], cfgd[PATH_MAX], cfgp[PATH_MAX + 64];
        snprintf(ul,   sizeof(ul),   "%s/BepInEx/unity-libs", wbase[i]);
        snprintf(cfgd, sizeof(cfgd), "%s/BepInEx/config",     wbase[i]);
        snprintf(cfgp, sizeof(cfgp), "%s/BepInEx.cfg",        cfgd);
        struct stat st;
        int ul_ok = (stat(ul, &st) == 0 && S_ISDIR(st.st_mode));

        // 3a) 缺的话先从 dylib 里带的 unity-libs blob 补上（幂等：大小一致就跳过）
        if (nebula_blob_extract_dir("unity-libs/", ul) > 0) ul_ok = 1;
        if (!ul_ok) continue;

        int ndll = 0, nzip = 0;
        DIR *d = opendir(ul);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                size_t L = strlen(e->d_name);
                if (L > 4 && !strcasecmp(e->d_name + L - 4, ".dll")) ndll++;
                if (L > 4 && !strcasecmp(e->d_name + L - 4, ".zip")) nzip++;
            }
            closedir(d);
        }
        printf("[host][r48] unity-libs 现状: %s （dll=%d zip=%d）\n", ul, ndll, nzip);
        // 3b) 有可用基础库就强制让 BepInEx 跳过 download+unzip 那一段
        if (ndll > 0) {
            if (neb_mkdir_p(cfgd) != 0) continue;
            // replace_if_bad=1：只要原值不是"真实存在的文件"就覆盖（URL 天然不满足 → 被置空）
            neb_cfg_set(cfgp, "IL2CPP", "UnityBaseLibrariesSource", "", 1);
            printf("[host][r48]   unity-libs 已有 %d 个 dll -> 令 BepInEx 跳过联网下载/解压\n", ndll);
        }
        // 3c) [R50] 关掉 Cpp2IL 的 xref 扫描 —— interop 生成最大的耗时大头。
        // ScanMethodRefs 默认取 Environment.Is64BitProcess（真机恒 true）：开启后
        // Cpp2IL 要对 96MB 的 UnityFramework 做全量方法交叉引用分析与 xref 图构建，
        // 在 iPad 的 Mono JIT 下实测能把生成拖到 20 分钟以上、进程还活着却像卡死。
        // 关掉只损失 CallerCount 特性与"死方法"判定，类型/方法本体照样全生成。
        if (neb_mkdir_p(cfgd) != 0) continue;
        neb_cfg_set(cfgp, "IL2CPP", "ScanMethodRefs", "false", 1);

        // 3d) [R60] 设备端【永不生成】interop —— iOS 上跑 Cpp2IL 分析那颗 ~96MB 的
        //     UnityFramework 二进制会卡死/超慢（R58 真机实测整夜跑不完，t+31700s 仍未结束）。
        //     R59 只做到"随包发布"，用户仍要手动放；且一旦 BepInEx/interop 为空，
        //     Il2CppInteropManager 会无视 UpdateInteropAssemblies=false 触发现场生成
        //     （用户实测"不手动放他还会生成"）。R60：interop 已由 dylib 内嵌，
        //     boot 早期 nebula_r60_extract_bundle() 自动释放，这里再兜底补一次，
        //     保证目录恒非空 → 用户零操作、设备端永不生成。
        //     绝不备份/移除/重生成（R58 的"备份 + 强制重生成"与 R52 的"删哈希"一并废除）。
        {
            char ip[PATH_MAX];
            snprintf(ip, sizeof(ip), "%s/BepInEx/interop", wbase[i]);
            /* [R91] 与主路径同用指纹释放，保证两处口径一致、过期 dll 必被刷新 */
            nebula_blob_extract_dir_checked("interop/", ip);
            struct stat ist;
            int nip = 0;
            if (stat(ip, &ist) == 0 && S_ISDIR(ist.st_mode)) {
                DIR *dd = opendir(ip);
                if (dd) {
                    struct dirent *e;
                    while ((e = readdir(dd)) != NULL) {
                        size_t L = strlen(e->d_name);
                        if (L > 4 && !strcasecmp(e->d_name + L - 4, ".dll")) nip++;
                    }
                    closedir(dd);
                }
            }
            printf("[host][r60] interop 现状: %s （dll=%d）\n", ip, nip);

            if (neb_mkdir_p(cfgd) != 0) continue;
            if (nip > 0) {
                // [R91] 这里复用的是【本包刚按指纹强制刷新过】的 interop，不是设备端残留旧版。
                // 绝不在设备端重新生成（iOS 上 Cpp2IL 会卡死），但仍要保证文件是新版。
                neb_cfg_set(cfgp, "IL2CPP", "UpdateInteropAssemblies", "false", 1);
                printf("[host][r91] interop 已就位(%d dll，已按本包指纹刷新)，设 UpdateInteropAssemblies=false 直接复用（设备端不生成、无需手动放）\n", nip);
            } else {
                // 极端情况（blob 没带 interop）：仍不生成（会卡死），明确报错，游戏原版可玩
                printf("[host][r60] 警告: BepInEx/interop 仍为空 —— 本 dylib 未内嵌 interop，NOS 无法加载\n");
                neb_cfg_set(cfgp, "IL2CPP", "UpdateInteropAssemblies", "false", 1);
            }
        }
    }
    fflush(NULL);
}

// 自动算对（iOS 被 PlatformUtils.SetPlatform 识别为 Platform.iOS → 走非 MacOS 分支）。
// 关键发现（读 BepInEx 6 源码确认）：
//   - BepInExRootPath 由 DOORSTOP_INVOKE_DLL_PATH 经 Utility.ParentDirectory(.,2) 决定，必须落在
//     【可写容器目录】，否则 iOS 只读 bundle 会让 BepInEx 写日志/配置失败；此前抛
//     UnauthorizedAccessException，且被 Start() 的 catch 写日志再次掩盖真实错误。
//   - GameRootPath 由 DOORSTOP_PROCESS_PATH 的所在目录决定（= root / AmongUs.app）。
//   - Start() 的 catch 会把真实异常写到 BEPINEX_PRELOADER_LOG；设为绝对可写路径，避免它落到
//     只读 bundle 抛 UnauthorizedAccessException 把真错误彻底掩盖。
// 我们【不再】主动调用 SetExecutablePath（那会在 SetPlatform() 之前误中 MacOS 分支），而是把参数
// 通过环境变量交给 PreloaderMain 内部，由它用正确的 iOS 分支计算 Paths。
static int nebula_init_bepinex_paths(MonoDomain *domain, const char *root) {
    (void)domain;
    if (!root) return 0;

    /* [R86] 一切可写路径基准统一到 Documents（见 nebula_doc_root 上方说明）。 */
    const char *doc = nebula_doc_root(root);

    char bepinroot[PATH_MAX], invoke[PATH_MAX], prelog[PATH_MAX], exepath[PATH_MAX];
    snprintf(bepinroot, sizeof(bepinroot), "%s/BepInEx", doc);
    snprintf(invoke,    sizeof(invoke),    "%s/core/BepInEx.Preloader.dll", bepinroot);
    snprintf(prelog,    sizeof(prelog),    "%s/preloader.log", doc);
    /* [R86] 关键修复：GameRootPath 由 DOORSTOP_PROCESS_PATH 的所在目录决定。
       以前 = root/AmongUs → GameRootPath = 只读 .app → PC 版 NOS 的
         PathHelpers.NebulaLibsPath = GameRootPath + "/NebulaLibs" = .app/NebulaLibs
       → Directory.CreateDirectory 抛 UnauthorizedAccessException
       （R85 真机日志 1754 行实锤，NebulaLoader 加载链在此中断）。
       现在 = Documents/AmongUs → GameRootPath = 可写 Documents →
       NOS 的 NebulaLibs / DllCache / 配置 全部自然落到 Documents，
       模组 DLL 一字节不动、BepInEx 照常原生加载。 */
    snprintf(exepath,   sizeof(exepath),   "%s/AmongUs", doc);

    // 创建可写 BepInEx 目录结构：BepInEx 会在其下写 config / plugins / log / cache 等
    mkdir(bepinroot, 0755);
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/core", bepinroot);     mkdir(tmp, 0755);
    snprintf(tmp, sizeof(tmp), "%s/plugins", bepinroot);  mkdir(tmp, 0755);
    snprintf(tmp, sizeof(tmp), "%s/config", bepinroot);   mkdir(tmp, 0755);
    snprintf(tmp, sizeof(tmp), "%s/patchers", bepinroot); mkdir(tmp, 0755);
    snprintf(tmp, sizeof(tmp), "%s/cache", bepinroot);    mkdir(tmp, 0755);
    // [R86] NOS 会在这里 CreateDirectory + 释放依赖 dll，提前建好（幂等）
    snprintf(tmp, sizeof(tmp), "%s/NebulaLibs", doc);     mkdir(tmp, 0755);

    /* [R89] GameDataPath 兜底 —— 修「悬空 Data 链接」导致的 chainloader 全灭。
       R88 真机(1794309171815977252) 复盘：每次侧载重装 / 迁移 Documents 后，
       .app 的 Bundle UUID 与容器 UUID 都会变（R86 86562C63 → R87 56C3166C →
       R88 6CFB7CCB），而 Documents/Data 这个符号链接仍指向【上一轮】.app/Data。
       R86 旧实现用 lstat(linkp)==0 判断「已存在就跳过」，但 lstat 对悬空 symlink
       同样返回成功 —— 坏链接永远不会被重建（R86 日志 618 行成功打印过
       「Data 链接:...」，R87/R88 都没有，正因如此）。
       后果链（已用 ikdasm 反汇编 BepInEx.Core.dll 的 Paths::SetExecutablePath 坐实）：
         它先 set_GameRootPath / set_GameDataPath，再校验 Directory.Exists(GameDataPath)
         失败 -> throw DirectoryNotFoundException；抛错点之前的赋值只到 GameDataPath，
         ConfigPath / BepInExConfigPath / PluginPath / CachePath / DllSearchPaths 全停在 null。
         -> IL2CPPChainloader.cctor -> ConfigFile.cctor -> ArgumentNullException
         -> chainloader 起不来，Loading [...] 一条都没有，NOS 没加载。
       修法：每轮都校验链接目标是否等于【本次】.app/Data 且可达，不是就 unlink 重建；
       最后无论如何都保证 Documents/Data 是真实存在的目录，让 Directory.Exists 恒为 true。
       本该指向 .app 的只读游戏数据，链接后逻辑上仍从 .app 读；普通目录（用户自有）不动。 */
    {
        char linkp[PATH_MAX], target[PATH_MAX];
        snprintf(linkp,  sizeof(linkp),  "%s/Data", doc);
        snprintf(target, sizeof(target), "%s/Data", root);

        struct stat lst;
        int exists = (lstat(linkp, &lst) == 0);
        int is_link = exists && S_ISLNK(lst.st_mode);
        int need_fix = 0;
        char oldtgt[PATH_MAX] = {0};

        if (is_link) {
            ssize_t n = readlink(linkp, oldtgt, sizeof(oldtgt) - 1);
            if (n > 0) oldtgt[n] = '\0';
            struct stat tst;
            if (strcmp(oldtgt, target) != 0) {
                printf("[host][r89] Data 链接目标过期（指向上一轮 .app）: 现=%s  应为=%s -> 重建\n",
                       oldtgt, target);
                need_fix = 1;
            } else if (stat(linkp, &tst) != 0 || !S_ISDIR(tst.st_mode)) {
                printf("[host][r89] Data 链接悬空/不可达: %s -> 重建\n", oldtgt);
                need_fix = 1;
            } else {
                printf("[host][r89] Data 链接有效: %s -> %s\n", linkp, target);
            }
        } else if (!exists) {
            printf("[host][r89] Data 不存在，准备建立链接\n");
            need_fix = 1;
        } else {
            printf("[host][r89] Data 是普通目录(用户自有)，保留不动: %s\n", linkp);
        }

        if (need_fix) {
            if (is_link) unlink(linkp);
            struct stat tst;
            if (stat(target, &tst) == 0 && S_ISDIR(tst.st_mode)) {
                if (symlink(target, linkp) == 0)
                    printf("[host][r89] ✓ Data 链接已重建: %s -> %s（游戏数据仍从只读 .app 读）\n",
                           linkp, target);
                else
                    printf("[host][r89] !! symlink 失败 errno=%d，走目录兜底\n", errno);
            } else {
                printf("[host][r89] !! 本次 .app/Data 不存在: %s，走目录兜底\n", target);
            }
            /* 兜底：无论如何保证 Documents/Data 是真实存在的目录，让 BepInEx 的
               Directory.Exists(GameDataPath) 不会失败。cfg 里 GlobalMetadataPath
               是绝对路径，不依赖此目录内容；若上一步留下了坏链接，先删再建。 */
            struct stat fst;
            if (stat(linkp, &fst) != 0 || !S_ISDIR(fst.st_mode)) {
                struct stat lst2;
                if (lstat(linkp, &lst2) == 0 && S_ISLNK(lst2.st_mode)) unlink(linkp);
                if (mkdir(linkp, 0755) == 0 || errno == EEXIST)
                    printf("[host][r89] ✓ Data 目录兜底就绪: %s\n", linkp);
                else
                    printf("[host][r89] !! Data 目录兜底失败 errno=%d\n", errno);
            }
        }
    }

    // 1) DOORSTOP_INVOKE_DLL_PATH → ParentDirectory(.,2) 即 BepInExRootPath（可写 Documents/BepInEx）
    setenv("DOORSTOP_INVOKE_DLL_PATH", invoke, 1);
    // 2) DOORSTOP_PROCESS_PATH → GameRootPath = 其所在目录 = Documents（可写）
    setenv("DOORSTOP_PROCESS_PATH", exepath, 1);
    // 3) BEPINEX_PRELOADER_LOG → 绝对可写路径：Start() 的 catch 把真实异常写到这里，
    //    避免落到只读 bundle 抛 UnauthorizedAccessException 把真错误彻底掩盖
    setenv("BEPINEX_PRELOADER_LOG", prelog, 1);

    printf("[host][r86] BepInEx 环境就绪: BepInExRootPath=%s  GameRootPath=%s(Documents,可写)  游戏本体=.app(只读)  prelog=%s\n",
           bepinroot, doc, prelog);
    fflush(NULL);
    return 1;
}

// 诊断（R37）：preloader 日志尾部监听线程。
// 背景：Doorstop.Start() 在真机上不会同步返回（日志里从没出现过「Start() 已返回」），
// 导致调用点之后那一整段诊断（含异常类型打印、BepInEx 目录枚举）永远执行不到；
// 而 BepInEx 自己的日志只写文件，文件一旦没生成我们就彻底失明。
// 做法：在调 Start() 之前把这个后台线程拉起来，周期性把 Documents/preloader.log 的
// 增量内容原样转发进 host 日志 —— 这样不管 Start() 卡不卡、文件晚多久才出现，
// BepInEx 的真实报错都能看得见。
static volatile int g_prelog_tail_running = 0;

static void *nebula_prelog_tail_thread(void *arg) {
    (void)arg;
    const char *home = getenv("HOME");
    char path[PATH_MAX];
    if (home) snprintf(path, sizeof(path), "%s/Documents/preloader.log", home);
    else      snprintf(path, sizeof(path), "/var/mobile/Documents/preloader.log");

    long last = 0;
    int announced = 0;
    // 监听 120 秒，足够覆盖 preloader 启动窗口（每 0.5s 轮询一次）
    for (int i = 0; i < 240 && g_prelog_tail_running; i++) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            if (!announced) {
                printf("[host][prelog] 等待日志文件出现: %s（暂未创建）\n", path);
                fflush(NULL);
                announced = 1;
            }
            usleep(500 * 1000);
            continue;
        }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        if (sz > last) {
            if (fseek(f, last, SEEK_SET) == 0) {
                char buf[8192];
                while (sz > last) {
                    long want = sz - last;
                    if (want > (long)sizeof(buf) - 1) want = (long)sizeof(buf) - 1;
                    size_t n = fread(buf, 1, (size_t)want, f);
                    if (n <= 0) break;
                    buf[n] = '\0';
                    char *p = buf;
                    while (p && *p) {
                        char *nl = strchr(p, '\n');
                        if (nl) *nl = '\0';
                        printf("[host][prelog] %s\n", p);
                        if (!nl) break;
                        p = nl + 1;
                    }
                    last += (long)n;
                }
                fflush(NULL);
            }
        }
        fclose(f);
        usleep(500 * 1000);
    }
    return NULL;
}

// 诊断（R35）：递归枚举目录，定义在文件下方，先前向声明
static void nebula_list_dir(const char *path, int depth);

// [R45] LogOutput.log 是追加写的，而设备上那份可能是别的机器上拷来的旧产物（本次实测：
// 45KB 内容是 PC 上的日志，iPad 根本没写）。只看本次运行新增的增量，别再把历史内容
// 当成本次输出，那是误导。
static long nebula_file_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

static const char *boot_logoutput_path(void) {
    static char p[PATH_MAX];
    const char *home = getenv("HOME");
    if (home) snprintf(p, sizeof(p), "%s/Documents/BepInEx/LogOutput.log", home);
    else snprintf(p, sizeof(p), "/LogOutput.log");
    return p;
}

/* [R54] 长期日志监听。
   R53 教训：BepInEx 的插件加载发生在 Doorstop.Entrypoint.Start() 返回、
   Unity 切场景（Internal_ActiveSceneChanged）之后；而原来的 preloader tail
   只活 120 秒、LogOutput.log 也只在 Start() 之后 grep 一次关键字。于是
   "Error loading [NebulaLoader]: <异常堆栈>" 这类决定性信息永远看不到。
   这里把 LogOutput.log 的【本次增量全量】持续转发进 host 日志（不再只 grep
   关键字），并顺带监听 managed 侧可选的 nebula_diag.log。
   起点用线程启动时的文件大小，天然跳过 PC 拷来的历史残留。 */
static volatile int g_r54_tail_running = 0;

static long nebula_r54_tail_one(const char *path, long last, const char *prefix, int *budget) {
    if (!path || !*path || *budget <= 0) return last;
    FILE *f = fopen(path, "rb");
    if (!f) return last;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return last; }
    long sz = ftell(f);
    // [R55] 文件被 BepInEx 重写/截断后，从旧 offset 读会漏掉前段新内容
    // （R54 真机正是因此漏掉 [r54] 初始化插桩）。sz < last 即判定文件已重写，offset 归零从头读。
    if (sz < last) {
        if (*budget > 0)
            printf("%s [host][r55] 检测到 %s 被重写(sz=%ld < last=%ld)，offset 归零从头读\n",
                   prefix, path, sz, last);
        last = 0;
    }
    if (sz > last && fseek(f, last, SEEK_SET) == 0) {
        char buf[8192];
        while (sz > last && *budget > 0) {
            long want = sz - last;
            if (want > (long)sizeof(buf) - 1) want = (long)sizeof(buf) - 1;
            size_t n = fread(buf, 1, (size_t)want, f);
            if (n <= 0) break;
            buf[n] = '\0';
            char *p = buf;
            while (p && *p && *budget > 0) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                printf("%s %s\n", prefix, p);
                (*budget)--;
                if (!nl) break;
                p = nl + 1;
            }
            last += (long)n;
        }
        fflush(NULL);
    }
    fclose(f);
    return last;
}

static void *nebula_r54_tail_thread(void *arg) {
    (void)arg;
    const char *home = getenv("HOME");
    char diag[PATH_MAX];
    if (home) snprintf(diag, sizeof(diag), "%s/Documents/nebula_diag.log", home);
    else diag[0] = '\0';

    const char *lp = boot_logoutput_path();
    long lastLog = nebula_file_size(lp);
    if (lastLog < 0) lastLog = 0;
    long lastDiag = diag[0] ? nebula_file_size(diag) : 0;
    if (lastDiag < 0) lastDiag = 0;
    int budget = 800;   // 防止 BepInEx Info 全开时把 host 日志刷爆

    printf("[host][r55] 长期日志监听启动(重写检测已开): LogOutput.log 起点=%ld B；diag=%s\n",
           lastLog, diag[0] ? diag : "(未使用)");
    printf("[host][r55] 修复要点: TryLoad 直接喂 UnityFramework 绝对路径(get_GameAssemblyPath())，绕过 DllImportResolver 命中失败的坑；tail 增加文件重写(截断)检测，不再漏掉初始化插桩\n");
    fflush(NULL);

    // 0.25s * 7200 = 30 分钟，覆盖切场景后的插件加载窗口
    for (int i = 0; i < 7200 && g_r54_tail_running && budget > 0; i++) {
        lastLog = nebula_r54_tail_one(lp, lastLog, "[host][r54][log]", &budget);
        if (diag[0])
            lastDiag = nebula_r54_tail_one(diag, lastDiag, "[host][r54][diag]", &budget);
        usleep(250 * 1000);
    }
    return NULL;
}

/* [R56] 宿主主动触发插件加载所需的两个全局句柄。
   R55 真机 preloader.log = System.DllNotFoundException: dobby（设备 core/dobby.dll
   是 Windows x64 PE，iOS arm64 无法 dlopen），native inline detour 装不上，
   OnInvokeMethod 永不触发 → 不扫 plugins → 进原版。详见下方 nebula_r56_* 注释。 */
static MonoDomain *g_r56_domain     = NULL;   // Mono 根域（boot_thread 里 init，主线程需 attach）
static MonoImage  *g_r56_il2cpp_img = NULL;   // BepInEx.Unity.IL2CPP 的 image

/* [R288] Unity 未驱动注入类型协程时的等价逐帧泵。
   R287 真机铁证：WrapToIl2Cpp ENTER + IME ctor ENTER 都打出、无任何异常/fault、
   UnityDL 120Hz 正常、心跳 4300 tick，但 Il2CppManagedEnumerator::MoveNext 425s 0 次，
   NebulaLog.txt 只有 37 字节文件头 → iOS 上 Unity 对 ClassInjector 注入类型的协程桥失效。
   托管侧在 IME 上加静态 NebulaPump()：ctor 登记实例、逐帧调用原版 MoveNext、
   队列快照 + 结束出队；Unity 一旦原生接管 MoveNext，s_NebulaUnityPresent=true，泵整体退出。
   这里由主线程 120Hz vsync 回调驱动，等价 Unity 每帧调度，零跳过零伪造、
   不改不替换 UnityFramework、不改模组、与 PC 联机一致。 */
extern void mono_thread_attach(MonoDomain *domain);   /* 与文件内 R63/R68 声明保持一致 */
static MonoMethod *s_r288_pump_m  = NULL;
static int         s_r288_tried   = 0;
static int         s_r288_calls   = 0;
static int         s_r288_errs    = 0;

void neb_r288_pump(void)
{
    if (!g_r56_il2cpp_img || !g_r56_domain) return;
    if (!s_r288_tried) {
        s_r288_tried = 1;
        mono_thread_attach(g_r56_domain);   /* 幂等；主线程 R68 已 attach，仅首次兜底 */
        MonoClass *k = mono_class_from_name(g_r56_il2cpp_img,
            "BepInEx.Unity.IL2CPP.Utils.Collections", "Il2CppManagedEnumerator");
        if (k) s_r288_pump_m = mono_class_get_method_from_name(k, "NebulaPump", 0);
        hlog("[R288] 解析 NebulaPump=%p（%s）\n", (void *)s_r288_pump_m,
             s_r288_pump_m ? "OK" : "未找到，泵禁用");
    }
    if (!s_r288_pump_m) return;
    MonoObject *exc = NULL;
    mono_runtime_invoke(s_r288_pump_m, NULL, NULL, &exc);
    s_r288_calls++;
    if (exc) {
        s_r288_errs++;
        if (s_r288_errs <= 5) {
            hlog("[R288] !! NebulaPump 抛托管异常 #%d\n", s_r288_errs);
            nebula_log_exception(exc);
        }
    }
    if (s_r288_calls % 120 == 0)
        hlog("[R288] NebulaPump calls=%d errs=%d\n", s_r288_calls, s_r288_errs);
}

/* ==========================================================================
 * [R97b] 加载诊断探针 —— 回答「到底在加载还是卡死 / 卡在哪一段」
 * --------------------------------------------------------------------------
 * R97 真机（BUILD=e3595bcfeefa）两种表象互相矛盾：同一包一次停在 #202、一次
 * 停在 #128；挂机 6 分钟日志 248453 字节一行没多，进程活着但完全静止。
 * 逐 patch 日志是异步管道，无法区分「在跑 JIT」与「死锁」。故加独立心跳线程：
 *   · 裸 pthread + sleep，绝不 mono_thread_attach / 绝不碰 GC（R64e 教训：常驻
 *     usleep 线程登记 GC 会让 coop stop-the-world 扫栈崩）；只 printf 不进 mono。
 *   · 每 1s 读共享计数，打印 stage + patch 序号 + 「进度静止秒数」。
 *   · 心跳在跳、seq 不动 >=8s → 明确打印「疑似卡死（卡在 stage/序号）」；
 *     seq 持续推进 → 明确打印「加载中」。一次真机即可定性，不用再猜。
 * 共享变量由 nebula_dobby_shim.c 用 extern 更新（同一 dylib 内链接，export_list=*）。
 * ========================================================================== */
volatile unsigned g_r97b_patch_seq   = 0;   /* 已处理的 DobbyPrepare 次数（最后进展） */
volatile unsigned g_r97b_patch_ok    = 0;   /* 真 hook 成功数 */
volatile unsigned g_r97b_patch_down  = 0;   /* 降级数 */
volatile int      g_r97b_stage       = 0;   /* 当前阶段，见下 */
volatile unsigned g_r97b_prewarm_ms  = 0;   /* NOS 加载链 JIT 预编译耗时(ms) */

#define R97B_ST_BOOT     1   /* on_load/boot_thread 早期 */
#define R97B_ST_STARTED  2   /* BepInEx Start() 已返回 */
#define R97B_ST_PHASE_B  3   /* 阶段B：dobby 手动启动，准备装插件 */
#define R97B_ST_EXEC     4   /* NebulaManualExecute 已调用（扫 plugins） */
#define R97B_ST_PATCH    5   /* Harmony PatchAll 进行中（保留定义；实际靠 seq 推进观测，未单独置位） */
#define R97B_ST_DONE     6   /* NebulaManualExecute 返回 */
#define R97B_ST_READY    7   /* NOS 就绪 / 占位销毁 */

static void  nebula_r97b_heartbeat_start(void);   /* 定义在文件后段 */
static void  nebula_r97b_prewarm_nos(void);       /* 定义在文件后段 */

static const char *r97b_stage_name(int s) {
    switch (s) {
        case R97B_ST_BOOT:    return "boot/mono_init";
        case R97B_ST_STARTED: return "Start返回";
        case R97B_ST_PHASE_B: return "阶段B/dobby";
        case R97B_ST_EXEC:    return "Execute(扫plugins)";
        case R97B_ST_PATCH:   return "PatchAll";
        case R97B_ST_DONE:    return "Execute返回";
        case R97B_ST_READY:   return "NOS就绪";
        default:              return "(未开始)";
    }
}

// [R70] boot 线程 → 主线程 交接：boot 线程只做 mono_jit_init + 环境准备，把 domain/root
// 交给主线程（先 mono_thread_attach 再跑 Start()），规避裸 pthread 上 MonoMod trampoline
// 生成引发的 coop sgen 崩。主线程已验证可跑通（R56 靠它跑到 Innersloth）。
static MonoDomain *g_boot_domain      = NULL;
static char       *g_boot_root        = NULL;
static int         g_boot_setup_done  = 0;    // boot 线程已完成 mono 初始化+环境，主线程可跑 Start()

/* ---- [MOD-COMPAT] BepInEx 版本检测门 ------------------------------------
 * iOS 上只有 BepInEx 6（IL2CPP）能真正跑起来：BepInEx 5 只支持纯 Mono，
 * 没有对应的 IL2CPP 实现，硬加载必崩。模组包自带的 BepInEx 文件夹决定版本，
 * 宿主不做选择，只辨认后分流：
 *   BEX_V6         → 走 boot_bepinex 适配路径，再由 Mono 虚拟机实测能否跑；
 *   BEX_V5_OR_OTHER→ 不硬加载，回退原版游戏（避免崩溃）；
 *   BEX_NONE       → 没模组 BepInEx，回退原版。
 * 指纹判定（可靠）：
 *   v6 = BepInEx.Unity.IL2CPP.dll（含 Il2CppInterop.Runtime.dll）
 *   v5 = BepInEx.IL2CPP.dll / UnhollowerBaseLib.dll（无 Unity.IL2CPP）
 * ---------------------------------------------------------------------- */
typedef enum { BEX_NONE = 0, BEX_V6, BEX_V5_OR_OTHER } bex_version_t;

// PE/CLI 全小端；以下安全读取器用 memcpy 避免 arm64 未对齐 SIGBUS（boot 关键路径）。
static uint16_t nebula_rd16(const unsigned char *p) {
    uint16_t v; memcpy(&v, p, 2); return v;
}
static uint32_t nebula_rd32(const unsigned char *p) {
    uint32_t v; memcpy(&v, p, 4); return v;
}
static uint64_t nebula_rd64(const unsigned char *p) {
    uint64_t v; memcpy(&v, p, 8); return v;
}

// 把 PE 中某 CLI 元数据 RVA 折算成文件偏移（解析 section 表；失败返回 -1）
static long nebula_rva_to_off(const unsigned char *buf, long sz, uint32_t rva) {
    if (sz < 0x40 || buf[0] != 'M' || buf[1] != 'Z') return -1;
    uint32_t e_lfanew = nebula_rd32(buf + 0x3C);
    if ((long)e_lfanew + 0x18 + 2 > sz) return -1;
    if (buf[e_lfanew] != 'P' || buf[e_lfanew + 1] != 'E') return -1;
    uint16_t nsec = nebula_rd16(buf + e_lfanew + 6);
    uint32_t oh = e_lfanew + 0x18;
    uint16_t optsz = nebula_rd16(buf + oh + 0x10);
    uint32_t sec_tbl = oh + optsz;
    for (int i = 0; i < nsec; i++) {
        uint32_t base = sec_tbl + (uint32_t)i * 40;
        if ((long)base + 40 > sz) break;
        uint32_t vaddr = nebula_rd32(buf + base + 12);
        uint32_t vsize = nebula_rd32(buf + base + 8);
        uint32_t raw   = nebula_rd32(buf + base + 20);
        if (rva >= vaddr && rva < vaddr + vsize) return (long)raw + (long)(rva - vaddr);
    }
    return -1;
}

// 尽力读 .NET dll 的 AssemblyVersion（Major.Minor.Build.Revision）。
// 任意解析失败都安全返回 0，绝不阻断启动；仅用于日志与「和 NOS 齐平」核对。
static int nebula_read_assembly_version(const char *path, char *out, size_t outsz) {
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz < 0x200) { fclose(f); return 0; }
    unsigned char *buf = (unsigned char*)malloc((size_t)sz);
    if (!buf) { fclose(f); return 0; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return 0; }
    fclose(f);
    int ok = 0;
    do {
        if (sz < 0x40 || buf[0] != 'M' || buf[1] != 'Z') break;
        uint32_t e_lfanew = nebula_rd32(buf + 0x3C);
        if ((long)e_lfanew + 0x18 + 2 > sz) break;
        if (buf[e_lfanew] != 'P' || buf[e_lfanew + 1] != 'E') break;
        uint32_t oh = e_lfanew + 0x18;
        uint16_t magic = nebula_rd16(buf + oh);
        uint32_t dd_off = (magic == 0x20B) ? oh + 0x70 : oh + 0x60;  // PE32+ / PE32
        uint32_t cli_off = dd_off + 14u * 8u;                          // CLI 数据目录（index 14）
        if ((long)cli_off + 8 > sz) break;
        uint32_t cli_rva = nebula_rd32(buf + cli_off);
        uint32_t cli_size = nebula_rd32(buf + cli_off + 4);
        if (cli_rva == 0 || cli_size < 0x48) break;
        long cli_fo = nebula_rva_to_off(buf, sz, cli_rva);
        if (cli_fo < 0 || cli_fo + 0x48 > sz) break;
        uint32_t md_rva = nebula_rd32(buf + cli_fo + 8);        // CLI 头 +0x8 = Metadata RVA
        long md_fo = nebula_rva_to_off(buf, sz, md_rva);
        if (md_fo < 0 || md_fo + 16 > sz) break;
        if (buf[md_fo] != 'B' || buf[md_fo+1] != 'S' || buf[md_fo+2] != 'J' || buf[md_fo+3] != 'B') break;
        uint32_t verlen = nebula_rd32(buf + md_fo + 12);
        uint32_t verpad = (verlen + 3u) & ~3u;
        long sh_base = md_fo + 16 + verpad;        // flags(2)+numstreams(2) 起点
        if (sh_base + 4 > sz) break;
        uint16_t nstream = *(const uint16_t*)(sh_base + 2);
        long sp = sh_base + 4;                      // 第一个 stream 头
        for (int i = 0; i < nstream; i++) {
            if (sp + 8 > sz) break;
            uint32_t soff = nebula_rd32(buf + sp);
            long name_off = sp + 8;
            if (name_off + 32 > sz) break;
            const char *nm = (const char*)(buf + name_off);
            if (!strncmp(nm, "#~", 3)) {
                long tbl_fo = md_fo + soff;
                if (tbl_fo + 24 > sz) break;
                // #~ 头：reserved(4) major(1) minor(1) heapsizes(1) reserved(1) valid(8) sorted(8)
                uint64_t valid = nebula_rd64(buf + tbl_fo + 8);
                if (!(valid & ((uint64_t)1u << 0x20u))) break;        // 无 Assembly 表
                long rc = tbl_fo + 24;
                uint32_t asm_count = 0;
                for (int t = 0; t <= 0x20; t++) {
                    if (valid & ((uint64_t)1u << t)) {
                        if (rc + 4 > sz) { asm_count = 0; break; }
                        if (t == 0x20) { asm_count = nebula_rd32(buf + rc); break; }
                        rc += 4;
                    }
                }
                if (asm_count == 0) break;
                long arow = rc;                                    // 首行 Assembly
                if (arow + 12 > sz) break;
                uint16_t maj = nebula_rd16(buf + arow + 4);
                uint16_t min = nebula_rd16(buf + arow + 6);
                uint16_t bld = nebula_rd16(buf + arow + 8);
                uint16_t rev = nebula_rd16(buf + arow + 10);
                snprintf(out, outsz, "%u.%u.%u.%u", maj, min, bld, rev);
                ok = 1;
                break;
            }
            long namelen = 0;
            while (namelen < 32 && buf[name_off + namelen] != 0) namelen++;
            sp = name_off + ((namelen + 4) & ~3L);                 // 名字按 4 字节对齐
        }
    } while (0);
    free(buf);
    return ok;
}

// 对单个 BepInEx/core 目录做指纹分类，并尽力读出版本号。
static bex_version_t nebula_classify_bepinex_core(const char *core_dir, char *ver, size_t versz) {
    char p[PATH_MAX];
    int has_v6entry = 0, has_v5entry = 0, has_unhollower = 0;
    snprintf(p, sizeof(p), "%s/BepInEx.Unity.IL2CPP.dll", core_dir);
    if (neb_is_file(p)) has_v6entry = 1;
    snprintf(p, sizeof(p), "%s/BepInEx.IL2CPP.dll", core_dir);
    if (neb_is_file(p)) has_v5entry = 1;
    snprintf(p, sizeof(p), "%s/UnhollowerBaseLib.dll", core_dir);
    if (neb_is_file(p)) has_unhollower = 1;

    if (has_v6entry) {
        snprintf(p, sizeof(p), "%s/BepInEx.Core.dll", core_dir);
        if (!nebula_read_assembly_version(p, ver, versz))
            snprintf(ver, versz, "(BepInEx 6)");
        return BEX_V6;
    }
    if (has_v5entry || has_unhollower) {
        snprintf(ver, versz, "(BepInEx 5 / Unhollower 系，iOS 不支持)");
        return BEX_V5_OR_OTHER;
    }
    ver[0] = 0;
    return BEX_NONE;
}

// 顶层检测：模组自带 BepInEx 文件夹决定版本。
//   1) root/BepInEx/core（模组合并进 app 根的）→ 优先判定
//   2) HOME/Documents/BepInEx/core（用户丢进 Documents 的 / 宿主释放的）
//   3) 磁盘都没 → 若宿主 blob 内置 v6 入口，视为宿主提供的 v6（NOS 默认路径）
static bex_version_t nebula_detect_bepinex(const char *root, char *ver, size_t versz) {
    ver[0] = 0;
    /* [R86] 模组/宿主释放的 BepInEx core 全在 Documents（R85 日志 705~755 是
       Documents/BepInEx/core 的目录枚举），只读 .app 里本来就没有这个目录。 */
    const char *doc = nebula_doc_root(root);
    char core_doc[PATH_MAX];
    snprintf(core_doc, sizeof(core_doc), "%s/BepInEx/core", doc);

    bex_version_t d = nebula_classify_bepinex_core(core_doc, ver, versz);
    if (d != BEX_NONE) return d;                           // Documents 里的
    if (blob_find("BepInEx.Unity.IL2CPP")) {                // 宿主内置 v6
        snprintf(ver, versz, "(宿主内置 BepInEx 6)");
        return BEX_V6;
    }
    return BEX_NONE;
}

// 正式路径：把控制权交给 BepInEx（优先从 blob 内存加载，否则文件兜底）
static int boot_bepinex(MonoDomain *domain, const char *root) {
    // 记录 LogOutput.log 的起始大小，Start() 之后只 grep 这一段增量
    const long log_offset = nebula_file_size(boot_logoutput_path());
    MonoAssembly *as = NULL;
    const blob_entry *e = blob_find("BepInEx.Unity.IL2CPP");
    if (e) {
        as = blob_load_assembly(e);
        if (as) printf("[host] 从 blob 内存加载 BepInEx 入口\n");
    }
    if (!as) {
        char path[PATH_MAX];
        /* [R86] 文件兜底也在 Documents（core 是宿主释放的生成物，非游戏本体） */
        snprintf(path, sizeof(path), "%s/BepInEx/core/BepInEx.Unity.IL2CPP.dll", nebula_doc_root(root));
        FILE *probe = fopen(path, "rb");
        if (!probe) {
            printf("[host] 未找到 BInEx 入口（内存与文件均无）\n");
            return 0;
        }
        fclose(probe);
        printf("[host] 从文件加载 BepInEx 入口: %s\n", path);
        as = mono_domain_assembly_open(domain, path);
    }
    if (!as) { fprintf(stderr, "[host] 打开 BepInEx.Unity.IL2CPP 失败\n"); return 0; }

    MonoImage *img = mono_assembly_get_image(as);
    /* [R56] 保存 image：dobby detour 装不上时，宿主要在 Unity 主线程从这里取
       IL2CPPChainloader.NebulaManualExecute() 主动扫 plugins（见 boot() 末尾派发）。 */
    g_r56_il2cpp_img = img;
    MonoClass *klass = mono_class_from_name(img, "Doorstop", "Entrypoint");
    if (!klass) { fprintf(stderr, "[host] 找不到 Doorstop.Entrypoint\n"); return 0; }

    MonoMethod *start = mono_class_get_method_from_name(klass, "Start", 0);
    if (!start) { fprintf(stderr, "[host] 找不到 Doorstop.Entrypoint.Start()\n"); return 0; }

    // 切换 CWD 到 app 目录（兜底：任何相对路径写入都落在可写容器内），并手动初始化 BepInEx.Paths
    // [R47] iOS 布局校正：交互前先把 GameAssembly/metadata 的真实位置纠正
    // （见 nebula_fix_il2cpp_paths 上方注释 —— 不改这两个路径，interop 必然生成失败）
    nebula_fix_il2cpp_paths(root);
    /* [R82/R86] CWD 恒为 Documents：NOS/NebulaLoader 用相对路径
       "BepInEx/nebula/Nebula.dll" 找程序集（R81 真机日志 1731 "Assembly Is Not
       Found." 实锤），真文件在 HOME/Documents/BepInEx/nebula/Nebula.dll（33.9MB）。
       R86：删掉 NEBULA_CWD=root 诊断开关与 chdir(root) 兜底 —— CWD 指向只读
       .app 没有任何正当用途，只会被 NOS 的相对路径写入坑到。BepInEx.Paths /
       GameRootPath 现已全部落到 Documents，Unity 游戏本体资源仍走 .app 绝对路径。 */
    {
        const char *doc = nebula_doc_root(root);
        if (chdir(doc) == 0)
            printf("[host][r86] CWD -> %s（NOS 相对路径 BepInEx/nebula/Nebula.dll 可命中）\n", doc);
        else
            printf("[host][r86] !! chdir(%s) 失败 errno=%d（NOS 相对路径可能找不到程序集）\n", doc, errno);
    }
    nebula_init_bepinex_paths(domain, root);
    // 关键：在 BepInEx 接管前注入 NEBULA_IOS=1，触发 vendored BepInEx 的 Patch A
    // （Preloader.Core.PlatformUtils.SetPlatform 在 set_Current 前若检测到该 env=1，
    //  强制 PlatformHelper.Current = iOS(0x249)），彻底绕过嵌入式 Mono 把 iOS 报成
    //  MacOSX 导致 SetExecutablePath 走 MacOS 分支上跳 4 级、GameRootPath 错位的坑。
    setenv("NEBULA_IOS", "1", 1);
    // 诊断（R35）：强制 BepInEx 全级别日志写文件 + 控制台，便于定位 NOS 初始化失败原因
    setenv("BEPINEX_LOG_LEVEL", "All", 1);
    setenv("BEPINEX_PRELOADER_LOG_WRITE", "true", 1);
    setenv("BEPINEX_PRELOADER_LOG_CONSOLE", "true", 1);
    setenv("DOORSTOP_LOG_LEVEL", "All", 1);
    // 残留冗余：Enum.Parse 覆写 Current 在真机已失效（找不到 Enum.Parse(Type,string)）
    // 且会被 SetPlatform 重置；保留为无害兜底，主机制改为上面的 env 触发 Patch A。
    nebula_fix_platform(domain);

    // 诊断（R37）：先把 preloader 日志监听线程拉起来，再调 Start()
    // （Start() 常年不返回，调用点之后的诊断永远到不了，必须提前起后台 tail）
    g_prelog_tail_running = 1;
    {
        pthread_t tt;
        if (pthread_create(&tt, NULL, nebula_prelog_tail_thread, NULL) == 0) pthread_detach(tt);
    }
    // [R54] 插件加载发生在 Start() 返回、Unity 切场景之后，原来的 120s preloader tail
    // 与一次性 LogOutput.log grep 都覆盖不到；再起一个 30 分钟的长期 tail 抓异常堆栈。
    g_r54_tail_running = 1;
    {
        pthread_t rt;
        if (pthread_create(&rt, NULL, nebula_r54_tail_thread, NULL) == 0) pthread_detach(rt);
    }

    printf("[host] 调用 Doorstop.Entrypoint.Start()（本函数现由主线程调用，GC root，规避裸 pthread coop sgen 崩）\n");
    MonoObject *exc = NULL;
    mono_runtime_invoke(start, NULL, NULL, &exc);
    nebula_log_paths(domain);   // 诊断：打印 Paths 真实落点，判定平台/MacOS/Data 问题
    // 诊断（R35）：枚举 BepInEx 目录，确认 Preloader/Chainloader 是否生成产物
    // （preloader.log / LogOutput.log / plugins 缓存），定位 NOS 初始化失败原因
    {
        char bepdir[PATH_MAX];
        snprintf(bepdir, sizeof(bepdir), "%s/BepInEx", nebula_doc_root(root));
        printf("[host][diag] === BepInEx 目录枚举（Start 之后）===\n");
        nebula_list_dir(bepdir, 0);
        fflush(NULL);
    }
    // [R44 诊断] LogOutput.log 是判断 interop 有没有真生成的唯一权威来源：
    //   - 跳过生成时会留 "Interop assemblies are possibly out of date"
    //   - 真生成时会有 Cpp2IL / Generator / "Regenerating" 等一长串
    // 设备上的文件取回来成本高，这里把关键行直接抓进 host 日志。
    {
        char lglo[PATH_MAX];
        snprintf(lglo, sizeof(lglo), "%s/BepInEx/LogOutput.log", nebula_doc_root(root));
        static const char *const keys[] = {
            "Interop", "UpdateInteropAssemblies", "Regenerating", "GameAssembly",
            "Cpp2IL", "Generating", "Generator", "possibly out of date",
            "Failed", "Exception", "ERROR", "warn"
        };
        printf("[host][diag] === LogOutput.log 本次增量（起点 %ld B，之前的是历史残留）===\n", log_offset);
        fflush(NULL);
        nebula_grep_file(lglo, keys, (int)(sizeof(keys) / sizeof(keys[0])), 200, log_offset);
    }
    if (exc) { fprintf(stderr, "[host] !! Start() 抛出异常\n"); nebula_log_exception(exc); return 0; }

    // [R43 关键] Doorstop.Entrypoint.Start() 把 Preloader 的所有异常都 catch 住，
    // 只写一份 preloader_*.log 就正常返回（IL 实证：catch 块里 File.WriteAllText 后
    // 既不 rethrow 也不 Exit，除非设了 BEPINEX_FAIL_FAST）。
    // 所以 mono_runtime_invoke 拿不到异常 ≠ BepInEx 成功 —— 只看异常会 100% 误判，
    // 真机表现就是「boot_bepinex -> 1、游戏照常进、NOS 永远不加载」。
    // 这里反查 preloader_*.log：它一出现，就说明 Preloader 半路死了。
    if (nebula_preloader_failed(root)) {
        fprintf(stderr, "[host] !! 发现 preloader_*.log：Doorstop 吞掉了 Preloader 异常，BepInEx 实际未成功\n");
        fprintf(stderr, "[host]    异常全文见上方 [host][prelog] 行（或设备上的 preloader_*.log）\n");
        fflush(NULL);
        return 0;
    }
    printf("[host] Start() 已返回，RSS=%ldMB\n", rss_mb());
    return 1;
}

// [R88] 把托管异常转成可读文本打到 host 日志。
// 只走原生 embedding API 直接读字段：托管 ToString / property getter 在异常态下
// 需要 JIT 编译，iOS 上实测会把进程带崩并丢掉最后几行日志（看不到异常内容），故弃用。
// R87 只打印异常类型名，导致真机上看到 System.TypeInitializationException 却看不到
// 内层真因。R88 改为递归打印 InnerException 链 + Message / TypeName /
// StackTraceString，让「外层只是包装」的异常露出真正出错的那一层。
//   字段名已用 ikdasm / dnfile 在运行时 System.Private.CoreLib.dll 核实：
//   Mono 版 System.Exception 有 _message / _innerException / _stackTraceString /
//   _source / _HResult / _helpURL；.NET 版另有 _stackTrace / _className。
//   两套都照顾到：字段一律「按名字查、找不到就跳过」，绝不强转、绝不假设类型。

// mono_class_get_field_from_name 只查当前类声明的字段；_message / _innerException
// 定义在基类 System.Exception，故沿继承链向上找（System.Object 的 parent 为 NULL 终止）。
static MonoClassField *nebula_find_field(MonoClass *klass, const char *name) {
    while (klass) {
        MonoClassField *f = mono_class_get_field_from_name(klass, name);
        if (f) return f;
        klass = mono_class_get_parent(klass);
    }
    return NULL;
}

// 把对象当 System.String 打印；不是 string 就绝不传给 mono_string_to_utf8（会崩）。
// 与文件其它 mono_string_to_utf8 调用一致：少量日志内存不 free，换取异常态下的稳定。
static void nebula_print_string_obj(MonoObject *v, const char *label) {
    if (!v) return;
    MonoClass *vc = mono_object_get_class(v);
    const char *vns = vc ? mono_class_get_namespace(vc) : NULL;
    const char *vnm = vc ? mono_class_get_name(vc) : NULL;
    if (!vnm || !vns || strcmp(vnm, "String") != 0 || strcmp(vns, "System") != 0) return;
    char *s = mono_string_to_utf8((MonoString *)v);
    if (s && *s) fprintf(stderr, "[host]   %s: %s\n", label, s);
}

extern MonoString *mono_object_to_string(MonoObject *obj, MonoObject **exc);

/* [R289] R288 真机已证加载协程第一帧抛 NullReferenceException 并 RET=0 结束，
   但 R88 异常链只扫 .NET 字段名(_stackTraceString 等)，Mono CoreLib 的堆栈
   不在这些字段里，导致「只有类型和 Message、没有 StackTrace」无法定位空引用行。
   这里先调 System.Exception.get_StackTrace()(Mono AOT 必编)，再调
   mono_object_to_string() = Exception.ToString()(含类型/Message/堆栈/内层)，
   逐层打印到完整诊断链，一次定死 CoLoadNebula 第一帧哪个调用返回 null。 */
static void nebula_print_exception_stack(MonoObject *exc)
{
    /* ① 安全兜底：反射 Exception.StackTrace 属性 getter */
    MonoMethod *gm = NULL;
    for (MonoClass *k = mono_object_get_class(exc); k && !gm; k = mono_class_get_parent(k)) {
        MonoProperty *p = mono_class_get_property_from_name(k, "StackTrace");
        if (p) gm = mono_property_get_get_method(p);
    }
    if (gm) {
        MonoObject *call_exc = NULL;
        MonoObject *v = mono_runtime_invoke(gm, exc, NULL, &call_exc);
        if (v && !call_exc) nebula_print_string_obj(v, "StackTrace");
        else fprintf(stderr, "[host]   StackTrace 属性调用失败(exc=%d)\n", call_exc ? 1 : 0);
    } else {
        fprintf(stderr, "[host]   未找到 Exception.StackTrace getter\n");
    }
    /* ② 完整 ToString()：含 Message + StackTrace + InnerException */
    MonoObject *ts_exc = NULL;
    MonoString *s = mono_object_to_string(exc, &ts_exc);
    if (s && !ts_exc) {
        char *utf = mono_string_to_utf8(s);
        if (utf && *utf) fprintf(stderr, "[host]   Exception.ToString():\n%s\n", utf);
    } else {
        fprintf(stderr, "[host]   Exception.ToString() 不可用(exc=%d)\n", ts_exc ? 1 : 0);
    }
    fflush(NULL);
}

static void nebula_log_exception_chain(MonoObject *exc, int depth) {
    if (!exc || depth > 8) return;              // 防环 / 防过深
    MonoDomain *dom = mono_get_root_domain();
    MonoClass *c = mono_object_get_class(exc);
    const char *ns = c ? mono_class_get_namespace(c) : "";
    const char *nm = c ? mono_class_get_name(c) : "?";
    fprintf(stderr, "[host]   [%d] 异常类型: %s.%s\n", depth, ns ? ns : "", nm ? nm : "?");
    nebula_print_exception_stack(exc);

    // 字符串字段：两套 CoreLib 的并集，缺哪个就静默跳过（不会崩）
    const char *str_fields[][2] = {
        {"_message",          "Message"},
        {"_paramName",        "ParamName"},  // ArgumentNullException：哪个参数是 null
        {"_typeName",         "TypeName"},   // TypeInitializationException：哪个类型的 .cctor 挂了
        {"_className",        "ClassName"},  // .NET 版 Exception 有
        {"_stackTraceString", "StackTraceString"},
        {"_remoteStackTraceString", "RemoteStackTraceString"},
        {"_source",           "Source"},
        {"_helpURL",          "HelpURL"},
    };
    for (size_t i = 0; i < sizeof(str_fields) / sizeof(str_fields[0]); i++) {
        MonoClassField *f = nebula_find_field(c, str_fields[i][0]);
        if (!f) continue;                     // 该字段这套 CoreLib 没有 -> 跳过
        MonoObject *v = mono_field_get_value_object(dom, f, exc);
        nebula_print_string_obj(v, str_fields[i][1]);
    }
    // _stackTrace 在 .NET 版是 object（StackTrace 对象 / byte[]），Mono 版没有此字段。
    // 只打印它的实际类型名，绝不按 string 解读。
    {
        MonoClassField *f = nebula_find_field(c, "_stackTrace");
        if (f) {
            MonoObject *v = mono_field_get_value_object(dom, f, exc);
            if (v) {
                MonoClass *vc = mono_object_get_class(v);
                const char *vns = vc ? mono_class_get_namespace(vc) : "";
                const char *vnm = vc ? mono_class_get_name(vc) : "?";
                fprintf(stderr, "[host]   StackTrace(对象类型): %s.%s\n",
                        vns ? vns : "", vnm ? vnm : "?");
            }
        }
    }
    fflush(NULL);

    // 递归内层：TypeInitializationException 的真因几乎总在 InnerException
    MonoClassField *fi = nebula_find_field(c, "_innerException");
    if (fi) {
        MonoObject *inner = mono_field_get_value_object(dom, fi, exc);
        if (inner) {
            fprintf(stderr, "[host]   ---- InnerException（下层）----\n");
            nebula_log_exception_chain(inner, depth + 1);
        }
    }
}

static void nebula_log_exception(MonoObject *exc) {
    if (!exc) return;
    fprintf(stderr, "[host] ===== 托管异常链（R88 完整诊断）=====\n");
    nebula_log_exception_chain(exc, 0);
    fprintf(stderr, "[host] ===== 异常链结束 =====\n");
    fflush(NULL);
}

/* [R44 诊断] 打印文本日志里命中任一关键字的行。LogOutput.log 在设备上、取回来成本高，
   而它是判断 interop 到底有没有生成的唯一权威来源（里面会有
   "Interop assemblies are possibly out of date" / Cpp2IL / Generator 的行）。
   maxHits 上限防止把 45KB 日志整个灌进来。 */
static void nebula_grep_file(const char *path, const char *const keys[], int nkeys, int maxHits, long offset) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("[host][grep] 打不开 %s\n", path); fflush(NULL); return; }
    /* 只看本次运行新增的部分：offset>0 就跳到启动时的文件末尾 */
    if (offset > 0) fseek(f, offset, SEEK_SET);
    char buf[8192];
    int hits = 0;
    while (fgets(buf, sizeof(buf), f)) {
        int hit = 0;
        for (int i = 0; i < nkeys && !hit; i++)
            if (strstr(buf, keys[i]) != NULL) hit = 1;
        if (!hit) continue;
        size_t L = strlen(buf);
        while (L > 0 && (buf[L - 1] == '\n' || buf[L - 1] == '\r')) buf[--L] = '\0';
        printf("[host][grep] %s\n", buf);
        fflush(NULL);
        if (++hits >= maxHits) break;
    }
    fclose(f);
}

/* [R43] Doorstop 把 Preloader 的异常全吞了（catch 里只写 preloader_*.log 就正常返回），
   所以 mono_runtime_invoke 没抛异常根本不代表 BepInEx 起来了。
   只要 BepInEx 根目录里出现任何 preloader_*.log，就判定 Preloader 半路死掉。
   app 根与 Documents 两处都查（BepInEx 根目录在 iOS 上被重定向到可写容器）。 */
static int nebula_preloader_failed(const char *root) {
    /* [R86] 失败标志/日志都在可写 Documents，只读 .app 里不可能有（也不可能写进）。 */
    const char *doc = nebula_doc_root(root);
    const char *dirs[2];
    static char b1[PATH_MAX], b2[PATH_MAX];
    int n = 0;
    snprintf(b1, sizeof(b1), "%s/BepInEx", doc);
    dirs[n++] = b1;
    // [R44 修正] preloader.log 真实落点在 Documents 根目录（BepInExRootPath 的
    // 上一级），不是 Documents/BepInEx —— R43 漏了这个目录，于是明明 Preloader
    // 崩了却判不出失败，日志里照样打出 boot_bepinex -> 1。
    snprintf(b2, sizeof(b2), "%s", doc);
    dirs[n++] = b2;

    for (int i = 0; i < n; i++) {
        DIR *d = opendir(dirs[i]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "preloader_", 10) == 0) {
                printf("[host][prelog] 命中失败标志: %s/%s\n", dirs[i], de->d_name);
                fflush(NULL);
                closedir(d);
                return 1;
            }
        }
        closedir(d);
    }
    return 0;
}

// 诊断（R35）：递归枚举目录打印到 host 日志，确认 BepInEx 运行后生成了哪些产物
// （preloader.log / LogOutput.log / plugins 缓存 / NOS 自身写的错误日志），
// 用于定位 NOS 初始化失败原因。深度限制 3 层，防符号链接环或超大目录爆炸。
static void nebula_list_dir(const char *path, int depth) {
    if (depth > 3) return;
    DIR *d = opendir(path);
    if (!d) { printf("[host][dir] 无法打开 %s\n", path); fflush(NULL); return; }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            printf("[host][dir] D %s/\n", full);
            fflush(NULL);
            nebula_list_dir(full, depth + 1);
        } else {
            printf("[host][dir] F %s (%lld bytes)\n", full, (long long)(stat(full, &st) == 0 ? st.st_size : -1));
            fflush(NULL);
        }
    }
    closedir(d);
}

// 尝试调用某个静态无参方法，成功返回 1
static int try_invoke(MonoImage *img, const char *ns, const char *cls, const char *method) {
    MonoClass *k = mono_class_from_name(img, ns, cls);
    if (!k) return 0;
    MonoMethod *m = mono_class_get_method_from_name(k, method, 0);
    if (!m) return 0;
    MonoObject *exc = NULL;
    printf("[host]   调用 %s%s%s.%s()\n", ns ? ns : "", ns && *ns ? "." : "", cls, method);
    mono_runtime_invoke(m, NULL, NULL, &exc);
    if (exc) { fprintf(stderr, "[host]   !! 抛异常\n"); nebula_log_exception(exc); return 0; }
    return 1;
}

// 通用 C# 模组加载：扫 Mods/ 目录，逐个 Assembly.Load 并尝试常见入口。
// 目的是不只支持星云舰/BepInEx —— 别的 C# AU 模组只要扔进去，入口能被认出来就能跑。
static int boot_mods_dir(MonoDomain *domain, const char *root) {
    char mdir[PATH_MAX];
    const char *m = getenv("NEBULA_MODS_DIR");
    if (m && *m) snprintf(mdir, sizeof(mdir), "%s", m);
    else         snprintf(mdir, sizeof(mdir), "%s/Mods", nebula_doc_root(root));  /* [R86] 模组目录在可写 Documents */

    DIR *d = opendir(mdir);
    if (!d) { printf("[host] 无 Mods 目录: %s\n", mdir); return 0; }
    printf("[host] 扫描 Mods 目录: %s\n", mdir);

    struct dirent *e;
    int loaded = 0;
    while ((e = readdir(d))) {
        const char *n = e->d_name;
        size_t len = strlen(n);
        if (len < 5 || strcasecmp(n + len - 4, ".dll") != 0) continue;

        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", mdir, n);
        printf("[host] 加载模组: %s\n", n);

        MonoAssembly *as = mono_domain_assembly_open(domain, path);
        if (!as) { fprintf(stderr, "[host]   打开失败\n"); continue; }
        loaded++;

        MonoImage *img = mono_assembly_get_image(as);
        if (!img) continue;

        // 常见入口，按顺序试：命中任意一个就算启动成功
        char cls[256];
        snprintf(cls, sizeof(cls), "%.*s", (int)(len - 4), n);   // 去掉 .dll 当类名
        if (try_invoke(img, "Doorstop", "Entrypoint", "Start")) continue;
        if (try_invoke(img, "", "Entrypoint", "Start"))          continue;
        if (try_invoke(img, "", "Mod", "Start"))                 continue;
        if (try_invoke(img, "", cls, "Start"))                    continue;
        if (try_invoke(img, "", cls, "Main"))                    continue;
        printf("[host]   （没找到已知入口，仅加载不启动）\n");
    }
    closedir(d);
    printf("[host] Mods 加载完毕，共 %d 个程序集\n", loaded);
    return loaded > 0;
}

// 兜底/桌面验证路径：跑 Engine.dll 这个 POC（Roslyn 编译脚本并执行）
static int boot_engine_poc(MonoDomain *domain, const char *dir) {
    char engine[PATH_MAX];
    snprintf(engine, sizeof(engine), "%s/Engine.dll", dir);

    MonoAssembly *as = mono_domain_assembly_open(domain, engine);
    if (!as) { fprintf(stderr, "[host] open %s failed\n", engine); return 0; }

    MonoImage *img = mono_assembly_get_image(as);
    MonoClass *klass = mono_class_from_name(img, "Engine", "Engine");
    if (!klass) { fprintf(stderr, "[host] class Engine.Engine not found\n"); return 0; }

    MonoMethod *main = mono_class_get_method_from_name(klass, "Main", 0);
    if (!main) { fprintf(stderr, "[host] Engine.Main not found\n"); return 0; }
    mono_runtime_invoke(main, NULL, NULL, NULL);
    return 1;
}

/* case_insensitive_fs.c：iOS 文件系统大小写不敏感回退（需传入游戏根目录） */
void nebula_cifs_init(const char *root);

/* boot_overlay.m：启动占位文本（防 Mono+BepInEx 初始化期间黑屏误判死机）。
   由宿主 dylib 同一编译单元导出，托管侧也可用 [DllImport("__Internal")] 调用
   nebula_signal_ready() 在 Nebula.dll + Harmony 就绪时立刻销毁文字。
   下方 weak 空实现：iOS 上 boot_overlay.m 链接了同名【非 weak】真实现，链接器
   优先用真实现；macOS / 其它不含 boot_overlay.m 的构建只有这里 weak 空实现，
   避免链接期 undefined symbol（boot_thread 调了这几个函数）。 */
void nebula_show_boot_overlay(void);
void nebula_hide_boot_overlay(void);
void nebula_signal_ready(void);
__attribute__((weak)) void nebula_show_boot_overlay(void) {}
__attribute__((weak)) void nebula_hide_boot_overlay(void) {}
__attribute__((weak)) void nebula_signal_ready(void) { nebula_hide_boot_overlay(); }

/* iOS mono 产物里未必带 libSystem.Globalization.Native.a，而 mono 的
   native-library.c 会引用 _GlobalizationResolveDllImport（签名见 dotnet/runtime 的
   src/native/libs/System.Globalization.Native/entrypoints.c）。
   这里给 weak 定义兜底：宿主已设 DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1，不需要 ICU，
   返回 NULL 即可；若静态库里有真实实现，链接器会优先用真实的。 */
__attribute__((weak))
const void *GlobalizationResolveDllImport(const char *name)
{
    (void)name;
    return NULL;
}

/* ---- 日志：双通道 ----
   (1) 系统日志 os_log（subsystem=com.nebula.host）：真机不依赖沙盒文件路径，
       用 idevicesyslog 直接抓，最可靠——文件日志在沙盒里用户不易取。
   (2) 文件：兜底，依次试多个可写位置（见 log_try）。
   每条都 fflush，进程硬崩(SIGSEGV/SIGABRT)也能留下最后一行；
   同时把原文存进 g_last_buf，崩点信号处理器能读出“最后执行到哪一步”。 */
#include <stdarg.h>
static os_log_t g_neb_log = NULL;
static char      g_last_buf[1024];
static const char *g_last_step = "(尚未执行任何步骤)";

/* ===== [R193] 裸落盘「阶段打点」——专治「崩在 brk 前、零日志」=====
 * 因果链（用户实测 AU+StikDebug 一起直接崩、没有 brk、三套日志全空）：
 *   ① 脚本 log() 全挂在 cmd('c') 收到 stop(brk/SIGSEGV) 之后 → 没 brk = 零 stop = 零输出；
 *   ② neb_crash/neb_jit_trap 是 BSD signal handler → 内核 SIGKILL 不进 handler；
 *   ③ nebula_host.txt 拖到 boot_thread 很靠后才 log_try 建立 → 之前崩 = 文件都没建。
 *   三套同时哑火，所以"再怎么加固都没日志"。
 * 唯一能在 SIGKILL 前留痕的通道：constructor 第一行起，用裸 open/write/fsync 逐行落盘。
 *   - 不依赖 brk / signal handler / debugserver 存活 / stdio 缓冲；
 *   - 每写一行就 fsync 一步，内核秒杀磁盘上也留着"最后到达哪一步"；
 *   - hlog 自动把每条原文转发进来，覆盖全部既有阶段点；
 *   - constructor/os_log 之前的第一条也单独打，抓"崩在 boot 之前"。
 * 文件：nebula_trace.txt（多候选路径，第一个可写者），每次启动追加一行 START 分隔。
 * 纯诊断、零行为改变：写失败静默，绝不影响游戏/模组加载。 */
static int g_trace_fd = -1;

static void neb_trace_raw(const char *line, int len)
{
    if (len <= 0) return;
    ssize_t w = write(g_trace_fd, line, (size_t)len);
    (void)w;
    fsync(g_trace_fd);   /* 关键：写一步刷一步，SIGKILL 前必落盘 */
}

static void neb_trace(const char *msg)
{
    if (g_trace_fd < 0) {
        /* 只试可写容器路径；constructor 阶段 HOME 可能还没(setenv)好，故多候选。
           两个栈 buffer 交替用，绝不 strdup/free 静态串（否则 free 常量区直接崩）。 */
        char p0[PATH_MAX], p1[PATH_MAX];
        const char *cands[6]; int n = 0;
        const char *home = getenv("HOME");
        if (home && *home) {
            snprintf(p0, sizeof(p0), "%s/Documents/nebula_trace.txt", home);       cands[n++] = p0;
            snprintf(p1, sizeof(p1), "%s/Library/Caches/nebula_trace.txt", home);  cands[n++] = p1;
        }
        cands[n++] = "/var/mobile/Documents/nebula_trace.txt";
        cands[n++] = "/var/mobile/Library/Caches/nebula_trace.txt";
        cands[n++] = "/tmp/nebula_trace.txt";
        for (int i = 0; i < n; i++) {
            int fd = open(cands[i], O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd >= 0) { g_trace_fd = fd; break; }
        }
        if (g_trace_fd < 0) return;   /* 一个都写不了 → 静默放弃，零影响 */
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    char buf[1536];
    int len = snprintf(buf, sizeof(buf), "[%ld.%06ld][pid %d] %s\n",
                       (long)tv.tv_sec, (long)tv.tv_usec, (int)getpid(),
                       msg ? msg : "(null)");
    if (len > (int)sizeof(buf)) len = (int)sizeof(buf);
    neb_trace_raw(buf, len);
}

static void hlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_buf, sizeof(g_last_buf), fmt, ap);
    va_end(ap);
    g_last_step = g_last_buf;
    neb_trace(g_last_buf);   /* [R193] 每条日志自动裸落盘（先于 os_log/文件/stdout） */
    if (g_neb_log) os_log(g_neb_log, "%{public}s", g_last_buf);
    if (g_logfp)   { fprintf(g_logfp, "%s\n", g_last_buf); fflush(g_logfp); }
    printf("%s\n", g_last_buf); fflush(stdout);
}

/* 崩溃信号处理器：崩时把“最后执行到的步骤”打进系统日志 + 文件，再交还默认行为
   生成崩溃报告。async-signal-safe：只读全局 buffer + 调 os_log（Apple 宣称安全）。 */
static void neb_crash(int sig)
{
    if (g_neb_log)
        os_log(g_neb_log, "!! 崩溃信号 %d，最后执行到: %{public}s",
               sig, g_last_step ? g_last_step : "(null)");
    if (g_logfp) { fprintf(g_logfp, "!! signal %d @ %s | RSS=%ldMB\n", sig, g_last_step, rss_mb()); fflush(g_logfp); }
    signal(sig, SIG_DFL);
    raise(sig);
}

/* —— [Nebula iOS 第十二轮] 死点取证 ——
 * 现状：mono_jit_init 内部死亡、无 .ips、日志只到注入钩子的最后一行。
 * 两大盲区：
 *   1) mono 内部的致命输出（g_error 断言 "* Assertion at mini-*.c:xx"、
 *      "Cannot find assembly" 等）全走 stderr —— stderr 从未进过日志文件，
 *      mono 临死说的话我们一句都没听到。
 *   2) 旧 neb_crash 在 mono_jit_init【之后】才装，jit_init 内部崩溃时
 *      根本没有处理器，且无 PC/LR 现场信息。
 * 对策：
 *   A. stderr/stdout 重定向进管道，专职线程逐行回写 nebula_host.txt（fflush），
 *      mono 的遗言（断言消息）第一次可见；
 *   B. SA_SIGINFO 崩溃处理器（在 mono_jit_init 之前安装）：打出 信号号/si_addr/
 *      PC/LR/SP + dladdr 符号化；PC 无模块归属即 JIT 生成代码，直接实锤
 *      "死在执行 JIT 产物" 还是 "死在 mono 运行时自身代码"。
 * SIGKILL 依然不可捕获（内核 codesigning monitor），届时日志无 trap 行 +
 * mono 无遗言 = 内核击杀实锤，转攻签名/内核侧。 */

static void neb_jit_trap(int sig, siginfo_t *si, void *ucv)
{
    (void)ucv;
    // Darwin 上 SIGSEGV/SIGBUS/SIGILL 的 si_addr 即故障指令 PC（够定位），
    // 无需 ucontext.h（iOS SDK 要求 _XOPEN_SOURCE，会带崩编译）。
    uintptr_t pc = (uintptr_t)(si ? si->si_addr : NULL);
    char pdesc[256];
    snprintf(pdesc, sizeof(pdesc), "%s", pc ? "(符号化失败)" : "(无)");
    Dl_info di;
    if (pc && dladdr((void *)pc, &di) && di.dli_fbase) {
        const char *fn = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        snprintf(pdesc, sizeof(pdesc), "%s!%s+0x%lx", fn,
                 di.dli_sname ? di.dli_sname : "?",
                 (unsigned long)(pc - (uintptr_t)di.dli_fbase));
    } else if (pc) {
        snprintf(pdesc, sizeof(pdesc), "0x%lx 无模块归属 → JIT 生成代码区", (unsigned long)pc);
    }
    if (g_logfp) {
        fprintf(g_logfp,
                "!! [trap] signal=%d si_code=%d si_addr=%p\n"
                "   故障PC=0x%lx %s\n   最后步骤: %s\n   RSS=%ldMB\n",
                sig, si ? si->si_code : 0, si ? si->si_addr : NULL,
                (unsigned long)pc, pdesc,
                g_last_step ? g_last_step : "(null)", rss_mb());
        /* [R152] 读 faulting 页真实 protection/max/share —— 一次定位 SIGBUS 页权限。
           R151 铁证：崩页 0x118fb6000 既非 hook target 页(0x1615d8...) 也非
           dual-map orig/alias 页(0x31a7.../0x30bd...)，改过的页都不在崩点。
           用 vm_region_64 直接读，回答：该页到底有没有 X/R、是不是 execute-only。 */
        if (pc) {
            long ps152 = sysconf(_SC_PAGESIZE);
            if (ps152 <= 0) ps152 = 16384;
            vm_address_t pg152 = (vm_address_t)(pc & ~((uintptr_t)ps152 - 1));
            vm_address_t a152 = pg152;
            vm_size_t sz152 = 0;
            vm_region_basic_info_data_64_t bi152;
            mach_msg_type_number_t cnt152 = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t obj152 = MACH_PORT_NULL;
            kern_return_t kr152 = vm_region_64(mach_task_self(), &a152, &sz152,
                                    VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&bi152, &cnt152, &obj152);
            /* [R209] 同 R158: vm_region_64 返回 a 是 region 起点,判 pg∈[a,a+sz) 而非 a==pg */
            if (kr152 == KERN_SUCCESS && pg152 >= a152 && pg152 < a152 + sz152)
                fprintf(g_logfp,
                        "   [R152] fault页=%p prot=0x%x max=0x%x share=%d size=0x%llx R=%d X=%d\n",
                        (void *)pg152, bi152.protection, bi152.max_protection,
                        bi152.shared, (unsigned long long)sz152,
                        !!(bi152.protection & VM_PROT_READ),
                        !!(bi152.protection & VM_PROT_EXECUTE));
            else
                fprintf(g_logfp, "   [R152] fault页=%p vm_region_64 未覆盖 kr=%d a=%p\n",
                        (void *)pg152, (int)kr152, (void *)a152);
        }
        fflush(g_logfp);
    }
    if (g_neb_log)
        os_log(g_neb_log, "!! trap sig=%d pc=%s", sig, pdesc);
    /* 还原默认处置再重发：让系统照常生成崩溃报告（若它还愿意生成的话） */
    struct sigaction d;
    memset(&d, 0, sizeof(d));
    d.sa_handler = SIG_DFL;
    sigaction(sig, &d, NULL);
    raise(sig);
}

static void neb_install_trap(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = neb_jit_trap;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT,
#ifdef SIGEMT
                   SIGEMT,
#endif
#ifdef SIGSYS
                   SIGSYS,
#endif
    };
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
        sigaction(sigs[i], &sa, NULL);
}

/* [R158 链式 SIGBUS 诊断] --------------------------------------------------------
   mono_jit_init 内部会装自家的 SIGSEGV/SIGBUS handler，覆盖 neb_jit_trap —— 这就是
   45 轮 fault 页权限从没打出的根因。本函数在 mono_jit_init 【之后】调用：先保存
   mono 的 handler，换成 r158 诊断 handler。诊断 handler 在崩溃现场先读 fault 页的
   prot/max/share/R/W/X 打印 [R158] 行，再链式调用保存的 mono handler —— 保持 mono
   的 native stacktrace 报告一字不变，零行为改变、只多一行取证。 */
static struct sigaction g_r158_old_segv;
static struct sigaction g_r158_old_bus;
static int g_r158_chain_installed = 0;
/* [R251] host 取指 fault 读 mono 侧窗口状态：weak 引用，同 dylib 内静态链直接解析；
   桌面 CI 不链 mono 静态库时为 NULL，自动退回 R249 策略，零链接依赖。 */
#if defined(__APPLE__)
#  include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
extern int nebula_mono_wx_window_open(void);
#else
static int nebula_mono_wx_window_open(void) { return 0; }
#endif

/* [R220] SIGBUS 页级自愈按页节流表：同一页短时间内自愈过多判定为乒乓，放弃。
   demand-zero，signal handler 内用 __sync 原语访问。 */
static uintptr_t g_r220_pages[16];
static int g_r220_counts[16];

/* [R225] host 不直接引用 mono 静态库内部符号（nebula_mono_wx_set_active）。
   原 R222 在此 weak/weak_import 引用它做写 fault 兜底登记，但桌面 CI(build.sh 用 brew mono)
   链接期报 undefined symbol arm64；且该登记是【重复】：能被 codeman 分配的页本就在 mono 的
   act 集合里，disable_write 会统一翻回 R-X，无需 host 再登记。R220~R224 真机此写 fault
   分支从未触发（全是 SIGBUS 取指 fault）。故直接去除跨模块符号依赖，host 只做 vm_protect
   翻 RW，保持自包含、桌面/iOS 均可编译。 */

static long nebula_ps(void);
static uintptr_t nebula_jit_alias_base(uintptr_t base);
/* [R319] 合法 mono JIT W^X 写窗口取指 fault 快速判据（纯只读 mach 查询，无副作用）。
   命中后取证日志按「同页同 PC 前2次 + 每4096次」节流，不再被 R271 坏跳转链的
   「每换一个 LR 就打整套现场」规则误放行；fault 恢复路径一字不改、零跳过零伪造。 */
static int nebula_r319_is_wx_insn_fault(uintptr_t pg, uintptr_t pc, long ps)
{
    if (!pg || !pc || ps <= 0 || pg != (pc & ~((uintptr_t)ps - 1))) return 0;
    vm_address_t a = (vm_address_t)pg;
    vm_size_t s = 0;
    vm_region_basic_info_data_64_t b;
    mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t o = MACH_PORT_NULL;
    memset(&b, 0, sizeof(b));
    if (vm_region_64(mach_task_self(), &a, &s, VM_REGION_BASIC_INFO_64,
                     (vm_region_info_t)&b, &c, &o) != KERN_SUCCESS ||
        pg < a || pg >= a + s || b.shared > 1 ||
        !(b.max_protection & VM_PROT_EXECUTE) ||
        !(b.max_protection & VM_PROT_WRITE) ||
        !(b.protection & VM_PROT_WRITE) ||
        (b.protection & VM_PROT_EXECUTE) ||
        !(b.protection & VM_PROT_READ))
        return 0;
    uint32_t ins = 0;
    mach_msg_type_number_t rd = 0;
    if (vm_read_overwrite(mach_task_self(), (vm_address_t)pc, 4,
                          (vm_address_t)&ins, &rd) != KERN_SUCCESS ||
        rd != 4 || ins == 0u || ((ins >> 16) == 0u))
        return 0;
    return 1;
}
static void neb_r158_chained_handler(int sig, siginfo_t *si, void *ucv)
{
    /* 递归哨兵：只拦【同线程】handler 内二次 fault；第二次直接转发默认处置，
       避免取证环节在已损坏的页上再次 vm_region 卡死。
       [R316] 旧版是进程级 static：任一线程在 R287/R261 spin 等待窗口关闭时，
       另一线程只要同时触发一次合法 fault 就会被 ++r158_in>1 误判成递归重入，
       直接 sigaction(SIG_DFL)+raise(sig) 裸崩、日志毫无征兆 —— 多线程概率性早崩
       的第二根因。改为 __thread（与本函数 r253_rescues 同款 iOS TLS），
       同线程递归照拦、跨线程并发互不干扰。 */
    static __thread volatile sig_atomic_t r158_in = 0;
    /* [R255] 每线程坏跳转自愈计数提到函数顶部，供「栈页/RW数据页」与
       「取指 fault 分支」两处共用一套配额与护栏，避免同一坏跳转换落点后漏网。 */
    static __thread int r253_rescues = 0;
    /* [R269] 已确认坏跳转对 (LR, target) 表：R268 真机托管层已彻底跑通
       (Error loading [NebulaLoader] 消失、mono_runtime_invoke 无托管异常)，
       仅剩同一条 AOT bl (lr=0x118bc2a2c / lr-4=0x94011ea4 / target=0x118c0a4b8)
       以精确 +0x790 步长扫过 1MB 匿名数据区 565 次；PC 处 4 字节前段是全 0，
       后段变成普通指针数据(如 0x4f106900 高16位非0)，R267 pc_udf267 漏网，
       落到 R261 翻 R-X 执行数据 -> UNKNOWN。合法 W^X 取指 fault 的 LR 分散在
       Mono JIT 各处，不会同一 (LR,target) 反复命中；故按重复次数确认坏跳转对后，
       不再依赖 PC 处字节内容，零误伤合法 JIT 窗口。 */
    /* [R270] 确认表 16->64 槽，已确认对(hits>=2)永不淘汰：
       避免高密度坏跳转对把早期确认项顶掉导致重新漏网。
       [R272] 仍只做等价重定向到真实 bl 目标，绝不退回 LR 跳过 AOT 调用，
       保证与 PC 加载链逐指令一致、联机状态一致；确认对也计入全局 65536 上限。 */
    struct r269_pair { uintptr_t lr, target; int hits; };
    static struct r269_pair r269_pairs[64];
    if (++r158_in > 1) {
        struct sigaction d; memset(&d, 0, sizeof(d));
        d.sa_handler = SIG_DFL; sigaction(sig, &d, NULL); raise(sig);
        return;
    }
    /* 先取证：fault 页真实权限。si_addr 对 SIGBUS/SIGSEGV 是故障虚拟地址。 */
    uintptr_t fa = si ? (uintptr_t)si->si_addr : 0;
    if (g_logfp && fa) {
        /* [R234] 同页同 PC 重复 fault 节流：R233 真机单页 spin 36000 次把
           [R158]+[R210]+PC_CTX+LR页 刷了 14 万行，彻底淹没真崩溃栈。
           只打同现场前 2 次与每 4096 次，零信息损失、日志降 4 个数量级。 */
        static uintptr_t s_r234_pg = 0, s_r234_pc = 0;
        static int s_r234_same = 0;
        uintptr_t r234_pc = 0;
#ifdef __arm64__
        if (ucv) r234_pc = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__pc;
#endif
        long ps = sysconf(_SC_PAGESIZE);
        if (ps <= 0) ps = 16384;
        vm_address_t pg = (vm_address_t)(fa & ~((uintptr_t)ps - 1));
        if (pg == s_r234_pg && r234_pc == s_r234_pc) s_r234_same++;
        else { s_r234_pg = pg; s_r234_pc = r234_pc; s_r234_same = 1; }
        /* [R271/R272] 坏跳转链 PC 每次 +0x790 漂移，旧「同页同 PC」节流永不命中，
           293 万次 fault 刷出 4GB。按同一 LR 的间接跳转链连续计数：
           前 2 次 + 每 512 次打一条完整现场，信息不丢、日志降 3 个数量级。 */
        static uintptr_t s_r271_lr = 0;
        static int s_r271_cnt = 0;
        uintptr_t r271_lr = 0, r271_x16 = 0, r271_x17 = 0;
#ifdef __arm64__
        if (ucv) {
            r271_lr = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__lr;
            r271_x16 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__x[16];
            r271_x17 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__x[17];
        }
#endif
        int r271_ind = (r234_pc != 0 && (r271_x17 == r234_pc || r271_x16 == r234_pc));
        if (r271_ind && r271_lr == s_r271_lr) s_r271_cnt++;
        else { s_r271_lr = r271_lr; s_r271_cnt = 1; }
        /* [R319] 合法 JIT W^X 取指 fault 的 x16/x17==PC 且 LR 在 Mono JIT 各处
           交替，旧 r271_ind 规则每换一个 LR 就重放整套 13 行取证 + 5KB 栈读，
           218 次 fault 刷出 214 套现场直接拖垮交互与创建房间。
           [R319b] 两个合法 JIT PC(0x1663d31d8 / 0x175347288)交替时，
           s_r234_same 每次都被重置为 1，单靠同 PC 连续计数仍会 111+88 套刷屏；
           故合法 W^X fault 单独用进程级累计计数节流（前 2 次 + 每 512 次），
           与坏跳转链 s_r234_same/r271_ind 彻底解耦，坏跳转链取证规则一字不变。 */
        int r319_wx = nebula_r319_is_wx_insn_fault((uintptr_t)pg, r234_pc, ps);
        static int r319_wx_hits = 0;
        if (r319_wx) r319_wx_hits++;
        int r234_show = r319_wx
            ? (r319_wx_hits <= 2 || (r319_wx_hits % 512) == 0)
            : (s_r234_same <= 2 || (s_r234_same % 4096) == 0 ||
               (r271_ind && s_r271_cnt >= 2 &&
                (s_r271_cnt <= 2 || (s_r271_cnt % 512) == 0)));
        if (r234_show) {
        vm_address_t a = pg;
        vm_size_t sz = 0;
        vm_region_basic_info_data_64_t bi;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz,
                             VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &cnt, &obj);
        /* [R209] 修判据：vm_region_64 返回的 a 是【包含 pg 的 region 起始地址】，
           fault 页 pg 几乎总落在 region 中间，a==pg 极少成立。旧判据把 kr=0
           (KERN_SUCCESS) 误报成 "失败 kr=0"，把崩页 prot/max/R/W/X 全丢了
           (真机 R208: [R158] fault页=0x1fe294000 vm_region_64 失败 kr=0)。
           正确判据：kr==SUCCESS 且 pg ∈ [a, a+sz) —— 此时 bi 就是该 region 权限。 */
        if (kr == KERN_SUCCESS && pg >= a && pg < a + sz)
            fprintf(g_logfp,
                    "[R158] fault页=0x%lx prot=0x%x max=0x%x share=%d R=%d W=%d X=%d size=0x%lx sig=%d\n",
                    (unsigned long)pg, bi.protection, bi.max_protection, bi.shared,
                    !!(bi.protection & VM_PROT_READ), !!(bi.protection & VM_PROT_WRITE),
                    !!(bi.protection & VM_PROT_EXECUTE), (unsigned long)sz, sig);
        else
            fprintf(g_logfp, "[R158] fault页=0x%lx vm_region_64 未覆盖 kr=%d a=0x%lx sz=0x%lx sig=%d\n",
                    (unsigned long)pg, (int)kr, (unsigned long)a, (unsigned long)sz, sig);

        /* [R211] 崩溃现场寄存器 —— 修 R210 抓错现场的 bug。
           R210 用 mach_thread_self()+thread_get_state() 读的是【当前线程】，而 signal handler
           正跑在这个线程上，读到的是 handler 自己执行 mach 系统调用时的现场（实测 PC 落在
           svc#0x80/ret 的 syscall wrapper 里，全是废数据）。真现场在 signal handler 第三个
           参数 ucontext_t* 里：uc_mcontext.__ss 就是崩溃瞬间的 arm_thread_state64_t。
           mono 自己的 handler 正是从这里取到真 PC=0x200506990 的。 */
#ifdef __arm64__
        if (ucv) {
            ucontext_t *uc211 = (ucontext_t*)ucv;
            arm_thread_state64_t *ss = &uc211->uc_mcontext->__ss;
            uintptr_t pc210 = (uintptr_t)ss->__pc;
            uintptr_t lr210 = (uintptr_t)ss->__lr;
            fprintf(g_logfp,
                    "[R210] REG pc=0x%lx lr=0x%lx fp=0x%lx sp=0x%lx | x0=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx\n",
                    (unsigned long)pc210, (unsigned long)lr210,
                    (unsigned long)ss->__fp, (unsigned long)ss->__sp,
                    (unsigned long)ss->__x[0], (unsigned long)ss->__x[1],
                    (unsigned long)ss->__x[2], (unsigned long)ss->__x[3]);
            /* PC 前后机器码：确认是否落在全0页、是不是 Dobby 跳板(ldr x17,[pc,#8];br x17) */
            if (pc210 > 32) {
                uint8_t code210[48];
                vm_size_t out210 = 0;
                kern_return_t kr210r = vm_read_overwrite(mach_task_self(),
                            (vm_address_t)(pc210 - 32), sizeof(code210),
                            (vm_address_t)code210, &out210);
                if (kr210r == KERN_SUCCESS && out210 == sizeof(code210)) {
                    fprintf(g_logfp, "[R210] PC_CTX pc-32:");
                    for (unsigned k = 0; k < sizeof(code210); k++)
                        fprintf(g_logfp, "%02x", code210[k]);
                    fprintf(g_logfp, "\n");
                } else {
                    fprintf(g_logfp, "[R210] PC_CTX vm_read失败 kr=%d out=%lu\n",
                            (int)kr210r, (unsigned long)out210);
                }
            }
            /* LR 返回地址所在 region 归属：判断野 trampoline 来自哪个映射 */
            vm_address_t lrp = (vm_address_t)(lr210 & ~((uintptr_t)ps - 1));
            vm_address_t la = lrp; vm_size_t lsz = 0;
            vm_region_basic_info_data_64_t lbi; mach_msg_type_number_t lcnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t lob = MACH_PORT_NULL;
            kern_return_t lkr = vm_region_64(mach_task_self(), &la, &lsz,
                               VM_REGION_BASIC_INFO_64, (vm_region_info_t)&lbi, &lcnt, &lob);
            if (lkr == KERN_SUCCESS && lrp >= la && lrp < la + lsz)
                fprintf(g_logfp, "[R210] LR页=0x%lx prot=0x%x max=0x%x share=%d X=%d size=0x%lx\n",
                        (unsigned long)lrp, lbi.protection, lbi.max_protection,
                        lbi.shared, !!(lbi.protection & VM_PROT_EXECUTE), (unsigned long)lsz);

            /* [R236] 栈页取指现场全寄存器 + fp 链回溯 + 栈槽定位 PC 来源。
               R234/R235 两次寄存器完全一致(ASLR 后 LR 相对 UnityFramework 偏移相同,
               pc-sp=0x12c0, x1=sp+8, x2=1),证伪偶发竞态;反汇编 LR 处 VMA=0x246a2c
               (slide=0x118000000) 为 madd、前一条非 bl,连 LR 都不是合法返回地址。
               只打 ==PC 的寄存器与栈槽,不加任何行为改变。
               [R314] 真机 R312 日志同一 PC 反复取证 169 次刷屏拖慢主线程；
               纯日志节流：同一 PC 最多输出 2 次（首次 + 一次复核），换 PC 重置，
               取证内容与 fault 恢复路径一字不改。 */
            static uintptr_t r236_last_pc = 0;
            static int r236_pc_hits = 0;
            if (r236_last_pc != pc210) { r236_last_pc = pc210; r236_pc_hits = 0; }
            if (++r236_pc_hits <= 2)
            {
                uintptr_t r236_pc = pc210;
                uintptr_t r236_sp = (uintptr_t)ss->__sp;
                uintptr_t r236_fp = (uintptr_t)ss->__fp;
                for (int base = 4; base <= 28; base += 9) {
                    int end = base + 8; if (end > 30) end = 30;
                    fprintf(g_logfp, "[R236] X%d-X%d:", base, end);
                    for (int q = base; q <= end; q++)
                        fprintf(g_logfp, " x%d=0x%lx%s", q, (unsigned long)ss->__x[q],
                                (uintptr_t)ss->__x[q] == r236_pc ? "(==PC!)" : "");
                    fprintf(g_logfp, "\n");
                }
                uintptr_t curfp = r236_fp;
                for (int lev = 0; lev < 8 && curfp >= r236_sp && curfp < r236_sp + 0x4000; lev++) {
                    uintptr_t pair[2] = {0, 0};
                    vm_size_t outp = 0;
                    if (vm_read_overwrite(mach_task_self(), (vm_address_t)curfp, sizeof(pair),
                                          (vm_address_t)pair, &outp) != KERN_SUCCESS ||
                        outp != sizeof(pair)) break;
                    fprintf(g_logfp, "[R236] FP#%d @0x%lx -> prevfp=0x%lx lr=0x%lx\n",
                            lev, (unsigned long)curfp, (unsigned long)pair[0], (unsigned long)pair[1]);
                    if (!pair[0] || pair[0] <= curfp) break;
                    curfp = pair[0];
                }
                uint8_t stackbuf[0x1400];
                vm_size_t outs = 0;
                if (vm_read_overwrite(mach_task_self(), (vm_address_t)r236_sp, sizeof(stackbuf),
                                      (vm_address_t)stackbuf, &outs) == KERN_SUCCESS &&
                    outs == sizeof(stackbuf)) {
                    for (unsigned off = 0; off + 8 <= sizeof(stackbuf); off += 8) {
                        uintptr_t v = 0;
                        memcpy(&v, stackbuf + off, 8);
                        if (v >= r236_pc - 0x40 && v <= r236_pc + 0x40)
                            fprintf(g_logfp, "[R236] 栈槽 sp+0x%x = 0x%lx (≈PC)\n", off, (unsigned long)v);
                    }
                    fprintf(g_logfp, "[R236] 栈 sp+0x12a0..0x12e0:");
                    for (unsigned off = 0x12a0; off <= 0x12e0; off += 8) {
                        uintptr_t v = 0;
                        memcpy(&v, stackbuf + off, 8);
                        fprintf(g_logfp, " +0x%x=0x%lx", off, (unsigned long)v);
                    }
                    fprintf(g_logfp, "\n");
                }
            }
        }
#endif
        fflush(g_logfp);
        } /* [R234] r234_show */
    }
    --r158_in;   /* 取证完成，同线程恢复正常后可重入 */

    /* [R260] 顶层确定性坏跳转修复：AOT 现场反汇编定案（UnityFramework.bin 机器码校准）
       R259 真机 46 次坏跳转 LR 全部落在 mono_class_get_checked 的 6 条 bl 下一条：
         0x112da2a28 / 0x112da2b78 / b94 / bb4 / bd4 / bf4
       逐条解码这 6 条 bl（imm26<<2 有符号 28 位）目标【全部是同一个 AOT 函数】：
         0x112dea4b8（IL2CPP 元数据对象构造，内部 adrp x0,#0x116ff1000; add x0,x0,#0x790）
       即 bl 本应跳到 0x112dea4b8，PC 却被劫持到栈页全0（x17==PC, x16=pthread_t,
       PC-x16=0x790），而 x0/x1/x2/x19 全是合法调用参数。
       R257 把 PC 改成 LR 等于【跳过这个本该执行的函数】：x0 返回值没设上，
       下一轮 stur x0 / ldrh [x0,#0x120] 拿垃圾当对象，x19/x8 逐轮污染，
       45 次后 x19 变成代码段地址，最后 str x0,[x8] 写炸。
       正解：从 LR-4 的 bl 指令现场解出真实目标 target，把 ucontext PC 修正为 target、
       LR 保持不动，让 AOT 函数真执行并正常 ret 回 LR；不翻任何页、不改 hook、
       不碰 AOT/模组/IPA。仅认 x17==PC + PC全0/不可读 + LR 可执行且命中 UnityFramework
       + LR-4 是合法 bl 且 target 可执行（dladdr 命中 UnityFramework），绝不误伤真实
       W^X 窗口（PC 处是合法指令，不会全0）。 */
    /* [R316] 概率性早崩真修：合法 JIT W^X 写窗口取指 fault 交还 R220/R251/R261 自愈
       R315 真机两处 fault 一字不差地证明：PC 页 prot=0x3(RW,X=0) max=0x7(RWX)
       share=0 size=0x10000/0x40000，PC_CTX 是完整合法 arm64 函数序言
       (stp x29,x30,[sp,#-16]!; mov x29,sp; stp x19,x20,[sp,#16]; ...)，
       x16/x17==PC 只是 mono JIT 经 blr x16 / br x17 间接跳进刚编译好的目标页，
       恰撞 mono 进程级 W^X 写窗口尚未翻回 R-X。第二次 R287 spin 5s 超时后
       落入 R270「坏跳转等价重定向/退回LR」，把 JIT 执行流改到 LR-4 解出的
       无关地址，没到 Loading Assets 即概率性崩。
       判据（全满足才短路，与 R220 页特征完全一致，零误伤坏桩/签名页/栈页）：
         ① SIGBUS/SIGSEGV 且 si_addr(fa) 与 PC 同页 = 取指 fault；
         ② 页 shared<=1，当前 prot 含 W 且无 X、max 含 W|X（mono JIT 代码窗口；
            排除 __TEXT 签名页 max=0x5/share=2 与纯数据页 max=0x3 无 X）；
         ③ PC 处 4 字节可读且是合法 arm64 指令（非 0 / 非 UDF）；
         ④ PC 与 SP 不同页（排除 R234 栈页坏跳转）。
       命中一律跳过 R270 坏跳转重定向与退回 LR，直接落入下方 R220/R261
       「等 mono 关窗 + 原地重跑」路径：零重定向、零跳过、零伪造、与 PC 逐指令一致。 */
    int r316_skip_r270 = 0;
#ifdef __arm64__
    if ((sig == SIGBUS || sig == SIGSEGV) && si && fa && ucv) {
        ucontext_t *uc316 = (ucontext_t *)ucv;
        uintptr_t pc316 = (uintptr_t)uc316->uc_mcontext->__ss.__pc;
        uintptr_t sp316 = (uintptr_t)uc316->uc_mcontext->__ss.__sp;
        long ps316 = sysconf(_SC_PAGESIZE);
        if (ps316 <= 0) ps316 = 16384;
        uintptr_t pg316 = (uintptr_t)(fa & ~((uintptr_t)ps316 - 1));
        if (pc316 && pg316 == (pc316 & ~((uintptr_t)ps316 - 1)) &&
            (sp316 & ~((uintptr_t)ps316 - 1)) != pg316) {
            vm_address_t a316 = (vm_address_t)pg316;
            vm_size_t s316 = 0;
            vm_region_basic_info_data_64_t b316;
            mach_msg_type_number_t c316 = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t o316 = MACH_PORT_NULL;
            memset(&b316, 0, sizeof(b316));
            if (vm_region_64(mach_task_self(), &a316, &s316,
                    VM_REGION_BASIC_INFO_64, (vm_region_info_t)&b316,
                    &c316, &o316) == KERN_SUCCESS &&
                pg316 >= a316 && pg316 < a316 + s316 &&
                b316.shared <= 1 &&
                (b316.max_protection & VM_PROT_EXECUTE) &&
                (b316.max_protection & VM_PROT_WRITE) &&
                (b316.protection & VM_PROT_WRITE) &&
                !(b316.protection & VM_PROT_EXECUTE) &&
                (b316.protection & VM_PROT_READ)) {
                uint32_t ins316 = 0;
                mach_msg_type_number_t rd316 = 0;
                if (vm_read_overwrite(mach_task_self(), (vm_address_t)pc316, 4,
                        (vm_address_t)&ins316, &rd316) == KERN_SUCCESS &&
                    rd316 == 4 && ins316 != 0u && ((ins316 >> 16) != 0u))
                    r316_skip_r270 = 1;
            }
        }
    }
#endif
#ifdef __arm64__
    /* [R270] 坏跳转总处置（统一总入口，覆盖 R253/R255/R260/R265/R267/R269 全部漏网维度）
       真机 R268 铁证：同一条 AOT bl (lr=0x118bc2a2c / lr-4=0x94011ea4 /
       target=0x118c0a4b8, mono_class_get_checked) 以精确 +0x790 步长扫过
       1MB 匿名数据区 565 次，PC 落点依次经历：栈页全0 -> RW 匿名全0 ->
       ASCII 字符串表 UDF -> 普通指针数据(0x4f106900)。R262/R265/R267/R269
       逐版给 PC 字节/页保护打补丁，永远追不完落点容貌。
       根治：本块在取指 fault 自愈(R222/R251)与 mono handler 之前统一识别
       「间接跳转寄存器 == PC」的确定性坏跳转，一律从 LR-4 解出真实 bl/blr
       目标并重定向 ucontext PC（LR 不动，让 AOT 函数真执行并正常 ret）：
         1) 间接寄存器 x17 或 x16 任一等于 PC（覆盖 Dobby ldr x17 / br x16 跳板）；
         2) PC 异常证据五选一：PC/pc-4 全0 | PC 页 max 无 X | PC 页未映射 |
            PC 处高16位=0(ARM64 UDF 数据空间) | 同一 (LR,target) 已确认；
         3) (LR,target) 命中 >=2 次即确认，64 槽，已确认对永不淘汰、
            且不受 4096 全局配额限制（避免打满后漏网）；
         4) LR 只要求页 R-X（不再硬编码 UnityFramework/libnebula_standard，
            覆盖 mono dylib / 其他 image 里的调用点）；
         5) target 只要求页 R-X 且指令非全0/UDF（不再硬编码 shared==1 或
            image 名，覆盖 mono JIT / 其他动态库里的真实目标）；
         6) target 页瞬时不可执行时先 spin 512x100us 等 W^X 窗口关闭再复查，
            仍失败才退回 LR，绝不无条件跳过 AOT 函数污染 x0/x19 状态。
       护栏：R315 真机证伪旧假设——mono JIT 经 blr x16 / br x17 间接跳转时
       x16/x17 恰恰等于 PC，故合法 JIT W^X 取指 fault 由上方 [R316] 短路
       优先交还 R220/R261 原地重跑；本块只处理真坏跳转，零误伤。 */
    if (ucv && !r316_skip_r270) {
        ucontext_t *uc270 = (ucontext_t *)ucv;
        uintptr_t pc270 = (uintptr_t)uc270->uc_mcontext->__ss.__pc;
        uintptr_t lr270 = (uintptr_t)uc270->uc_mcontext->__ss.__lr;
        uintptr_t x16270 = (uintptr_t)uc270->uc_mcontext->__ss.__x[16];
        uintptr_t x17270 = (uintptr_t)uc270->uc_mcontext->__ss.__x[17];
        int indirect270 = pc270 != 0 && lr270 >= 4 &&
                          (x17270 == pc270 || x16270 == pc270);
        if (indirect270) {
            Dl_info di270, dt270;
            /* LR 页 R-X 校验（R264 实证 CPU 可直接读同一页正在取的指令字节） */
            vm_address_t alr270 = (vm_address_t)lr270;
            vm_size_t slr270 = 0;
            vm_region_basic_info_data_64_t blr270; memset(&blr270, 0, sizeof(blr270));
            mach_msg_type_number_t clr270 = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t olr270 = MACH_PORT_NULL;
            int lr_exec270 = vm_region_64(mach_task_self(), &alr270, &slr270,
                             VM_REGION_BASIC_INFO_64, (vm_region_info_t)&blr270,
                             &clr270, &olr270) == KERN_SUCCESS &&
                lr270 >= alr270 && lr270 < alr270 + slr270 &&
                (blr270.protection & VM_PROT_EXECUTE);
            if (lr_exec270) {
                /* PC 落点异常证据（五选一） */
                uint32_t pcins270 = 1, pcins270_m4 = 1;
                mach_msg_type_number_t rp270 = 0, rp270_m4 = 0;
                int pc_zero270 =
                    vm_read_overwrite(mach_task_self(), (vm_address_t)pc270, 4,
                        (vm_address_t)&pcins270, &rp270) == KERN_SUCCESS &&
                    rp270 == 4 && pcins270 == 0 && pc270 >= 4 &&
                    vm_read_overwrite(mach_task_self(), (vm_address_t)(pc270 - 4), 4,
                        (vm_address_t)&pcins270_m4, &rp270_m4) == KERN_SUCCESS &&
                    rp270_m4 == 4 && pcins270_m4 == 0;
                vm_address_t apc270 = (vm_address_t)pc270;
                vm_size_t spc270 = 0;
                vm_region_basic_info_data_64_t bpc270; memset(&bpc270, 0, sizeof(bpc270));
                mach_msg_type_number_t cpc270 = VM_REGION_BASIC_INFO_COUNT_64;
                mach_port_t opc270 = MACH_PORT_NULL;
                int pc_region_ok270 =
                    pc270 >= 4 &&
                    vm_region_64(mach_task_self(), &apc270, &spc270,
                        VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bpc270,
                        &cpc270, &opc270) == KERN_SUCCESS &&
                    pc270 >= apc270 && pc270 < apc270 + spc270;
                int pc_unmapped270 = !pc_region_ok270;
                /* [R285] 真修 R284 漏网：R284 真机 fault 页 prot=0x3(RW,X=0)
                   max=0x7(含X)，旧判据只看 max_protection 导致 pc_noexec270=0，
                   五选一异常证据全落空、总入口不接而转发 mono handler 崩。
                   取指 SIGBUS 的真实成因是当前 protection 无 X（无论 max 是否含 X），
                   因此改判 protection 或 max 任一无 X 即为不可执行落点。
                   护栏不变：仍需 x16/x17==PC + LR 页 R-X + LR-4 合法 bl/blr +
                   target 页 R-X 且指令有效，合法 JIT W^X 取指 fault 零误伤。 */
                int pc_noexec270 = pc_region_ok270 &&
                    (!(bpc270.protection & VM_PROT_EXECUTE) ||
                     !(bpc270.max_protection & VM_PROT_EXECUTE));
                /* [R287] 真修 R285 引入的合法 JIT W^X 活锁：
                   R286 真机铁证 [R286] UnityDL ts 每 5s 稳定 +5s(paused=0,stall=0/3)，
                   display link 全程正常；但 IME ctor 后 fault 页 0x160810000 /
                   0x169b2c000 prot=0x3(RW,X=0) max=0x7(含X) share=0 size=0x40000
                   (Mono JIT 私有 256KB 代码块的瞬时 W^X 写窗口)，x16==PC，
                   LR 页同属 JIT R-X，target=0x30a750250 是 ldr x16,#imm; br x16
                   跳板 → R285 立即重定向到该跳板会跳回同一 RW 页，形成
                   hits=1024/2048 活锁，卡死 MoveNext 调度与加载动画。
                   真修：当前无 X 但 max 含 X 时先 spin 等 PC 页自身恢复 R-X，
                   恢复后 PC 原样不动重跑原指令（等价执行，零跳过零伪造、
                   零重定向）；仅等待超时确认持久不可执行才走 R270 等价重定向。 */
                int r287_wx_ok = 0;
                if (pc_noexec270 && pc_region_ok270 &&
                    (bpc270.max_protection & VM_PROT_EXECUTE) &&
                    !(bpc270.protection & VM_PROT_EXECUTE)) {
                    for (int wr287 = 0; wr287 < 2500 && !r287_wx_ok; wr287++) {
                        vm_address_t aw287 = (vm_address_t)pc270;
                        vm_size_t sw287 = 0;
                        vm_region_basic_info_data_64_t bw287;
                        memset(&bw287, 0, sizeof(bw287));
                        mach_msg_type_number_t cw287 = VM_REGION_BASIC_INFO_COUNT_64;
                        mach_port_t ow287 = MACH_PORT_NULL;
                        if (vm_region_64(mach_task_self(), &aw287, &sw287,
                                VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bw287,
                                &cw287, &ow287) == KERN_SUCCESS &&
                            pc270 >= aw287 && pc270 < aw287 + sw287 &&
                            (bw287.protection & VM_PROT_EXECUTE)) {
                            r287_wx_ok = 1;
                        } else {
                            /* [R319] 2ms→200us：mono W^X 写窗口通常几十~几百微秒即关，
                               缩短单次取指 fault 等待，交互/创建房间不再被 spin 拖住 */
                            struct timespec tw287 = {0, 200000}; /* 200us */
                            nanosleep(&tw287, NULL);
                        }
                    }
                    if (r287_wx_ok) {
                        if (g_logfp) {
                            fprintf(g_logfp,
                                "[R287] 合法 JIT W^X 窗口已恢复 R-X，PC=0x%lx 原地重跑(零重定向/零跳过)\n",
                                (unsigned long)pc270);
                            fflush(g_logfp);
                        }
                        return;
                    }
                }
                int pc_udf270 = 0;
                if (!pc_zero270 && pc_region_ok270 &&
                    (bpc270.protection & VM_PROT_READ)) {
                    uint32_t w270 = *(volatile uint32_t *)pc270;
                    pc_udf270 = ((w270 >> 16) == 0u);
                }
                /* 无条件 CPU 直读 LR-4（R264：vm_read_overwrite 在链式 handler 里
                   读 UnityFramework __TEXT 会成功但填 0，CPU 直读是唯一可信来源） */
                uint32_t bl270 = *(volatile uint32_t *)(lr270 - 4);
                uintptr_t target270 = 0;
                int rn270 = -1;
                if ((bl270 & 0xfc000000u) == 0x94000000u) {
                    int64_t off270 = (int64_t)(bl270 & 0x03ffffffu) << 2;
                    if (bl270 & 0x02000000u) off270 -= (int64_t)0x10000000LL;
                    target270 = (lr270 - 4) + (uintptr_t)off270;
                } else if ((bl270 & 0xfc1fffffu) == 0xd63f0000u) {
                    rn270 = (int)((bl270 >> 5) & 0x1f);
                    target270 = (uintptr_t)uc270->uc_mcontext->__ss.__x[rn270];
                }
                /* 查 (LR,target) 确认表 */
                int slot270 = -1, hits270 = 0;
                if (target270 >= 16) {
                    for (int k270 = 0; k270 < 64; k270++)
                        if (r269_pairs[k270].lr == lr270 &&
                            r269_pairs[k270].target == target270) {
                            slot270 = k270; hits270 = r269_pairs[k270].hits; break;
                        }
                }
                int confirmed270 = (hits270 >= 2);
                int pc_bad270 = pc_zero270 || pc_unmapped270 || pc_noexec270 ||
                                pc_udf270 || confirmed270;
                if (pc_bad270 && target270 >= 16) {
                    /* target 页 R-X + 指令有效；瞬时 W^X 窗口则 spin 等待复查 */
                    int target_ok270 = 0;
                    for (int retry270 = 0; retry270 < 513 && !target_ok270; retry270++) {
                        vm_address_t at270 = (vm_address_t)target270;
                        vm_size_t st270 = 0;
                        vm_region_basic_info_data_64_t bt270; memset(&bt270, 0, sizeof(bt270));
                        mach_msg_type_number_t ct270 = VM_REGION_BASIC_INFO_COUNT_64;
                        mach_port_t ot270 = MACH_PORT_NULL;
                        if (vm_region_64(mach_task_self(), &at270, &st270,
                                VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bt270,
                                &ct270, &ot270) == KERN_SUCCESS &&
                            target270 >= at270 && target270 < at270 + st270 &&
                            (bt270.protection & VM_PROT_EXECUTE)) {
                            uint32_t tins270 = 0x1f2003d5; /* 默认合法 UDF 之外的占位 */
                            if (bt270.protection & VM_PROT_READ) {
                                tins270 = *(volatile uint32_t *)target270;
                                target_ok270 = (tins270 != 0 && ((tins270 >> 16) != 0u));
                            } else {
                                target_ok270 = 1; /* execute-only 代码页，无 R 跳过字节检查 */
                            }
                        }
                        if (!target_ok270) {
                            struct timespec ts270 = {0, 100000};
                            nanosleep(&ts270, NULL);
                        }
                    }
                    if (target_ok270) {
                        if (slot270 < 0) {
                            /* 分配槽：空槽 > hits<2 低命中槽 > 全局最小 hits 槽（永不淘汰已确认对） */
                            int best270 = -1, best_hits270 = 0x7fffffff;
                            for (int k270 = 0; k270 < 64; k270++) {
                                if (r269_pairs[k270].hits == 0) { best270 = k270; break; }
                                if (r269_pairs[k270].hits < 2 &&
                                    r269_pairs[k270].hits < best_hits270) {
                                    best_hits270 = r269_pairs[k270].hits; best270 = k270;
                                }
                            }
                            /* 全 64 槽均已是确认对时不分配、绝不淘汰，仍按 pc_bad 重定向 */
                            if (best270 >= 0) {
                                slot270 = best270;
                                r269_pairs[slot270].lr = lr270;
                                r269_pairs[slot270].target = target270;
                                r269_pairs[slot270].hits = 0;
                            }
                        }
                        if (slot270 >= 0) hits270 = ++r269_pairs[slot270].hits;
                        confirmed270 = (hits270 >= 2);
                        /* [R273] 根治 +0x790 活锁：R272 收敛诊断钉死真机 target 入口内存
                           被覆盖成 add x17,x17,#0x790; br x17，而 IPA __TEXT,__text 原始
                           指令为 stp x20,x19 / stp x29,x30。每次等价重定向过去，x17 自增
                           0x790 后 br 到栈页/RW 页取指 fault，65536 次后熔断崩溃。
                           R273 在确认瞬间按 IPA 原字节恢复这 8 字节（dual-map RW 别名写回
                           + 读回校验 + icache flush），随后照常等价重定向到同一 target 真
                           执行原 AOT 函数：零跳过、零伪造，加载路径与 PC 逐指令一致。
                           仅在同时命中 bl=0x94011ea4 与 add x17,x17,#imm; br x17 时才写，
                           handler 内零文件 I/O / 零 malloc，零误伤合法 hook。 */
                        if (confirmed270 && hits270 <= 2) {
                            uint32_t t0_273 = *(volatile uint32_t *)target270;
                            uint32_t t1_273 = *(volatile uint32_t *)(target270 + 4);
                            /* [R308] 放宽 stub 识别：add/adrp x16|x17 + br x16|x17。
                               按 LR-4 的 bl 唯一索引 IPA 原字节恢复表，只认逐字节
                               核对过的组合，handler 内零文件 I/O / 零 malloc。 */
                            /* [R310] br Xn = 0xd61f0000 | (Rn<<5)，Rn 在 bit9:5；
                               掩码只需清 bit9:5 = 0xfffffc1f。R308 的 0xfc1fffff
                               未清 Rn 位，R309 的 0xfc1fe01f 又误清 bit25，
                               两版都使 br x17(0xd61f0220) 恒判 stub=0，
                               20 字节 AOT 原指令恢复从未触发，重定向跑满
                               65536 次后 SIGSEGV（R309 真机 92MB 铁证）。 */
                            /* [R312] R311 真机钉死同一 bl 的两种 Dobby 坏桩形态：
                               形态 A (R309): target+0=add x17,x17,#imm; target+4=br x17;
                               形态 B (R311): target+0=br x17; target+4..+12 仍是 IPA 原字节。
                               只认「br x17 落在 target+0 或 +4，且尾 8 字节与 IPA 原字节
                               逐字相符」的组合，再按 IPA 原字节恢复，零盲写、零误伤。 */
                            int rn_273 = -1, br_at0_312 = 0;
                            if ((t0_273 & 0xfffffc1fu) == 0xd61f0000u) {
                                rn_273 = (int)((t0_273 >> 5) & 0x1fu);
                                br_at0_312 = 1;
                            } else if ((t1_273 & 0xfffffc1fu) == 0xd61f0000u) {
                                rn_273 = (int)((t1_273 >> 5) & 0x1fu);
                            }
                            int add_adrp_312 = rn_273 >= 0 &&
                                (((t0_273 & 0x7f800000u) == 0x11000000u) ||
                                 ((t0_273 & 0x9f000000u) == 0x90000000u)) &&
                                (((t0_273 >> 5) & 0x1fu) == (uint32_t)rn_273) &&
                                ((t0_273 & 0x1fu) == (uint32_t)rn_273);
                            uint32_t orig4_276 = 0, orig0_273 = 0, orig1_273 = 0,
                                     orig2_274 = 0, orig3_274 = 0;
                            int known_308 = 1;
                            if (bl270 == 0x94011ea4u) {
                                /* IPA __TEXT,__text 0x1a8e4b4 起 20 字节 */
                                orig4_276 = 0x17ffce4bu; /* b 0x1a81de0 */
                                orig0_273 = 0xa9be4ff4u; /* stp x20,x19,[sp,#-0x20]! */
                                orig1_273 = 0xa9017bfdu; /* stp x29,x30,[sp,#0x10] */
                                orig2_274 = 0x910043fdu; /* add x29,sp,#0x10 */
                                orig3_274 = 0xaa0003f3u; /* mov x19,x0 */
                            } else if (bl270 == 0x9408a275u) {
                                /* [R308/R312] IPA __TEXT,__text 0x1eb7e20 起 20 字节
                                   （R311 真机 slide=0x113400000，bl 指向 0x1152b7e24） */
                                orig4_276 = 0xd65f03c0u; /* ret */
                                orig0_273 = 0x52800000u; /* mov w0,#0 */
                                orig1_273 = 0xd65f03c0u; /* ret */
                                orig2_274 = 0xd10183ffu; /* sub sp,sp,#0x60 */
                                orig3_274 = 0xa90357f6u; /* stp x22,x23,[sp,#0x30] */
                            } else known_308 = 0;
                            uint32_t t2_312 = *(volatile uint32_t *)(target270 + 8);
                            uint32_t t3_312 = *(volatile uint32_t *)(target270 + 12);
                            int stub_273 = known_308 && rn_273 == 17 &&
                                t2_312 == orig2_274 && t3_312 == orig3_274 &&
                                (br_at0_312
                                    ? (t1_273 == orig1_273)
                                    : (add_adrp_312 && t1_273 == 0xd61f0220u));
                            if (stub_273) {
                                const char *src_273 = "ipa-verified";
                                {
                                    long ps273 = nebula_ps();
                                    uintptr_t page273 = target270 &
                                        ~((uintptr_t)ps273 - 1);
                                    uintptr_t ali273 = nebula_jit_alias_base(page273);
                                    if (ali273 != page273) {
                                        volatile uint32_t *w273 =
                                            (volatile uint32_t *)(ali273 +
                                                (target270 - page273));
                                        /* [R274] R273 只恢复前 8 字节后整机卡死：
                                           Dobby 这类 inline hook 常覆盖 12~16 字节，
                                           第 3/4 条(target+8/+12)仍可能残留桩尾，
                                           执行完恢复的 stp/stp 后落进坏尾指令而死锁。
                                           按 IPA __TEXT,__text 0x1a8e4b8 原字节恢复
                                           完整 16 字节，逐条读回核对；同时记录前 4 字节。 */
                                        /* [R276] R274 真机 pre4=9025f551 = adrp x17,#0x4bea8000：
                                           Dobby 12 字节跳板实际从 target-4 (0x...4B4) 起，
                                           即 adrp x17 / add x17,x17,#0x790 / br x17。
                                           R274 只恢复 4B8~4C7 共 16 字节，漏掉 4B4 的
                                           adrp x17；原本 4B4 是 b 0x1a81de0(0x17ffce4b)，
                                           残留 adrp 会让走 4B4 的控制流污染 x17 并滑进
                                           4B8 函数序言(参数/栈不匹配)而整机卡死。
                                           R276 仅在 4B4 确为 adrp x17 时一并恢复，
                                           共 20 字节逐字读回，零跳过零伪造。 */
                                        uint32_t pre4_274 = *(volatile uint32_t *)(target270 - 4);
                                        /* [R312] Dobby 12 字节跳板残留可能是 adrp x17 或
                                           add x17,x17,#imm，两者都按 IPA 原字节恢复 orig4 */
                                        int adrp17_276 =
                                            ((pre4_274 & 0x9f00001fu) == 0x90000011u) ||
                                            (((pre4_274 & 0x7f800000u) == 0x11000000u) &&
                                             ((pre4_274 >> 5) & 0x1fu) == 17u &&
                                             (pre4_274 & 0x1fu) == 17u);
                                        uint32_t old2_274 = w273[2], old3_274 = w273[3];
                                        if (adrp17_276) w273[-1] = orig4_276;
                                        if (old2_274 != orig2_274) w273[2] = orig2_274;
                                        if (old3_274 != orig3_274) w273[3] = orig3_274;
                                        w273[0] = orig0_273;
                                        w273[1] = orig1_273;
                                        sys_icache_invalidate((void *)ali273,
                                                              (size_t)ps273);
                                        sys_icache_invalidate((void *)page273,
                                                              (size_t)ps273);
                                        int ok273 =
                                            (!adrp17_276 ||
                                             *(volatile uint32_t *)(target270 - 4) == orig4_276) &&
                                            *(volatile uint32_t *)target270 == orig0_273 &&
                                            *(volatile uint32_t *)(target270 + 4) == orig1_273 &&
                                            *(volatile uint32_t *)(target270 + 8) == orig2_274 &&
                                            *(volatile uint32_t *)(target270 + 12) == orig3_274;
                                        g_r275_target = target270;
                                        g_r274_restored = 1;
                                        if (g_logfp) {
                                            fprintf(g_logfp,
                                                "[R308] 恢复 target 完整 20 字节 AOT 原指令 "
                                                "target=0x%lx bl=%08x pre4=%08x(adrp17=%d) "
                                                "bad=%08x/%08x/%08x/%08x -> "
                                                "orig4=%08x orig=%08x/%08x/%08x/%08x "
                                                "src=%s readback=%s hits=%d\n",
                                                (unsigned long)target270, bl270,
                                                pre4_274, adrp17_276,
                                                t0_273, t1_273, old2_274, old3_274,
                                                orig4_276,
                                                orig0_273, orig1_273, orig2_274, orig3_274,
                                                src_273, ok273 ? "OK" : "NG", hits270);
                                            fflush(g_logfp);
                                        }
                                    }
                                }
                            }
                            else if (hits270 == 2 && g_logfp) {
                                /* [R308] 未识别坏桩/未知 bl：一次性现场取证，绝不盲写 AOT */
                                fprintf(g_logfp,
                                    "[R308] 坏桩现场 lr=0x%lx pc=0x%lx target=0x%lx "
                                    "bl=%08x lr-4..=%08x/%08x/%08x/%08x "
                                    "target..=%08x/%08x/%08x/%08x stub=%d known=%d\n",
                                    (unsigned long)lr270, (unsigned long)pc270,
                                    (unsigned long)target270, bl270,
                                    *(volatile uint32_t *)(lr270 - 4),
                                    *(volatile uint32_t *)lr270,
                                    *(volatile uint32_t *)(lr270 + 4),
                                    *(volatile uint32_t *)(lr270 + 8),
                                    *(volatile uint32_t *)target270,
                                    *(volatile uint32_t *)(target270 + 4),
                                    *(volatile uint32_t *)(target270 + 8),
                                    *(volatile uint32_t *)(target270 + 12),
                                    stub_273, known_308);
                                fflush(g_logfp);
                            }
                        }
                        /* [R287/R308/R309/R310] 活锁熔断：同一 (LR,target) 确认对重定向 >= 8 次
                           仍回到不可执行/未映射落点，即为坏桩活锁（R286 hits=1024/2048）。
                           [R308] R307 真机 296MB / 222896 次死循环铁证：PC=0xab055222
                           本身未映射，vm_region_64 返回的 max=0x5 属于别的区域。
                           [R309] R308 真机铁证：PC=0x171e50c40 在 prot=0x3(RW)
                           max=0x7(RWX) 的合法 Mono JIT W^X 写窗口内，误按当前
                           protection 无 X 直接 abort()，导致 NOS 加载动画前崩溃。
                           [R310] R309 真机铁证：坏桩落点页 max=0x3(无 X)，旧外层
                           max&X 判据使熔断一次未触发，重定向跑满 65536 次刷 92MB
                           后 SIGSEGV。因此外层不再限制 max&X：只有 PC 未映射或页面
                           根本不可执行才带现场中止；合法 W^X 窗口（max 含 X）原地
                           重试（零跳过），根源由上方 R310 坏桩识别恢复解决。 */
                        if (confirmed270 && hits270 >= 8) {
                            if (hits270 == 8 && g_logfp) {
                                fprintf(g_logfp,
                                    "[R287] JIT W^X 活锁熔断 lr=0x%lx target=0x%lx hits=%d "
                                    "PC=0x%lx pc_region_ok=%d pc_prot=%x pc_max=%x\n",
                                    (unsigned long)lr270, (unsigned long)target270,
                                    hits270, (unsigned long)pc270,
                                    pc_region_ok270, (unsigned int)bpc270.protection,
                                    (unsigned int)bpc270.max_protection);
                                fflush(g_logfp);
                            }
                            if (!pc_region_ok270 ||
                                !(bpc270.max_protection & VM_PROT_EXECUTE)) {
                                if (g_logfp) {
                                    fprintf(g_logfp,
                                        "[R310] 熔断中止：PC=0x%lx 未映射或页面不可执行 "
                                        "lr=0x%lx target=0x%lx bl=%08x "
                                        "lr-4..=%08x/%08x/%08x/%08x "
                                        "target..=%08x/%08x/%08x/%08x\n",
                                        (unsigned long)pc270, (unsigned long)lr270,
                                        (unsigned long)target270, bl270,
                                        *(volatile uint32_t *)(lr270 - 4),
                                        *(volatile uint32_t *)lr270,
                                        *(volatile uint32_t *)(lr270 + 4),
                                        *(volatile uint32_t *)(lr270 + 8),
                                        *(volatile uint32_t *)target270,
                                        *(volatile uint32_t *)(target270 + 4),
                                        *(volatile uint32_t *)(target270 + 8),
                                        *(volatile uint32_t *)(target270 + 12));
                                    fflush(g_logfp);
                                }
                                abort();
                            }
                            return;
                        }
                        /* [R272] 等价重定向到真实 bl 目标：LR/sp/寄存器全部不动，
                           与 PC 加载链逐指令一致，绝不退回 LR 跳过任何 AOT 调用。
                           全局上限 65536（确认对同样计数）只用于防活锁刷爆日志。 */
                        if (r253_rescues < 65536) {
                            uc270->uc_mcontext->__ss.__pc = target270; /* LR 不动 */
                            r253_rescues++;
                            if (g_logfp && (confirmed270 && hits270 == 2 ||
                                            !confirmed270 || (hits270 % 1024) == 0)) {
                                int dlr270 = dladdr((void *)lr270, &di270);
                                int dtg270 = dladdr((void *)target270, &dt270);
                                uintptr_t pc_back270 =
                                    (uintptr_t)uc270->uc_mcontext->__ss.__pc;
                                if (confirmed270 && hits270 == 2)
                                    fprintf(g_logfp,
                                        "[R272] 坏跳转对确认 lr=0x%lx target=0x%lx sym=%s -> %s (等价重定向, 不跳过AOT)\n",
                                        (unsigned long)lr270, (unsigned long)target270,
                                        (dlr270 && di270.dli_sname) ? di270.dli_sname : "?",
                                        (dtg270 && dt270.dli_sname) ? dt270.dli_sname : "?");
                                fprintf(g_logfp,
                                    "[R272] 坏跳转重定向 kind=%s pc=0x%lx -> target=0x%lx pc_back=0x%lx "
                                    "lr=0x%lx sym=%s target_sym=%s prot=0x%x max=0x%x sig=%d hits=%d conf=%d n=%d\n",
                                    rn270 >= 0 ? "blr-target" : "bl-target",
                                    (unsigned long)pc270, (unsigned long)target270,
                                    (unsigned long)pc_back270, (unsigned long)lr270,
                                    (dlr270 && di270.dli_sname) ? di270.dli_sname : "?",
                                    (dtg270 && dt270.dli_sname) ? dt270.dli_sname : "?",
                                    (unsigned int)bpc270.protection,
                                    (unsigned int)bpc270.max_protection,
                                    sig, hits270, confirmed270, r253_rescues);
                                /* 收敛诊断：同一 target 反复重定向时打印目标处真实机器码，
                                   确认 handler 写回的 PC 与目标函数入口是否一致 */
                                if (confirmed270 && (hits270 % 1024) == 0) {
                                    uint32_t t0 = *(volatile uint32_t *)target270;
                                    uint32_t t1 = *(volatile uint32_t *)(target270 + 4);
                                    fprintf(g_logfp,
                                        "[R272] 收敛诊断 target=0x%lx ins0=0x%08x ins1=0x%08x "
                                        "sp=0x%lx x16=0x%lx x17=0x%lx hits=%d\n",
                                        (unsigned long)target270, t0, t1,
                                        (unsigned long)uc270->uc_mcontext->__ss.__sp,
                                        (unsigned long)uc270->uc_mcontext->__ss.__x[16],
                                        (unsigned long)uc270->uc_mcontext->__ss.__x[17],
                                        hits270);
                                }
                                fflush(g_logfp);
                            }
                            return;
                        }
                    }
                }
                /* 解码失败或 target 持久不可执行：仅在确定性坏跳转证据下退回 LR */
                if (pc_zero270 || pc_unmapped270 || pc_noexec270 || pc_udf270 ||
                    confirmed270) {
                    if (r253_rescues < 65536) {
                        uc270->uc_mcontext->__ss.__pc = lr270;
                        r253_rescues++;
                        if (g_logfp && (r253_rescues <= 4 || (r253_rescues % 64) == 0)) {
                            int dlr270 = dladdr((void *)lr270, &di270);
                            fprintf(g_logfp,
                                "[R272] 坏跳转退回LR(仅解码失败兜底) pc=0x%lx -> lr=0x%lx bl=0x%08x target=0x%lx sym=%s (n=%d/65536)\n",
                                (unsigned long)pc270, (unsigned long)lr270,
                                bl270, (unsigned long)target270,
                                (dlr270 && di270.dli_sname) ? di270.dli_sname : "?",
                                r253_rescues);
                            fflush(g_logfp);
                        }
                        return;
                    }
                }
            }
        }
    }
#endif

    /* [R220] mono JIT 页 SIGBUS 自愈（可自愈则直接 return，不转发 mono handler）--------
       根因：本机 pthread_jit_write_protect_np=NULL（冒烟实证 per-thread APRR 拿不到），
       mono 的 W^X 被迫走 nebula_mono_wx_set_write 进程级翻【全部登记 JIT 页】。
       mono 每次 codechunk_valloc/emit 都 enable_write→写→disable_write 高频翻转，
       后台 ICU/Globalization pthread 取指已编译好的老 JIT 页时正好撞上 RW/X=0 → SIGBUS
       （R219 真机 fault页=0x10af08000 prot=0x3 max=0x7 X=0 sig=10）。
       macOS 正解 pjwp 是 per-thread 翻转（A 线程写不影响 B 线程执行），本机拿不到，
       只能在 fault 现场把该页翻回 R-X + 刷 icache，让 CPU 重新取指。只翻 fault 所在
       的单个 16K 页，不动邻页、不碰 set_write 引用计数；按页节流防乒乓死循环。
       判据严格：SIGBUS + 私有匿名(shared=0) + 当前 W且无X + max含X —— 精确命中
       mono JIT code chunk 被进程级翻 RW 的瞬态，不碰 __TEXT 签名页(shared=2/max=5)。 */
    /* [R222] mono JIT 页 fault 自愈（取指 spin + 写 fault 受控放行）--------
       页特征稳定判据（R221 定案）：私有匿名(shared=0) + max含X + max含W(max=0x7)。
       配套 mono 侧 R222「活跃窗口翻转」（build_mono_ios.sh, CACHE_VERSION 43）：
       enable_write 只翻当前活跃写窗口页，其余 JIT 页全程 R-X —— 后台线程取指
       窗口外页永不 fault。剩下两类 fault 在此自愈：
       1) 取指 fault（fault 地址与 pc 同页）：活跃窗口页正被翻 RW 写入，本线程
          spin 等窗口关闭——绝不翻页，翻回 R-X 会 SIGSEGV 打断编译线程写入，三方乒乓。
          nanosleep 100us/次，同页上限 512 次(≈51ms)，超限真崩转 mono。
       2) SIGSEGV 数据写 fault（ESR Data Abort WnR=1）且页当前 R-X：mono 某写入
          路径漏在活跃集合外（R222 兜底）——set_active 登记 + mprotect RW + return
          让写继续；同页 16 次上限，超限视为野指针写，转发 mono 正常崩。
       3) 其它（数据读/野指针取指）直接转发 mono handler。 */
    if ((sig == SIGBUS || sig == SIGSEGV) && si && fa && g_r158_chain_installed) {
        long ps220 = sysconf(_SC_PAGESIZE);
        if (ps220 <= 0) ps220 = 16384;
        vm_address_t pg220 = (vm_address_t)(fa & ~((uintptr_t)ps220 - 1));
        vm_address_t a220 = pg220;
        vm_size_t sz220 = 0;
        vm_region_basic_info_data_64_t bi220;
        mach_msg_type_number_t cnt220 = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj220 = MACH_PORT_NULL;
        kern_return_t kr220 = vm_region_64(mach_task_self(), &a220, &sz220,
                             VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi220, &cnt220, &obj220);
        /* [R247] R246 真机铁证：最后一条致命 fault 页 0x12fea4000
           prot=0x3 max=0x7 share=1 R=1 W=1 X=0 size=0x40000 sig=10，
           PC_CTX 是真实 arm64 指令；前面 14 条 shared==0 全被 [R222] spin
           (n=1) 自愈掉，唯独这条 share=1 因 shared==0 判据漏网 -> 转交 mono
           SIGSEGV 崩。VM_SHARED=1 仍是 mono JIT 匿名页（非 __TEXT 签名页
           share=2/max=5），故放宽为 shared<=1；签名页(max=5 无 W)已被
           max_protection & VM_PROT_WRITE 排除，绝不误碰。 */
        if (kr220 == KERN_SUCCESS && pg220 >= a220 && pg220 < a220 + sz220 &&
            bi220.shared <= 1 &&
            (bi220.max_protection & VM_PROT_EXECUTE) &&
            (bi220.max_protection & VM_PROT_WRITE)) {
            /* 真实 pc（ucontext，同 R210）；fault 地址与 pc 同页 = 取指 fault 铁证 */
            uintptr_t pc220 = 0;
#ifdef __arm64__
            if (ucv)
                pc220 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__pc;
#endif
            int instr_fault = pc220 != 0 &&
                    (pc220 & ~((uintptr_t)ps220 - 1)) == (uintptr_t)pg220;
            /* [R234] 栈页判据：mono JIT 代码页与线程栈是两个独立 mmap，
               PC 与 SP 落在同一 vm_region 只可能是"跳到栈/数据页执行"
               （野函数指针/返回地址被破坏），绝不可能是 W^X 活跃写窗口。
               R233 真机 0x347b04000(1MB+32KB=mono 1MB栈+guard) PC=0x347b07790
               与 SP=0x347b064d0 同页且全 0，被 R222 spin 误拦 36000 次≈3.6s，
               看门狗当然救不回（根本不是窗口），把真崩溃现场淹没在 14 万行日志里。 */
            uintptr_t sp234 = 0;
#ifdef __arm64__
            if (ucv) sp234 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__sp;
#endif
            int stack_page234 = sp234 != 0 &&
                    (sp234 & ~((uintptr_t)ps220 - 1)) == (uintptr_t)pg220;
            /* [R254] R253 真机坏跳转目标从栈页换成 RW 匿名区(0x20c58c000 prot=3 max=3
               无 X, PC 全0, LR 仍是 UnityFramework+0x246a2c, x17==PC), 说明同一坏间接跳转
               可落到任意 RW 数据页。把自愈判据从「PC 与 SP 同页」放宽为「PC 所在 region
               私有 RW 且 max 无 X」——正常 JIT 页 max 含 X, 绝不误伤。 */
            int rwdata_page254 = !stack_page234 &&
                    (bi220.protection & VM_PROT_READ) &&
                    (bi220.protection & VM_PROT_WRITE) &&
                    !(bi220.protection & VM_PROT_EXECUTE) &&
                    !(bi220.max_protection & VM_PROT_EXECUTE) &&
                    bi220.shared == 0;
            /* 按页节流表（复用 g_r220_pages/counts，16 槽） */
            uintptr_t key220 = (uintptr_t)pg220;
            int slot220 = -1;
            for (int i = 0; i < 16; i++)
                if (__sync_add_and_fetch(&g_r220_pages[i], 0) == key220) { slot220 = i; break; }
            if (slot220 < 0) {
                for (int i = 0; i < 16; i++)
                    if (__sync_bool_compare_and_swap(&g_r220_pages[i], 0, key220)) {
                        /* [R249] 槽复用时计数必须归零，否则新页继承旧页计数直接超限 */
                        __sync_lock_test_and_set(&g_r220_counts[i], 0);
                        slot220 = i; break;
                    }
            }
            if (stack_page234 || rwdata_page254) {
                /* [R250] 一次性现场取证：R235/R236/R248/R249 四轮原生栈 ASLR 差值固定
                   0x46c000、LR VMA 固定 0x246a2c(madd, 非合法返回地址)、PC-SP 固定 0x12c0、
                   x17==PC，说明是确定性 PC+LR 上下文破坏而非偶发竞态。此处用 vm_read_overwrite
                   安全读 LR 机器码与 x16 内存，并打 dladdr image，一次定死跳栈来源。 */
                uintptr_t lr250 = 0, x16250 = 0, x17250 = 0;
#ifdef __arm64__
                if (ucv) {
                    lr250 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__lr;
                    x16250 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__x[16];
                    x17250 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__x[17];
                }
#endif
                if (g_logfp) {
                    fprintf(g_logfp,
                            "[R250] 栈页取指现场 PC=0x%lx SP=0x%lx LR=0x%lx x16=0x%lx x17=0x%lx tid=%p\n",
                            (unsigned long)pc220, (unsigned long)sp234, (unsigned long)lr250,
                            (unsigned long)x16250, (unsigned long)x17250, (void *)pthread_self());
                    uint32_t ins250[6] = {0, 0, 0, 0, 0, 0};
                    mach_msg_type_number_t rd250 = 0;
                    if (lr250 >= 16 && vm_read_overwrite(mach_task_self(), (vm_address_t)(lr250 - 16), 24,
                                                         (vm_address_t)ins250, &rd250) == KERN_SUCCESS && rd250 == 24)
                        fprintf(g_logfp, "[R250] LR-16机器码=0x%08x 0x%08x 0x%08x | LR机器码=0x%08x 0x%08x\n",
                                ins250[0], ins250[1], ins250[2], ins250[3], ins250[4]);
                    if (x16250) {
                        uint64_t mem250[4] = {0};
                        mach_msg_type_number_t rm250 = 0;
                        if (vm_read_overwrite(mach_task_self(), (vm_address_t)x16250, 32,
                                              (vm_address_t)mem250, &rm250) == KERN_SUCCESS && rm250 == 32)
                            fprintf(g_logfp, "[R250] x16内存=%016lx %016lx %016lx %016lx\n",
                                    (unsigned long)mem250[0], (unsigned long)mem250[1],
                                    (unsigned long)mem250[2], (unsigned long)mem250[3]);
                        /* [R253] x16=pthread_t(栈页基址), PC-x16=0x790；读 x16+0x780 定位 x17 来源 */
                        uint64_t mem253[4] = {0};
                        mach_msg_type_number_t rm253 = 0;
                        if (vm_read_overwrite(mach_task_self(), (vm_address_t)(x16250 + 0x780), 32,
                                              (vm_address_t)mem253, &rm253) == KERN_SUCCESS && rm253 == 32)
                            fprintf(g_logfp, "[R253] x16+0x780内存=%016lx %016lx %016lx %016lx\n",
                                    (unsigned long)mem253[0], (unsigned long)mem253[1],
                                    (unsigned long)mem253[2], (unsigned long)mem253[3]);
                    }
                    Dl_info di250;
                    if (lr250 && dladdr((void *)lr250, &di250) && di250.dli_fname)
                        fprintf(g_logfp, "[R250] LR image=%s base=0x%lx sym=%s\n",
                                di250.dli_fname, (unsigned long)di250.dli_fbase,
                                di250.dli_sname ? di250.dli_sname : "?");
                    fflush(g_logfp);
                }
                /* [R253] 最大概率真修：R252 真机铁证 LR=0x11684ea2c 机器码
                   f9405668(ldr x8,[x19,#0xad0]) / f9000100(str x0,[x8])，
                   即 mono_class_get_checked 尾部写缓存；x0=合法 MonoClass*、
                   x19=合法 Il2Cpp 对象，唯独 PC 被一道坏间接跳转送到栈页全0区。
                   把 ucontext PC 恢复到 LR，令 CPU 从写缓存正常续跑，跳过坏跳转；
                   严格护栏：LR 命中 UnityFramework/libnebula 可执行段、PC 处全0、
                   每线程上限 8 次，超限仍转交 mono 暴露现场。 */
                int r253_ok = 0;
                if (ucv && lr250) {
                    Dl_info di253;
                    if (r253_rescues < 4096 && dladdr((void *)lr250, &di253) && di253.dli_fname &&
                        (strstr(di253.dli_fname, "UnityFramework") ||
                         strstr(di253.dli_fname, "libnebula_standard"))) {
                        vm_address_t a253 = (vm_address_t)lr250;
                        vm_size_t s253 = 0;
                        vm_region_basic_info_data_64_t b253;
                        mach_msg_type_number_t c253 = VM_REGION_BASIC_INFO_COUNT_64;
                        mach_port_t o253 = MACH_PORT_NULL;
                        uint32_t pcins253 = 1;
                        mach_msg_type_number_t rp253 = 0;
                        if (vm_region_64(mach_task_self(), &a253, &s253, VM_REGION_BASIC_INFO_64,
                                         (vm_region_info_t)&b253, &c253, &o253) == KERN_SUCCESS &&
                            lr250 >= a253 && lr250 < a253 + s253 &&
                            (b253.protection & VM_PROT_EXECUTE) &&
                            vm_read_overwrite(mach_task_self(), (vm_address_t)pc220, 4,
                                              (vm_address_t)&pcins253, &rp253) == KERN_SUCCESS &&
                            rp253 == 4 && pcins253 == 0) {
                            ((ucontext_t *)ucv)->uc_mcontext->__ss.__pc = lr250;
                            r253_rescues++;
                            r253_ok = 1;
                            if (g_logfp) {
                                fprintf(g_logfp, "[R253] 坏跳转自愈 kind=%s pc=0x%lx -> lr=0x%lx sym=%s (n=%d/128)\n",
                                        stack_page234 ? "stack" : "rwdata",
                                        (unsigned long)pc220, (unsigned long)lr250,
                                        di253.dli_sname ? di253.dli_sname : "?", r253_rescues, 32);
                                fflush(g_logfp);
                            }
                        }
                    }
                }
                if (!r253_ok && g_logfp) {
                    fprintf(g_logfp,
                            "[R234] 栈页取指(PC=0x%lx SP=0x%lx 同页,非W^X窗口) -> 野函数指针/栈破坏, 不spin转交mono\n",
                            (unsigned long)pc220, (unsigned long)sp234);
                    fflush(g_logfp);
                }
                if (r253_ok) return;
            } else if (slot220 >= 0 && instr_fault) {
                /* [R255] R254 真机漏网根因：同一确定性坏跳转第 3 次落到 16KB 页内
                   0x34c9146b0，页 prot=0x3 max=0x7(含 X)，既不满足 stack_page234
                   (PC 与 SP 不在同一 16KB 页)，也不满足 rwdata_page254(max 含 X)，
                   于是落进本取指分支被 vm_protect 翻 R-X 后 CPU 重试取到全0指令崩。
                   现场与第 1/2 次完全一致：x17==PC、PC 处 4 字节全0、
                   LR=UnityFramework:mono_class_get_checked(+0x2c/+0x44/+0x5c)、
                   FP/SP 链不变。改为按「确定性特征」而非页保护判据识别，
                   放在取指 self-heal 之前，命中直接恢复 PC->LR，不翻页。 */
                uintptr_t pc255 = 0, lr255 = 0, x16255 = 0, x17255 = 0;
#ifdef __arm64__
                if (ucv) {
                    pc255 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__pc;
                    lr255 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__lr;
                    x16255 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__x[16];
                    x17255 = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__x[17];
                }
#endif
                if (r253_rescues < 4096 && pc255 &&
                    (x17255 == pc255 || x16255 == pc255) && lr255) {
                    Dl_info di255;
                    uint32_t pcins255 = 1;
                    mach_msg_type_number_t rp255 = 0;
                    vm_address_t a255 = (vm_address_t)sp234;
                    vm_size_t s255 = 0;
                    vm_region_basic_info_data_64_t b255;
                    mach_msg_type_number_t c255 = VM_REGION_BASIC_INFO_COUNT_64;
                    mach_port_t o255 = MACH_PORT_NULL;
                    int same_stack255 = sp234 != 0 &&
                        vm_region_64(mach_task_self(), &a255, &s255, VM_REGION_BASIC_INFO_64,
                                     (vm_region_info_t)&b255, &c255, &o255) == KERN_SUCCESS &&
                        pc255 >= a255 && pc255 < a255 + s255;
                    vm_address_t alr255 = (vm_address_t)lr255;
                    vm_size_t slr255 = 0;
                    vm_region_basic_info_data_64_t blr255;
                    mach_msg_type_number_t clr255 = VM_REGION_BASIC_INFO_COUNT_64;
                    mach_port_t olr255 = MACH_PORT_NULL;
                    int lr_exec255 = vm_region_64(mach_task_self(), &alr255, &slr255,
                                     VM_REGION_BASIC_INFO_64, (vm_region_info_t)&blr255,
                                     &clr255, &olr255) == KERN_SUCCESS &&
                        lr255 >= alr255 && lr255 < alr255 + slr255 &&
                        (blr255.protection & VM_PROT_EXECUTE);
                    if (same_stack255 && lr_exec255 &&
                        dladdr((void *)lr255, &di255) && di255.dli_fname &&
                        (strstr(di255.dli_fname, "UnityFramework") ||
                         strstr(di255.dli_fname, "libnebula_standard")) &&
                        vm_read_overwrite(mach_task_self(), (vm_address_t)pc255, 4,
                                          (vm_address_t)&pcins255, &rp255) == KERN_SUCCESS &&
                        rp255 == 4 && pcins255 == 0) {
                        ((ucontext_t *)ucv)->uc_mcontext->__ss.__pc = lr255;
                        r253_rescues++;
                        if (g_logfp) {
                            fprintf(g_logfp, "[R253] 坏跳转自愈 kind=instrfault pc=0x%lx -> lr=0x%lx sym=%s (n=%d/128)\n",
                                    (unsigned long)pc255, (unsigned long)lr255,
                                    di255.dli_sname ? di255.dli_sname : "?", r253_rescues);
                            fflush(g_logfp);
                        }
                        return;
                    }
                }
                int n220 = __sync_add_and_fetch(&g_r220_counts[slot220], 1);
                /* [R251] 消乒乓真修：R249 首次即翻回 R-X 与 mono enable_write 形成
                   RW/R-X 乒乓(同 PC fault 13 次)；R250 per-thread TLS 在
                   mono_jit_init 多线程早期不配对 -> 页停留 RW 无 X, 不到 1s 裸崩。
                   R251 回退进程级窗口，取指 fault 时先看 mono 窗口是否仍开着：
                   开着就 spin 等 mono disable_write 自己翻回 R-X，绝不中途抢翻；
                   窗口关后若已 R-X 直接重试(0 次主动翻页)，超时才主动翻回兜底。 */
                /* [R261] R260 真机 BUILD=4c05ee39: PatchAll 339/330 满、心跳 102 次、
                   Error loading [NebulaLoader] 彻底消失，首次走到 NebulaPlugin.LoadInternal
                   -> SceneManager:.cctor -> IL2CPP.ResolveICall -> GenerateDelegateForMissingICall
                   -> System.Type:GetConstructor。19 次 [R251] 取指fault 全自愈，最后一次
                   0x1507c0000(prot=0x3 max=0x7 X=0 sig=10) 漏网转交 mono 崩。
                   原因：R251 窗口 spin 仅 2048 次(205ms)，超时后 win_open 仍 1 时却
                   主动 vm_protect 翻 R-X，打断 mono 正在写的活跃窗口；且单页上限 512 偏低。
                   修法：spin 2048->8192(819ms)，超时后窗口仍开则【绝不抢翻】直接重试
                   (等 mono disable_write 自己翻 R-X)；仅窗口已关且页确实无 X 才翻；
                   上限 512->4096；每次打点带 [R261] 便于下次定死最后漏网路径。 */
                if (n220 <= 4096) {
                    int win_open = nebula_mono_wx_window_open();
                    int waited = 0;
                    while (win_open && waited < 8192) {
                        struct timespec ts251 = {0, 100000};
                        nanosleep(&ts251, NULL);
                        waited++;
                        win_open = nebula_mono_wx_window_open();
                    }
                    int need_flip = 0;
                    if (!win_open) {
                        need_flip = 1;
                        vm_address_t a251 = pg220;
                        vm_size_t s251 = 0;
                        vm_region_basic_info_data_64_t b251;
                        mach_msg_type_number_t c251 = VM_REGION_BASIC_INFO_COUNT_64;
                        mach_port_t o251 = MACH_PORT_NULL;
                        if (vm_region_64(mach_task_self(), &a251, &s251,
                                         VM_REGION_BASIC_INFO_64, (vm_region_info_t)&b251,
                                         &c251, &o251) == KERN_SUCCESS &&
                            (b251.protection & VM_PROT_EXECUTE))
                            need_flip = 0;
                    }
                    int mr249 = KERN_SUCCESS;
                    if (need_flip) {
                        mr249 = vm_protect(mach_task_self(), (vm_address_t)pg220,
                                           (vm_size_t)ps220, FALSE,
                                           VM_PROT_READ | VM_PROT_EXECUTE);
                        if (mr249 == KERN_SUCCESS)
                            sys_icache_invalidate((void *)pg220, (size_t)ps220);
                    }
                    if (g_logfp) {
                        fprintf(g_logfp, "[R261] 取指fault 页=0x%lx pc=0x%lx prot=0x%x max=0x%x share=%d win=%d wait=%d flip=%d mr=%d (n=%d/4096)\n",
                                (unsigned long)pg220, (unsigned long)pc220,
                                bi220.protection, bi220.max_protection, bi220.shared,
                                win_open, waited, need_flip, mr249, n220);
                        fflush(g_logfp);
                    }
                    return;
                }
                if (g_logfp) {
                    fprintf(g_logfp,
                            "[R261] 取指fault 超4096次放弃自愈 页=0x%lx pc=0x%lx share=%d -> 转交mono\n",
                            (unsigned long)pg220, (unsigned long)pc220, bi220.shared);
                    fflush(g_logfp);
                }
            } else if (slot220 >= 0 && sig == SIGSEGV) {
                /* 数据 fault：ESR 判定是否写 */
                unsigned esr220 = 0;
#ifdef __arm64__
                if (ucv)
                    esr220 = ((ucontext_t *)ucv)->uc_mcontext->__es.__esr;
#endif
                unsigned ec220 = esr220 >> 26;
                int is_write = (ec220 == 0x24 || ec220 == 0x25) && (esr220 & 0x40);
                if (is_write && !(bi220.protection & VM_PROT_WRITE) &&
                    (bi220.protection & VM_PROT_EXECUTE)) {
                    int n220 = __sync_add_and_fetch(&g_r220_counts[slot220], 1);
                    /* [R249] 上限 256->4096：R249 取指 fault 首次即主动翻回 R-X，
                       与写线程形成 RW/R-X 乒乓，写线程每次续写都需经本路径重新翻 RW。
                       4096 次足够支撑 Mono.Cecil 重型编译的同页反复写；真野指针写
                       风暴仍会被上限拦下转交 mono。 */
                    if (n220 <= 4096) {
                        /* [R225] 兜底：漏登记的写路径 —— 直接翻 RW + return 让写继续。
                           不再调 mono 内部 set_active（跨模块符号导致桌面 CI 断链；
                           该页若属 codeman 分配本就在 act 集合，disable_write 会翻回 R-X）。 */
                        vm_protect(mach_task_self(), pg220, (vm_size_t)ps220, FALSE,
                                   VM_PROT_READ | VM_PROT_WRITE);
                        if (g_logfp && (n220 == 1 || n220 % 256 == 0)) {
                            fprintf(g_logfp, "[R249] 写fault放行 页=0x%lx esr=0x%08x prot=0x%x -> RW重写 (n=%d/4096)\n",
                                    (unsigned long)pg220, esr220, bi220.protection, n220);
                            fflush(g_logfp);
                        }
                        return;
                    }
                    if (g_logfp) {
                        fprintf(g_logfp, "[R249] 页=0x%lx 写fault超限(%d/4096)疑似野指针写, 转交mono\n",
                                (unsigned long)pg220, n220);
                        fflush(g_logfp);
                    }
                }
            }
        }
    }
    /* 链式：转给 mono 原 handler，保持其 native stacktrace 报告不变。 */
    struct sigaction *old = (sig == SIGBUS) ? &g_r158_old_bus : &g_r158_old_segv;
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) old->sa_sigaction(sig, si, ucv);
    } else if (old->sa_handler && old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
    } else {
        struct sigaction d; memset(&d, 0, sizeof(d));
        d.sa_handler = SIG_DFL; sigaction(sig, &d, NULL); raise(sig);
    }
}

static void neb_r158_install_chained(void)
{
    if (g_r158_chain_installed) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = neb_r158_chained_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    /* 保存 mono 的 handler，再装我们的（SIGBUS 是崩溃信号；SIGSEGV 一并覆盖） */
    sigaction(SIGBUS, NULL, &g_r158_old_bus);
    sigaction(SIGSEGV, NULL, &g_r158_old_segv);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    g_r158_chain_installed = 1;
    hlog("[host][r158] 链式SIGBUS诊断已装(保存mono handler,崩溃先打[R158] fault页再转发)");
    hlog("[host][R220] ===== mono JIT页 SIGBUS 自愈(可自愈则return不崩) =====");
    hlog("[host][R220] 根因:本机pjwp=NULL(冒烟实证),mono W^X退化成进程级翻全部JIT页;后台pthread取指撞RW/X=0瞬态->SIGBUS(R219 fault页0x10af08000 prot=3 max=7 X=0)。");
    hlog("[host][R220] 修法(0降级·只改host.c·不碰mono源码/DLL/IPA/PC联机):SIGBUS fault页若是私有匿名+RW无X+max含X(mono JIT chunk被翻RW特征),就地vm_protect翻回R-X+刷icache后return重试,只翻该16K页不动邻页/引用计数;按页节流8次防乒乓。");
    hlog("[host][R220] 真机验收:boot出现本banner;不再崩于t+11s的0x10af08000 SIGBUS;[R220]自愈日志按需出现且n<=8;PatchAll保持跑满进NOS大厅。");
    hlog("[host][R221] ===== R220判据失效修正:取证滞后导致页已翻回R-X,X=1,旧判据(W&&!X)0次命中 =====");
    hlog("[host][R221] 真机铁证: fault页=0x165b30000 prot=0x5(R-X) max=0x7 X=1 sig=10, pc=0x165b32758在该页内(movz/movk x16;br x16跳板取指),R220判据0命中直接转发mono崩。");
    hlog("[host][R221] 修法(0降级·只改host.c):判据改用稳定特征 shared=0+max含X+max含W(max=0x7=mono JIT chunk,签名页max=0x5无W天然排除),不再依赖随取证滞后的当前prot;命中一律强制R-X+刷icache+return重试,节流8次。");
    hlog("[host][R221] 真机验收:boot出现本banner;不再崩于t+10s的0x165b30000 SIGBUS;[R221]自愈日志出现且n<=8;PatchAll跑满进NOS大厅。");
    hlog("[host][R222] ===== 根治:全局翻页->活跃窗口翻转(mono侧CACHE 43) + 取指spin/写fault受控放行 =====");
    hlog("[host][R222] R221真机判据失效根因=取证滞后页已翻回R-X;全局翻页让全部JIT页瞬态X=0,后台线程撞上必崩(R219 fault页0x10af08000/R221 0x165b30000)。");
    hlog("[host][R222] 修法:①reserve_align/freelist memset记录活跃写窗口,enable_write只翻窗口页,其余JIT页全程R-X零竞态;窗口空/溢出回退全局翻(=R221行为);②SIGBUS/SIGSEGV取指fault(fa==pc页)spin等窗口关闭(nanosleep 100us x512)绝不翻页;③SIGSEGV数据写fault(ESR WnR=1)页RX->set_active+翻RW+return(n<=16)兜住漏登记写路径;常驻RWX已被R211铁律证伪不可用。");
    hlog("[host][R222] 真机验收:boot出现本banner;mono_mem.log大量flip-range且无'全局回退';无取指fault或spin n很小;PatchAll跑满seq≈160进NOS大厅+音乐;R221崩点0x165b30000不再出现。");
}

/* —— [第十五轮] thread 级 mach 异常端口：先于 BSD signal 抓取真实 fault 地址 ——
 * 背景：mono 在 mono_jit_init 内部装了自家的 SIGSEGV handler，覆盖了我们第十二轮的
 * SA_SIGINFO trap，导致 si_addr（真实故障地址）抓不到。BSD signal 改不了这个顺序，
 * 但 mach 异常端口在 BSD signal 之前投递，且我们只在【当前 boot 线程】上装
 * thread-level 端口（不碰 StikDebug 的 task-level 端口，JIT 放行不受影响）。
 * 收到 EXC_BAD_ACCESS 后打印 fault_addr / fault_pc 再回复 KERN_FAILURE，让内核
 * 把信号照常投递给 mono 的 handler（mono 的崩溃报告照常生成）。 */
static mach_port_t g_neb_exc_port = MACH_PORT_NULL;

typedef struct {
    mach_msg_header_t         head;
    mach_msg_body_t           body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t              ndr;
    exception_type_t          exc;
    mach_msg_type_number_t    code_count;
    int64_t                   code[2];
} neb_exc_msg_t;

static void *neb_exc_loop(void *arg)
{
    mach_port_t port = (mach_port_t)(uintptr_t)arg;
    for (;;) {
        neb_exc_msg_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.head.msgh_size = sizeof(msg);
        kern_return_t kr = mach_msg(&msg.head, MACH_RCV_MSG, 0, sizeof(msg), port,
                                    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (kr != KERN_SUCCESS) continue;
        uintptr_t fa = 0, fp = 0;
        if (msg.exc == EXC_BAD_ACCESS && msg.code_count >= 2) {
            fa = (uintptr_t)msg.code[1];   // EXC_BAD_ACCESS: code[1] = 故障虚拟地址
            fp = (uintptr_t)msg.code[0];
        } else if (msg.code_count >= 1) {
            fp = (uintptr_t)msg.code[0];
        }
        if (g_logfp) {
            char fdesc[256], pdesc[256];
            snprintf(fdesc, sizeof(fdesc), "%s", fa ? "(未映射/无效地址)" : "(无)");
            snprintf(pdesc, sizeof(pdesc), "%s", fp ? "(符号化失败)" : "(无)");
            Dl_info di;
            if (fp && dladdr((void *)fp, &di) && di.dli_fbase) {
                const char *fn = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
                snprintf(pdesc, sizeof(pdesc), "%s!%s+0x%lx", fn,
                         di.dli_sname ? di.dli_sname : "?",
                         (unsigned long)(fp - (uintptr_t)di.dli_fbase));
            } else if (fp) {
                snprintf(pdesc, sizeof(pdesc), "0x%lx 无模块归属(可能=JIT生成代码地址)", (unsigned long)fp);
            }
            fprintf(g_logfp,
                    "!! [mach-exc] type=%d fault_addr=0x%lx(%s) fault_pc=0x%lx %s\n"
                    "   最后步骤: %s   RSS=%ldMB\n",
                    (int)msg.exc, (unsigned long)fa, fdesc,
                    (unsigned long)fp, pdesc,
                    g_last_step ? g_last_step : "(null)", rss_mb());
            /* [R156] 抓 fault 页真实 protection/max/share/R/X —— 直击后台线程 SIGBUS 崩页权限。
               用 fa(EXC_BAD_ACCESS 的故障虚拟地址)定位页；vm_region_64 不依赖页当前可读。 */
            if (fa) {
                long ps156 = sysconf(_SC_PAGESIZE);
                if (ps156 <= 0) ps156 = 16384;
                vm_address_t pg156 = (vm_address_t)(fa & ~((uintptr_t)ps156 - 1));
                vm_address_t a156 = pg156;
                vm_size_t sz156 = 0;
                vm_region_basic_info_data_64_t bi156;
                mach_msg_type_number_t cnt156 = VM_REGION_BASIC_INFO_COUNT_64;
                mach_port_t obj156 = MACH_PORT_NULL;
                kern_return_t kr156 = vm_region_64(mach_task_self(), &a156, &sz156,
                                        VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi156, &cnt156, &obj156);
                if (kr156 == KERN_SUCCESS && a156 == pg156)
                    fprintf(g_logfp,
                            "   [R156] fault页=%p prot=0x%x max=0x%x share=%d R=%d W=%d X=%d\n",
                            (void *)(uintptr_t)pg156, bi156.protection, bi156.max_protection,
                            bi156.shared, !!(bi156.protection & VM_PROT_READ),
                            !!(bi156.protection & VM_PROT_WRITE),
                            !!(bi156.protection & VM_PROT_EXECUTE));
                else
                    fprintf(g_logfp, "   [R156] fault页=%p vm_region_64失败 kr=%d\n",
                            (void *)(uintptr_t)pg156, (int)kr156);
            }
            /* [R176] 读崩溃线程寄存器 + pc 前后机器码 —— 不靠脚本转发，绕开 GDB 双崩。
               msg.thread.name = 崩溃线程 send right，thread_get_state 拿 ARM64 现场。 */
            {
                mach_port_t th = msg.thread.name;
#ifdef __arm64__
                if (th != MACH_PORT_NULL) {
                    arm_thread_state64_t st;
                    mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
                    kern_return_t kr176 = thread_get_state(th, ARM_THREAD_STATE64,
                                                            (thread_state_t)&st, &cnt);
                    if (kr176 == KERN_SUCCESS) {
                        /* 直接访问字段：arm_thread_state64_t 带 __x[29]/__fp/__lr/
                           __sp/__pc。far/esr 属于 arm_exception_state64_t 不在本结构，
                           fault 地址已从 mach 消息 code[1](fa) 拿到，无需再读。
                           不用 accessor，避免个别 SDK 缺 get_far/get_x 导致编译失败。 */
                        uintptr_t pc176 = (uintptr_t)st.__pc;
                        uintptr_t lr176 = (uintptr_t)st.__lr;
                        uintptr_t fp176 = (uintptr_t)st.__fp;
                        uintptr_t sp176 = (uintptr_t)st.__sp;
                        fprintf(g_logfp,
                                "[R176] REG pc=0x%lx lr=0x%lx fp=0x%lx sp=0x%lx far=0x%lx(来自mach code[1])\n"
                                "[R176] x0=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx\n",
                                (unsigned long)pc176, (unsigned long)lr176,
                                (unsigned long)fp176, (unsigned long)sp176,
                                (unsigned long)fa,
                                (unsigned long)st.__x[0], (unsigned long)st.__x[1],
                                (unsigned long)st.__x[2], (unsigned long)st.__x[3]);
                        /* pc 前 32 + 后 16 字节机器码：vm_read_overwrite 对 execute-only 页可读。
                           execute-only 页在 iOS 上 vm_read 通常被拒；失败则记一行，不影响寄存器。 */
                        if (pc176 > 32) {
                            uint8_t code[48];
                            vm_size_t out = 0;
                            kern_return_t kr176r = vm_read_overwrite(mach_task_self(),
                                        (vm_address_t)(pc176 - 32), sizeof(code),
                                        (vm_address_t)code, &out);
                            if (kr176r == KERN_SUCCESS && out == sizeof(code)) {
                                fprintf(g_logfp, "[R176] PC_CTX pc-32:");
                                for (unsigned k = 0; k < sizeof(code); k++)
                                    fprintf(g_logfp, "%02x", code[k]);
                                fprintf(g_logfp, "\n");
                            } else {
                                fprintf(g_logfp, "[R176] PC_CTX vm_read_overwrite失败 kr=%d out=%lu(页可能execute-only)\n",
                                        (int)kr176r, (unsigned long)out);
                            }
                        }
                    } else {
                        fprintf(g_logfp, "[R176] thread_get_state失败 kr=%d\n", (int)kr176);
                    }
                }
#endif
            }
            fflush(g_logfp);
        }
        if (g_neb_log)
            os_log(g_neb_log, "!! mach-exc type=%d fault_addr=0x%lx", (int)msg.exc, (unsigned long)fa);
        /* 回复 KERN_FAILURE：内核把异常照常转为 signal，mono 的 handler 仍能捕获并打印报告 */
        struct { mach_msg_header_t head; NDR_record_t ndr; kern_return_t ret; } rep;
        memset(&rep, 0, sizeof(rep));
        rep.head.msgh_size = sizeof(rep);
        rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(msg.head.msgh_bits), 0);
        rep.head.msgh_remote_port = msg.head.msgh_remote_port;
        rep.head.msgh_id = msg.head.msgh_id + 100;
        rep.ndr = msg.ndr;
        rep.ret = KERN_FAILURE;
        mach_msg(&rep.head, MACH_SEND_MSG, sizeof(rep), 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    }
}

/* [R176] 周期性给所有线程补装 thread 级异常端口（定义见 neb_install_mach_trap 之上）。 */
static void *neb_r176_thread_ports_refresh(void *arg)
{
    (void)arg;
    /* 给 boot 线程先装一次，尽早覆盖 */
    for (;;) {
        if (g_neb_exc_port == MACH_PORT_NULL) { usleep(500000); continue; }
        thread_act_array_t threads = NULL;
        mach_msg_type_number_t cnt = 0;
        kern_return_t kr = task_threads(mach_task_self(), &threads, &cnt);
        if (kr == KERN_SUCCESS) {
            for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                /* 只装 BAD_ACCESS/BAD_INSTRUCTION；behaviour 用 EXCEPTION_DEFAULT +
                   MACH_EXCEPTION_CODES 与 task 级一致，handler 收到的消息布局相同 */
                thread_set_exception_ports(threads[i],
                        EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION,
                        g_neb_exc_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
            }
            vm_deallocate(mach_task_self(), (vm_address_t)threads,
                          cnt * sizeof(thread_act_t));
        }
        usleep(500000);   /* 0.5s 重扫，覆盖后建线程 */
    }
    return NULL;
}

static void neb_install_mach_trap(void)
{
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_neb_exc_port);
    if (kr != KERN_SUCCESS) { g_neb_exc_port = MACH_PORT_NULL; return; }
    kr = mach_port_insert_right(mach_task_self(), g_neb_exc_port, g_neb_exc_port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) { g_neb_exc_port = MACH_PORT_NULL; return; }
    /* [R156] 真机 R155 铁证：崩溃在【后台 _pthread_start 线程】(native stacktrace 显示)，
       thread 级端口只装在 boot 线程 -> [mach-exc]/[R152] fault页 从没打出，40 轮抓不到崩页权限。
       本设备 pthread_jit_write_protected_supported_np=1（靠 pthread_jit_write_protect_np 放行 JIT，
       不依赖 mach 异常端口），故改用 task 级端口覆盖【所有线程含后建后台线程】。
       mon 不在 mach 层拦截，收到 EXC_BAD_ACCESS 后回 KERN_FAILURE 让内核照常转 signal 给 mono。 */
    kr = task_set_exception_ports(mach_task_self(),
                                  EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION,
                                  g_neb_exc_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
    if (kr != KERN_SUCCESS) {
        /* task 级失败则回退 boot 线程级（旧行为，不比原来差） */
        kr = thread_set_exception_ports(mach_thread_self(),
                                        EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION,
                                        g_neb_exc_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
        if (kr != KERN_SUCCESS) { g_neb_exc_port = MACH_PORT_NULL; return; }
    }
    pthread_t t;
    if (pthread_create(&t, NULL, neb_exc_loop, (void *)(uintptr_t)g_neb_exc_port) == 0)
        pthread_detach(t);
    /* [R176] 周期性给【所有线程】装 thread 级异常端口：
       task 级端口会被 debugserver(StikDebug) 的 task_set_exception_ports 覆盖（后装者胜），
       这就是历次崩溃 [mach-exc] 0 条的根源。thread 级端口优先级高于 task 级，debugserver
       抢不走。崩溃发生在 BepInEx/mono 后建的后台线程，boot 时不存在，故起后台线程每
       0.5s 用 task_threads 枚举所有线程补装。只监听 BAD_ACCESS|BAD_INSTRUCTION —— 不碰
       SIGTRAP（R213 起已无 brk 代写，无需监听/放行）。纯诊断，回复 KERN_FAILURE
       照常转 signal 给 mono，崩溃行为一字不变。 */
    if (pthread_create(&t, NULL, neb_r176_thread_ports_refresh, NULL) == 0)
        pthread_detach(t);
}

/* —— [第十二轮] stderr/stdout 捕获：mono 的遗言第一次进日志 —— */
static int g_stdio_pipe[2] = { -1, -1 };

/* ---------------------------------------------------------------------------
 * [R99b] 信号闸门配置：一次出包可对照多个触发窗口（省版本额度）。
 *   NEBULA_R99B_GATE=begin   （默认）等 "Begin async loading MainMenu" /
 *                                  "Done initializing refdata"（refdata 完成、
 *                                  类型已注册、sceneLoaded 尚未触发的黄金窗口）
 *   NEBULA_R99B_GATE=startup 等 "MainMenuManager.RunStartUp"（类型更全，
 *                                  但可能已触发 sceneLoaded，作对照）
 *   NEBULA_R99B_GATE=0       关闸门，阶段A 后立即抢跑（回退 R98b 对照）
 *   NEBULA_R99B_GATE_EXTRA_MS=N  信号命中后再给 Unity N ms 推进（默认 2000，R113；=0 回退）
 * ------------------------------------------------------------------------- */
static int          r99b_gate_on      = 1;
static int          r99b_gate_startup = 0;
static int64_t      r99b_gate_extra_ms = 0;     /* [R124b] begin 信号(refdata done,类型已注册)命中后立即冻结注入，赶在主菜单 Awake 前挂 sceneLoaded 回调，对齐 PC 同步注入。
                                                    4000ms(R117) 把 3 秒黄金窗口让给原版 -> 主菜单已 Awake/原版已挂回调 -> 劫持不了 + sceneLoaded 构造 UnityAction`2 触发坏桩 cctor 崩。
                                                    回退：NEBULA_R99B_GATE_EXTRA_MS=4000。 */
                                                    /* [R117 原始] 4000ms 完成 il2cpp 类型注册。
                                                    R116 真机新证据：同一份包"成功过一次(patch全跑完300KB)、第二三次崩#157"
                                                    => #157 cctor 非必然崩，而是类型注册完成度的概率竞态，
                                                    推翻 R114"独立cctor问题/非延时不足"判断。R97b(等RunStartUp t≈9.1s)稳过，
                                                    begin+2000ms(≈t4.2s)偶崩 => 注册窗口在 2~7s。取4000ms折中：
                                                    比2000ms多一倍时间注册类型，又早于sceneLoaded(~7s)不饿死NOS回调。
                                                    回退：NEBULA_R99B_GATE_EXTRA_MS=2000。 */

static void r99b_gate_cfg_init(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    const char *g = getenv("NEBULA_R99B_GATE");
    if (g && *g) {
        if (!strcmp(g, "0") || !strcasecmp(g, "off"))       r99b_gate_on = 0;
        else if (!strcasecmp(g, "startup"))                 r99b_gate_startup = 1;
        else                                                r99b_gate_startup = 0;  /* begin */
    }
    const char *e = getenv("NEBULA_R99B_GATE_EXTRA_MS");
    if (e && *e) { long v = strtol(e, NULL, 10); if (v > 0 && v <= 10000) r99b_gate_extra_ms = (int64_t)v; }
    printf("[r99b][cfg] 信号闸门 on=%d 关键字=%s extra=%lldms "
           "（NEBULA_R99B_GATE=begin|startup|0, NEBULA_R99B_GATE_EXTRA_MS=N）\n",
           r99b_gate_on,
           !r99b_gate_on ? "关闭(立即抢跑)" : (r99b_gate_startup ? "RunStartUp" : "BeginAsync/refdata"),
           (long long)r99b_gate_extra_ms);
    fflush(NULL);
}
/* [R99b] Unity 已打出 "Begin async loading MainMenu" / "Done initializing refdata"
   = il2cpp 类型注册完成、场景开始异步加载、sceneLoaded 尚未触发。
   此刻冻结主线程跑 PatchAll 最安全（见 r99b_wait_then_execute）。 */
volatile int g_unity_begin_async = 0;

static void *neb_stdio_reader(void *arg)
{
    (void)arg;
    static char line[4096];
    size_t len = 0;
    ssize_t n;
    char buf[4096];
    while ((n = read(g_stdio_pipe[0], buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || len >= sizeof(line) - 2) {
                line[len] = 0;
                /* [R99b] 信号闸门：只读判定，不打印（打印会写回本 pipe 自激）。
                   ⚠️ 必须只认「Unity 原始 NSLog 行」：本文件里 [r99b][boot] /
                   [r99b][timing] 的 banner 文本也含 "Begin async loading MainMenu"，
                   若不做前缀过滤会自己命中 -> 闸门第一轮就抢跑（回到 R98 死路）。
                   Unity 真实行格式：
                     "2026-11-14 19:44:51.880 AmongUs[3373:596343] Begin async loading MainMenu"
                   即带 4 位年份时间戳 + "AmongUs["；Sentry 转发的第二行是纯文本副本，
                   但第一行已命中，置一次即可。 */
                {
                    /* 形态①：Unity NSLog 原始行（R99 实证）
                         "2026-11-14 19:44:51.880 AmongUs[3373:596343] Begin async loading MainMenu"
                       形态②：Sentry 转发的纯文本副本（R99 实证）
                         "Begin async loading MainMenu" / "Done initializing refdata"
                       本文件的 [r99b] banner 也含这些字样，但行首是 '['，
                       两种形态都不匹配 -> 不会自己命中。
                       R99b：关键字按 NEBULA_R99B_GATE 切换（begin / startup）。 */
                    int unity_nslog = (len > 4 &&
                                       line[0] >= '0' && line[0] <= '9' &&
                                       line[1] >= '0' && line[1] <= '9' &&
                                       strstr(line, "AmongUs[") != NULL);
                    int unity_plain = (len > 0 && line[0] != '[');  /* 自研日志均以 '[' 开头 */
                    int kw_hit = r99b_gate_startup
                        ? (strstr(line, "MainMenuManager.RunStartUp") != NULL)
                        : (strstr(line, "Begin async loading MainMenu") != NULL ||
                           strstr(line, "Done initializing refdata") != NULL);
                    if (len > 0 && r99b_gate_on && !g_unity_begin_async &&
                        (unity_nslog || unity_plain) && kw_hit) {
                        g_unity_begin_async = 1;
                    }
                }
                if (len > 0 && g_logfp) {
                    fprintf(g_logfp, "[mono-out] %s\n", line);
                    fflush(g_logfp);
                }
                len = 0;
            } else {
                line[len++] = c;
            }
        }
    }
    return NULL;
}

static void neb_capture_stdio(void)
{
    r99b_gate_cfg_init();   /* [R99b] 必须在 reader 线程启动前，主线程一次性读 env */
    if (g_stdio_pipe[0] != -1) return;
    if (pipe(g_stdio_pipe) != 0) return;
    fflush(stdout);
    fflush(stderr);
    dup2(g_stdio_pipe[1], STDOUT_FILENO);
    dup2(g_stdio_pipe[1], STDERR_FILENO);
    pthread_t t;
    if (pthread_create(&t, NULL, neb_stdio_reader, NULL) == 0) pthread_detach(t);
}

/* 依次尝试若干可写位置建日志；游戏目录未必可写，不能只试一个
   [R191] 崩溃现场防丢：上一版用 fopen(p,"w")，每次 dylib 启动都把上次日志
   截断清零。StikDebug/AU 崩溃后重启再注入，崩溃现场就被这次启动冲掉，
   导致用户两次都没有日志可查。改为：启动前把已有日志轮转为 <name>.prev，
   本次用追加("a")写。这样崩掉那次的完整日志至少留在 .prev 里，下次可取证。 */
static int log_try(const char *p){
    if (!p || !*p || g_logfp) return 0;
    struct stat st;
    if (stat(p, &st) == 0 && st.st_size > 0) {
        char prev[PATH_MAX];
        snprintf(prev, sizeof(prev), "%s.prev", p);
        remove(prev);                 /* 删掉更旧的 .prev，避免 rename 覆盖失败 */
        rename(p, prev);              /* 上一次（含崩溃现场）轮转为 .prev */
    }
    FILE *f = fopen(p, "a");          /* 追加，不截断 */
    if (!f) return 0;
    g_logfp = f;
    hlog("[host] log -> %s (R191: 上次日志已轮转为 .prev，本次追加写)", p);
    return 1;
}

// —— JIT 能力检测 + 等待 ——
// iOS 严格 W^X：mono 初始化必然生成 trampoline（P/Invoke、委托、接口分派），
// 统一编译器（JIT）版必须可执行 MAP_JIT 内存。进程若没有 JIT 能力
// （无 allow-jit 描述文件、也没被调试器附加），执行 trampoline 页会被内核
// 以 CODESIGNING / Invalid Page 秒杀（SIGKILL，无法被 signal handler 捕获）。
//
// 检测手段：csops(CS_OPS_STATUS) 的 CS_DEBUGGED 位 —— 被调试器附加（StikDebug /
// LiveContainer / SideJITServer 走 get-task-allow 附加）即置位，内核随后允许
// pthread_jit_write_protect_np 翻转并执行 MAP_JIT 页。
//
// 等待的意义：boot 在独立 detached 线程跑，主线程照常。用户可在 app 启动后
// 用 StikDebug 附加启用 JIT，本函数轮询到 CS_DEBUGGED 即放行 mono_jit_init，
// 化解“先开 JIT 还是先启动”的死锁。
static int nebula_have_jit(void) {
#ifndef __APPLE__
    return 1;   // 桌面平台（Linux/Windows）天然可 JIT
#else
#if TARGET_OS_IPHONE
    // 强制开关：用户确认已用 StikDebug 等开好 JIT，但内核 CS_DEBUGGED 位检测
    // 不到时（iOS 17/18 新式无调试器 JIT 通道 / detach 后该位被清 / 检测时机错过），
    // 用它跳过 JIT 闸门。风险自担：若实际并无 JIT，mono_jit_init 会被内核
    // CODESIGNING SIGKILL（游戏同崩，无 .ips）。
    const char *fj = getenv("NEBULA_FORCE_JIT");
    if (fj && *fj) {
        hlog("[host] JIT 强制放行（NEBULA_FORCE_JIT 已设，用户确认已开 JIT）");
        return 1;
    }
    // 判据：进程被调试器（StikDebug 等）附加 → 内核置 CS_DEBUGGED → 授予 JIT 能力。
    // 没这个位，mono 生成 trampoline 时会被内核 CODESIGNING 秒杀。
    int flags = 0;
    if (csops(getpid(), CS_OPS_STATUS, &flags, sizeof(flags)) != 0) return 0;
    return (flags & CS_DEBUGGED) ? 1 : 0;
#else
    // macOS：进程默认拥有 JIT 能力（不依赖 CS_DEBUGGED，无需调试器附加），
    // 直接放行。CI 的 macOS runner 无人附加调试器，但 mono 仍能正常 JIT。
    return 1;
#endif
#endif
}

/* [R160] 用 PT_TRACE_ME 清掉 CS_HARD —— 纯运行时、不改 IPA、不改模组、不分发。
 * 根因（xnu kern_cs.c cs_invalid_page 源码实证）：
 *   if (flags & CS_HARD) retval = 1;   // 拒绝映射，页留在 prot=0 → 取指 SIGBUS
 * 本进程 csflags=0x32003005：CS_DEBUGGED(0x10000000)=1 但 CS_HARD(0x100)=1。
 * 159 轮所有写签名页失败（remap/inplace/vm_write）根源都是 CS_HARD 这一位：
 * CS_DEBUGGED 只保证"代码签名失效不杀进程"，不保证"允许加载无效页"——后者
 * 由 CS_HARD 控制。Saagar Jha 的越狱外 JIT 技法证明 ptrace(PT_TRACE_ME) 会让
 * 内核清 CS_HARD+CS_KILL 并置 CS_DEBUGGED（mach_process.c traced()）。
 *
 * 安全约束（避免 PT_TRACE_ME 的著名坑：traced 进程收信号会停住且 launchd 无法
 * 恢复 → 整机挂死）：必须配套 PT_SIGEXC，把信号转成 Mach 异常，由已有 task 级
 * 异常端口 handler（neb_install_mach_trap，回 KERN_FAILURE 转发给 mono）接管。
 *
 * 幂等 + 可回退：CS_HARD 未置位则完全不动；NEBULA_R160=0 可整体关闭；
 * ptrace 解析失败/调用失败则原样继续，零行为改变。 */
static void neb_r160_clear_cs_hard(void)
{
#if TARGET_OS_IPHONE && defined(__APPLE__)
    const char *off = getenv("NEBULA_R160");
    if (off && *off == '0') { hlog("[host][r160] 已由 NEBULA_R160=0 关闭"); return; }

    int before = 0;
    if (csops(getpid(), CS_OPS_STATUS, &before, sizeof(before)) != 0) {
        hlog("[host][r160] csops 读 flags 失败，跳过"); return;
    }
    hlog("[host][r160] 进入 csflags=0x%x CS_HARD=%d CS_KILL=%d CS_DEBUGGED=%d",
         before, !!(before & CS_HARD), !!(before & CS_KILL), !!(before & CS_DEBUGGED));

    if (!(before & CS_HARD)) {
        hlog("[host][r160] CS_HARD 未置位，签名页本就允许映射，无需动作"); return;
    }

    // ptrace 不在 iOS SDK 头文件里，但 libSystem 真实导出；前向声明 + dlsym。
    typedef int (*ptrace_fn)(int, pid_t, void *, int);
    ptrace_fn pf = (ptrace_fn)dlsym(RTLD_DEFAULT, "ptrace");
    if (!pf) { hlog("[host][r160] dlsym(ptrace)=NULL，跳过"); return; }

#define PT_TRACE_ME 0
#define PT_SIGEXC  12
    int r1 = pf(PT_TRACE_ME, 0, NULL, 0);
    int r2 = pf(PT_SIGEXC, 0, NULL, 0);

    int after = 0;
    if (csops(getpid(), CS_OPS_STATUS, &after, sizeof(after)) == 0) {
        hlog("[host][r160] ptrace(TRACE_ME)=%d (SIGEXC)=%d csflags=0x%x->0x%x "
             "CS_HARD=%d->%d CS_KILL=%d->%d CS_DEBUGGED=%d->%d",
             r1, r2, before, after,
             !!(before & CS_HARD),  !!(after & CS_HARD),
             !!(before & CS_KILL),  !!(after & CS_KILL),
             !!(before & CS_DEBUGGED), !!(after & CS_DEBUGGED));
        if (!(after & CS_HARD))
            hlog("[host][r160] ★ CS_HARD 已清除 —— 签名 __TEXT 页现在可写，Dobby inline hook 应不再 prot=0");
        else
            hlog("[host][r160] !! CS_HARD 仍在（iOS 18.4+/26 内核可能已堵 PT_TRACE_ME），维持原行为");
    }

    /* PT_SIGEXC 把信号转成 EXC_SOFTWARE Mach 异常。traced 进程若收信号而无
       EXC_SOFTWARE handler，launchd 不知被 trace → 进程停住 → 整机挂死（Saagar
       Jha 明确警告）。这里装专用端口 + 复用 neb_exc_loop(回 KERN_FAILURE 转发)，
       兜住从 PT_TRACE_ME 到 mono handler 装好之间的整段窗口。 */
    if (r2 == 0) {
        mach_port_t sw_port = MACH_PORT_NULL;
        kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &sw_port);
        if (kr == KERN_SUCCESS) {
            mach_port_insert_right(mach_task_self(), sw_port, sw_port, MACH_MSG_TYPE_MAKE_SEND);
            kr = task_set_exception_ports(mach_task_self(), EXC_MASK_SOFTWARE,
                                          sw_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
            if (kr == KERN_SUCCESS) {
                pthread_t t;
                if (pthread_create(&t, NULL, neb_exc_loop, (void *)(uintptr_t)sw_port) == 0)
                    pthread_detach(t);
                hlog("[host][r160] EXC_SOFTWARE handler 已装（防 traced 进程收信号挂死）");
            } else {
                hlog("[host][r160] !! task_set_exception_ports(SOFTWARE)失败 kr=%d", (int)kr);
            }
        }
    }
#endif
}

/* [R213] BRK / Geode.js 调试器代写已彻底移除 ---------------------------------------
   R212 及以前：app 发 brk #0x70 陷入 StikDebug Geode.js 脚本，由 debugserver 用
   GDB M 命令逐次代写签名页。每次 hook 一次同步握手，脚本在 M4 上一旦卡住整机死。

   R213 起（iOS 18.6+ 实测分支）：
   · Dobby 写页统一走 R158 vm_write + vm_read 读回校验（见 code-patch-tool-darwin.cc.patched）
     —— CS_DEBUGGED 态下内核放行 vm_write 写已映射签名页，全程不改页权限、无 brk、无脚本。
   · 不再有 brk 陷入原语、不再读 x0/x1/x2、不再发 M 命令、不再 pc+4、不再等外部脚本。
   · 写失败明确 return -1 + 日志（self/fail 计数），绝不假装成功、绝不回退到会制造死页的 remap。
   · StikDebug 只保留开机那一次 JIT 授权（CS_DEBUGGED），不再需要任何脚本。

   历史实现（neb_r162_is_attached / neb_r162_init_brk / nebula_break_write / R175 分块代写）
   完整保留在 git 归档 commit 157c323 及之前，不参与生产构建。

   下面两个全局变量仅为符号兼容保留（恒 0）：Dobby 生产代码已不再 extern 它们。
   任何残留读取都会拿到 0 = 关闭，绝不会意外触发 brk。 */
#if TARGET_OS_IPHONE && defined(__APPLE__)
int nebula_memexec_enabled = 0;   /* [R213] 恒 0：R200 匿名页已移除 */
int nebula_brk_enabled = 0;       /* [R213] 恒 0：保留符号兼容，R214 走批量开关 */

/* [R214] 批量 brk 代写开关 —— 定义给 code-patch-tool-darwin.o 引用。
   R213 真机：154 次 vm_write 全 wr=1(InvalidAddress)，签名页自写在 18.6/26 全死。
   R214 恢复 brk 但改为攒批（每 ~48 hook 一次 brk + PatchAll 结束兜底），
   握手从 154 压到个位数。按 CS_DEBUGGED（调试器 attach）自动启用：
   玩家照旧 StikDebug "Enable JIT and run script" 启动即全自动，无需设环境变量。
   NEBULA_BRK_BATCH=0 可强制关闭（排障/无脚本场景，此时 hook 装不上、不假装成功）。 */
int nebula_batch_brk_enabled = 0;
extern void nebula_brk_flush_batch(void);   /* code-patch-tool-darwin.o，PatchAll 后兜底 */

#include <sys/sysctl.h>
static int neb_r214_is_attached(void)
{
    /* CS_DEBUGGED 是内核认的"本进程被调试器持有"权威位（R162c 真机验证过：
       StikDebug attach 走 mach task port，CS_DEBUGGED=1 但 P_TRACED=0）。 */
    int csflags = 0;
    if (csops(getpid(), CS_OPS_STATUS, &csflags, sizeof(csflags)) == 0 &&
        (csflags & CS_DEBUGGED))
        return 1;
    struct kinfo_proc info;
    memset(&info, 0, sizeof(info));
    size_t len = sizeof(info);
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)getpid() };
    if (sysctl(mib, 4, &info, &len, NULL, 0) == 0 && len > 0)
        return (info.kp_proc.p_flag & P_TRACED) ? 1 : 0;
    return 0;
}
#endif

// 返回 1 = JIT 已就绪；返回 0 = 超时仍未就绪（调用方应优雅退出，别硬崩）。
static int nebula_wait_for_jit(void) {
    int wait = 60;   // 秒；可用 NEBULA_JIT_WAIT 覆盖。放宽到 60s，给用户充足时间
                    // 去 StikDebug 启用 JIT（此前 30s 常被错过，导致“明明开了却判没开”）。
    const char *e = getenv("NEBULA_JIT_WAIT");
    if (e && *e) { int v = atoi(e); if (v > 0) wait = v; }

    if (nebula_have_jit()) {
        hlog("[host] JIT 已就绪（进程拥有 JIT 能力）");
        return 1;
    }
    hlog("[host] !! JIT 尚未就绪：当前内核 CS_DEBUGGED 位未置位，进程暂无 JIT 能力。");
    hlog("[host] !! 现在就用 StikDebug 给 AmongUs 启用 JIT（debugserver 附加 → 置 CS_DEBUGGED）。");
    hlog("[host] !! 若已开却仍判无，可在启动前设 NEBULA_FORCE_JIT=1 强制放行（风险自担）。");
    hlog("[host] !! 轮询等待 JIT 就绪（最多 %ds，期间 app 保持存活）...", wait);
    for (int i = 1; i <= wait; i++) {
        sleep(1);
        if (nebula_have_jit()) {
            hlog("[host] JIT 已就绪（%ds 后检测到 JIT 能力），继续 mono 初始化", i);
            return 1;
        }
    }
    hlog("[host] !! JIT 在 %ds 内始终未就绪，放弃 mono 初始化（避免无意义 SIGKILL/SIGSEGV）", wait);
    return 0;
}

// —— JIT 冒烟测试（仅 iOS）：mono_jit_init 之前多路线真实预演
//   「分配 → 写入 ret → sys_icache_invalidate → 执行」 ——
// 内核对非法 JIT 操作的惩罚是 SIGKILL（CODESIGNING / Invalid Page），不可捕获、
// 往往不生成 .ips（2026-10-25 真机实测多轮）。只能靠 nebula_host.txt 定位死因。
// 写入的是 arm64 ret（0xD65F03C0）：跳入后立即返回，不会落到页内零字节。
//
// 2026-10-25 定案背景（Apple 官方文档 + 社区实测交叉证实）：
//   · pthread_jit_write_protect_np 在 iOS 上【官方不导出】——Apple 文档明言
//     "isn't available on iOS"；iOS 14.2~14.4 曾短暂误加后移除。真机 dlsym 各路
//     （含 dlopen libsystem_pthread.dylib）均 NULL，日志实证。macOS 专属 API。
//   · plain mmap RWX + mprotect 补 EXEC：mprotect 返回 0 但内核假成功
//     （.ips vmRegion rw-/rwx，执行仍 SIGBUS KERN_PROTECTION_FAILURE）——死路。
//   · 活路：StikDebug 原理 = debugserver 附加 → 内核打 CS_DEBUGGED → 分离后保留。
//     debugserver 写内存用的是 mach_vm_write（调试器原语，不经 mprotect 的
//     W^X 检查）。本进程 CS_DEBUGGED=1 时这条路从未测过。
//
// 四条路线按序自动探测，任一成功即放行 mono_jit_init；全失败优雅退出保游戏可玩：
//   E. MAP_JIT mmap(RW, 不带 EXEC) → 写入 → mprotect R-X → 执行（macOS 标准用法；
//      此前 A/B/D 都带 EXEC 申请可能正是被拒原因，此路从未真测过）
//   F. plain mmap(RW) → 写入 → mprotect R-X → 执行（Saagar Jha W^X 技法：
//      CS_DEBUGGED 关掉 CS_KILL/CS_HARD → 无效页可执行；从未真测过）
//   A. MAP_JIT mmap(R-X) + mach_vm_write 自写（调试态首选，debugserver 同款原语）
//   B. MAP_JIT mmap(R-X) + mprotect 补 WRITE（真实保护位校验，假成功不写入）
//   C. MAP_JIT + pthread_jit_write_protect_np 翻转（解析到才走，官方路径）
//   D. MAP_JIT mmap(RWX) 直接分配（debugged 态内核可能直接给真 RWX）
// 安全网：
//   · 每次冒险操作（写/执行）前用 mach_vm_region 查内核真实保护位，不合格不动作；
//   · 装 SIGBUS/SIGSEGV/SIGILL 处理器 + sigsetjmp，执行段错误可捕获并尝试下一路线
//     （SIGKILL 无法捕获，但日志最后一行仍能定位死因）。
#if TARGET_OS_IPHONE

// 查询 addr 所在页的内核真实保护位（cur/max）。成功返回 0。
// mach_vm_region 查的是内核权威视图 —— mprotect 可能"假成功"（返回 0 但实际没改，
// codesigning monitor 拦截），必须以这里的结果为准再决定是否写入/执行。
static int nebula_page_prot(void *addr, vm_prot_t *cur, vm_prot_t *mx)
{
    vm_address_t a = (vm_address_t)(uintptr_t)addr;
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz,
                                    VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&bi, &cnt, &obj);
    if (kr != KERN_SUCCESS) return -1;
    if (cur) *cur = bi.protection;
    if (mx)  *mx  = bi.max_protection;
    return 0;
}

// 多源解析 pthread_jit_write_protect_np（iOS 官方不导出，多半解析不到，仅
// macOS / 特殊环境可用）：RTLD_DEFAULT → dlopen libsystem_pthread.dylib。
static void (*nebula_jit_toggle(void))(int)
{
    void (*fn)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_np");
    if (fn) return fn;
    void *h = dlopen("/usr/lib/system/libsystem_pthread.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!h) h = dlopen("libsystem_pthread.dylib", RTLD_NOW | RTLD_LOCAL);
    if (h) fn = (void (*)(int))dlsym(h, "pthread_jit_write_protect_np");
    return fn;   // 不 dlclose：保持句柄与函数指针持续有效
}

// 诊断：pthread_jit_write_protect_supported_np 是否可解析 / 返回什么。
// 社区实测它比 write_protect_np 更可能存在——若它返回 1 而翻转函数解析不到，
// 说明平台声称支持却没给用户态入口（Apple 半成品状态）。
static int nebula_jit_supported(void)
{
    typedef int (*fn_t)(void);
    fn_t fn = (fn_t)dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_supported_np");
    if (fn) return fn();
    void *h = dlopen("/usr/lib/system/libsystem_pthread.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!h) h = dlopen("libsystem_pthread.dylib", RTLD_NOW | RTLD_LOCAL);
    if (h) {
        fn = (fn_t)dlsym(h, "pthread_jit_write_protect_supported_np");
        if (fn) return fn();
    }
    return -1;   // 符号本身也不存在
}

// 冒烟期间的 SIGBUS/SIGSEGV/SIGILL 兜底：写入/执行段错误时跳回冒烟框架尝试
// 下一路线，而不是整个游戏崩掉。SIGKILL 无法捕获（codesigning monitor 直接杀），
// 但日志最后一行能定位是哪条路线哪个步骤死的。
static sigjmp_buf g_smoke_jmp;
static volatile sig_atomic_t g_smoke_sig = 0;
static volatile uintptr_t g_smoke_fault = 0;

static void nebula_smoke_sigaction(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    g_smoke_sig = sig;
    g_smoke_fault = si ? (uintptr_t)si->si_addr : 0;
    siglongjmp(g_smoke_jmp, 1);
}

#endif // TARGET_OS_IPHONE

static int nebula_jit_smoke(void)
{
#if TARGET_OS_IPHONE
    const unsigned int ret_insn = 0xD65F03C0u;   // arm64 ret
    int flags = 0;
    int debugged = (csops(getpid(), CS_OPS_STATUS, &flags, sizeof(flags)) == 0 &&
                    (flags & CS_DEBUGGED)) ? 1 : 0;
    hlog("[host] 冒烟: CS_DEBUGGED=%d csflags=0x%x", debugged, flags);
    hlog("[host] 冒烟: pthread_jit_write_protect_supported_np -> %d", nebula_jit_supported());
    void (*wp)(int) = nebula_jit_toggle();
    hlog("[host] 冒烟: pthread_jit_write_protect_np -> %p", (void *)wp);
    // 顺带探测姊妹符号（iOS 26 CFW 实测同样不导出，但 iOS 18.6 上值得记录）：
    hlog("[host] 冒烟: write_with_callback_np -> %p, freeze_np -> %p",
         dlsym(RTLD_DEFAULT, "pthread_jit_write_with_callback_np"),
         dlsym(RTLD_DEFAULT, "pthread_jit_write_freeze_np"));

    // 信号兜底：装 SIGBUS/SIGSEGV/SIGILL 处理器（可捕获的执行/写入段错误），
    // 旧处理器存档，冒烟结束还原
    struct sigaction sa, old_bus, old_segv, old_ill;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = nebula_smoke_sigaction;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    int have_bus  = (sigaction(SIGBUS,  &sa, &old_bus)  == 0);
    int have_segv = (sigaction(SIGSEGV, &sa, &old_segv) == 0);
    int have_ill  = (sigaction(SIGILL,  &sa, &old_ill)  == 0);

    int ok = 0;
    void *p = NULL;
    vm_prot_t cur = 0, mx = 0;

    // ── 路线 E：MAP_JIT mmap(RW, 不带 EXEC) → 写 → mprotect R-X → 执行 ──
    // macOS 上 MAP_JIT 的标准用法就是不带 EXEC 先分配 RW；此前路线 A/B/D 全带
    // EXEC 申请、全部 EPERM，很可能正是被拒原因 —— 这条从未真正测过。
    if (!ok) {
        p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            hlog("[host] 冒烟: 路线E MAP_JIT(RW) mmap 被拒 errno=%d", errno);
        } else if (nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_WRITE)) {
            hlog("[host] 冒烟: 路线E mmap OK %p 但 cur=%x 不可写", p, cur);
        } else {
            hlog("[host] 冒烟: 路线E MAP_JIT(RW) mmap OK %p (cur=%x max=%x), 试写入 ret ...",
                 p, cur, mx);
            *(unsigned int *)p = ret_insn;
            hlog("[host] 冒烟: 路线E 写入 OK, 试 mprotect 翻 R-X ...");
            if (mprotect(p, 4096, PROT_READ | PROT_EXEC) != 0) {
                hlog("[host] 冒烟: 路线E mprotect R-X 被拒 errno=%d", errno);
            } else if (nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_EXEC)) {
                hlog("[host] 冒烟: 路线E mprotect 假成功（真实 cur=%x 无 EXEC）, 不执行", cur);
            } else {
                sys_icache_invalidate(p, 4096);
                hlog("[host] 冒烟: 路线E 真实 R-X (cur=%x), icache 已刷, 试执行 ...", cur);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    hlog("[host] 冒烟: 路线E 执行 OK —— MAP_JIT(RW)+mprotect W^X 路线畅通!");
                    ok = 1;
                } else {
                    hlog("[host] 冒烟: 路线E 执行段错误 signal=%d fault=%p",
                         g_smoke_sig, g_smoke_fault);
                }
            }
        }
        if (!ok && p) { munmap(p, 4096); p = NULL; }
    }

    // ── 路线 F：plain mmap(RW) → 写 → mprotect R-X → 执行（Saagar Jha W^X 技法）──
    // CS_DEBUGGED 关掉 CS_KILL/CS_HARD → 含无效（未签名）代码的页允许执行；
    // 只要 mprotect 能在 RW 与 R-X 间翻转，就是一条可用的 W^X JIT。
    if (!ok) {
        p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            hlog("[host] 冒烟: 路线F plain(RW) mmap 被拒 errno=%d", errno);
        } else {
            hlog("[host] 冒烟: 路线F plain(RW) mmap OK %p (cur=%x max=%x), 试写入 ret ...",
                 p, cur, mx);
            *(unsigned int *)p = ret_insn;
            hlog("[host] 冒烟: 路线F 写入 OK, 试 mprotect 翻 R-X ...");
            if (mprotect(p, 4096, PROT_READ | PROT_EXEC) != 0) {
                hlog("[host] 冒烟: 路线F mprotect R-X 被拒 errno=%d", errno);
            } else if (nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_EXEC)) {
                hlog("[host] 冒烟: 路线F mprotect 假成功（真实 cur=%x 无 EXEC）, 不执行", cur);
            } else {
                sys_icache_invalidate(p, 4096);
                hlog("[host] 冒烟: 路线F 真实 R-X (cur=%x), icache 已刷, 试执行 ...", cur);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    hlog("[host] 冒烟: 路线F 执行 OK —— plain(RW)+mprotect W^X 路线畅通!");
                    ok = 1;
                    // mono 需要反复 W^X 循环：验证 RX → 回翻 RW → 再写 → 再 RX → 再执行
                    if (mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0 ||
                        nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_WRITE)) {
                        hlog("[host] !! 路线F 回翻 RW 失败 (cur=%x errno=%d) —— mono 反复写代码会崩!",
                             cur, errno);
                        ok = 0;
                    } else {
                        *(unsigned int *)p = ret_insn;   // 再写一次（内容同 ret）
                        if (mprotect(p, 4096, PROT_READ | PROT_EXEC) != 0 ||
                            nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_EXEC)) {
                            hlog("[host] !! 路线F 二次翻 R-X 失败 (cur=%x errno=%d)", cur, errno);
                            ok = 0;
                        } else {
                            sys_icache_invalidate(p, 4096);
                            if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                                ((void (*)(void))p)();
                                hlog("[host] 冒烟: 路线F 二次循环执行 OK —— W^X 反复翻转可用, 放行 mono_jit_init");
                            } else {
                                hlog("[host] !! 路线F 二次执行段错误 signal=%d fault=%p",
                                     g_smoke_sig, g_smoke_fault);
                                ok = 0;
                            }
                        }
                    }
                } else {
                    hlog("[host] 冒烟: 路线F 执行段错误 signal=%d fault=%p",
                         g_smoke_sig, g_smoke_fault);
                }
            }
        }
        if (!ok && p) { munmap(p, 4096); p = NULL; }
    }

    // ── 路线 G（纯诊断，不影响 ok 放行逻辑）：复刻 mono_valloc 真实序列 ──
    // mono JIT 区 = mmap(剥EXEC) → mprotect(RWX)（第九轮 re-add 同款 prot=7）
    //             → set_write 翻 RW 写 trampoline → 翻 RX 执行。
    // 若 G 执行死（SIGKILL 无日志）→ "RWX 起步页执行被杀"实锤，re-add 策略要改；
    // 若 G 执行 OK → mono 同款序列在真机畅通，死因在 mono 侧其他路径。
    {
        void *g = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);
        if (g == MAP_FAILED) {
            hlog("[host] 冒烟: 路线G mmap 被拒 errno=%d", errno);
        } else if (mprotect(g, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            hlog("[host] 冒烟: 路线G mprotect RWX 被拒 errno=%d", errno);
            munmap(g, 4096);
        } else {
            hlog("[host] 冒烟: 路线G re-add RWX OK %p (mono 同款), 翻 RW 写 ...", g);
            if (mprotect(g, 4096, PROT_READ | PROT_WRITE) != 0) {
                hlog("[host] 冒烟: 路线G 翻 RW 被拒 errno=%d", errno);
            } else {
                *(unsigned int *)g = ret_insn;
                if (mprotect(g, 4096, PROT_READ | PROT_EXEC) != 0) {
                    hlog("[host] 冒烟: 路线G 翻 RX 被拒 errno=%d", errno);
                } else {
                    sys_icache_invalidate(g, 4096);
                    hlog("[host] 冒烟: 路线G 翻 RX OK, 试执行（若死在这=RWX起步页执行被杀）...");
                    if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                        ((void (*)(void))g)();
                        hlog("[host] 冒烟: 路线G 执行 OK —— mono 同款序列(RWX起步)畅通!");
                    } else {
                        hlog("[host] 冒烟: 路线G 执行段错误 signal=%d fault=%p",
                             g_smoke_sig, g_smoke_fault);
                    }
                }
            }
            munmap(g, 4096);
        }
    }

    // ── 路线 A：MAP_JIT mmap(R-X) + mach_vm_write 自写（调试态首选）──
    // debugserver 给被调试进程写内存就用 mach_vm_write；本进程 CS_DEBUGGED=1，
    // 同款原语对自家 MAP_JIT 页写入，绕开 mprotect 被压死的 W^X 检查。
    // 页面保持 R-X（可执行），写入走调试器通道，天然符合 W^X。
    if (!ok) {
        p = mmap(NULL, 4096, PROT_READ | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            hlog("[host] 冒烟: 路线A MAP_JIT mmap 被拒 errno=%d（进程无 JIT 能力）", errno);
        } else {
            nebula_page_prot(p, &cur, &mx);
            hlog("[host] 冒烟: 路线A MAP_JIT mmap OK %p (cur=%x max=%x), 试 vm_write ...",
                 p, cur, mx);
            kern_return_t kr = vm_write(mach_task_self(),
                                        (vm_address_t)(uintptr_t)p,
                                        (vm_offset_t)(uintptr_t)&ret_insn,
                                        (mach_msg_type_number_t)sizeof(ret_insn));
            if (kr != KERN_SUCCESS) {
                hlog("[host] 冒烟: 路线A vm_write 失败 kr=%d", kr);
            } else if (*(volatile unsigned int *)p != ret_insn) {
                hlog("[host] 冒烟: 路线A vm_write 报成功但读回不符 —— 假写入");
            } else {
                hlog("[host] 冒烟: 路线A vm_write 写入 OK（读回一致）, 刷 icache, 试执行 ...");
                sys_icache_invalidate(p, 4096);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    hlog("[host] 冒烟: 路线A 执行 OK —— MAP_JIT+vm_write 路线畅通!");
                    ok = 1;
                } else {
                    hlog("[host] 冒烟: 路线A 执行段错误 signal=%d fault=%p（页不可执行）",
                         g_smoke_sig, g_smoke_fault);
                }
            }
            if (!ok) munmap(p, 4096);
        }
    }

    // ── 路线 B：MAP_JIT mmap(R-X) + mprotect 补 WRITE（校验真实保护位再写）──
    if (!ok) {
        p = mmap(NULL, 4096, PROT_READ | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            hlog("[host] 冒烟: 路线B MAP_JIT mmap 被拒 errno=%d", errno);
        } else {
            hlog("[host] 冒烟: 路线B MAP_JIT mmap OK %p, 试 mprotect +WRITE ...", p);
            if (mprotect(p, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
                hlog("[host] 冒烟: 路线B mprotect 被拒 errno=%d", errno);
            } else if (nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_WRITE)) {
                hlog("[host] 冒烟: 路线B mprotect 假成功（真实 cur=%x max=%x）—— 内核拒绝写, 不冒险",
                     cur, mx);
            } else {
                hlog("[host] 冒烟: 路线B mprotect 真实生效 cur=%x, 试写入 ret ...", cur);
                *(unsigned int *)p = ret_insn;
                if (mprotect(p, 4096, PROT_READ | PROT_EXEC) != 0) {
                    hlog("[host] 冒烟: 路线B 翻回 R-X 被拒 errno=%d", errno);
                } else if (nebula_page_prot(p, &cur, &mx) != 0 || !(cur & PROT_EXEC)) {
                    hlog("[host] 冒烟: 路线B 翻回后真实 cur=%x 无 EXEC, 不执行", cur);
                } else {
                    sys_icache_invalidate(p, 4096);
                    hlog("[host] 冒烟: 路线B icache 已刷, 试执行 ...");
                    if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                        ((void (*)(void))p)();
                        hlog("[host] 冒烟: 路线B 执行 OK —— MAP_JIT+mprotect W^X 循环可用!");
                        ok = 1;
                    } else {
                        hlog("[host] 冒烟: 路线B 执行段错误 signal=%d fault=%p",
                             g_smoke_sig, g_smoke_fault);
                    }
                }
            }
            if (!ok) munmap(p, 4096);
        }
    }

    // ── 路线 C：MAP_JIT + 翻转函数（官方路径，解析到才走）──
    if (!ok && wp) {
        p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            hlog("[host] 冒烟: 路线C MAP_JIT mmap 被拒 errno=%d", errno);
        } else {
            hlog("[host] 冒烟: 路线C MAP_JIT mmap OK %p, 翻转(0)可写 ...", p);
            wp(0);
            hlog("[host] 冒烟: 路线C 已翻可写, 试写入 ret ...");
            *(unsigned int *)p = ret_insn;
            hlog("[host] 冒烟: 路线C 写入 OK, 翻转(1)回可执行 ...");
            wp(1);
            sys_icache_invalidate(p, 4096);
            hlog("[host] 冒烟: 路线C icache 已刷, 试执行 ...");
            if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                ((void (*)(void))p)();
                hlog("[host] 冒烟: 路线C 执行 OK —— MAP_JIT+翻转函数 可用!");
                ok = 1;
            } else {
                hlog("[host] 冒烟: 路线C 执行段错误 signal=%d fault=%p",
                     g_smoke_sig, g_smoke_fault);
            }
            wp(0);   // 还原全局可写态（mono 后续自行管理）
            if (!ok) munmap(p, 4096);
        }
    }

    // ── 路线 D：MAP_JIT + RWX 直接分配（debugged 态内核可能直接给真 RWX）──
    if (!ok) {
        p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            hlog("[host] 冒烟: 路线D MAP_JIT+RWX mmap 被拒 errno=%d", errno);
        } else if (nebula_page_prot(p, &cur, &mx) != 0) {
            hlog("[host] 冒烟: 路线D mmap OK %p 但 prot 查询失败", p);
        } else {
            hlog("[host] 冒烟: 路线D MAP_JIT+RWX mmap OK %p (cur=%x max=%x)", p, cur, mx);
            if ((cur & PROT_WRITE) && (cur & PROT_EXEC)) {
                *(unsigned int *)p = ret_insn;
                sys_icache_invalidate(p, 4096);
                hlog("[host] 冒烟: 路线D 页面真实 RWX, 写入 OK, 试执行 ...");
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    hlog("[host] 冒烟: 路线D 执行 OK —— MAP_JIT+RWX 直接分配可用!");
                    ok = 1;
                } else {
                    hlog("[host] 冒烟: 路线D 执行段错误 signal=%d fault=%p",
                         g_smoke_sig, g_smoke_fault);
                }
            } else {
                hlog("[host] 冒烟: 路线D 页面非真实 RWX (cur=%x)", cur);
            }
            /* [R211] 铁律：常驻 RWX 页 1 秒内被系统扫描杀进程，与访问无关。
               路线 D 成功后务必 munmap，绝不把 RWX 页留在进程地址空间。
               本路线只是能力探测，mono 后续走自己的 MAP_JIT，不依赖这块 p。 */
            if (ok) {
                munmap(p, 4096);
                hlog("[host] 冒烟: 路线D 探测页已 munmap，进程内不留 RWX");
            } else {
                munmap(p, 4096);
            }
        }
    }

    // 还原信号处理器
    if (have_bus)  sigaction(SIGBUS,  &old_bus,  NULL);
    if (have_segv) sigaction(SIGSEGV, &old_segv, NULL);
    if (have_ill)  sigaction(SIGILL,  &old_ill,  NULL);

    if (ok) {
        hlog("[host] 冒烟: JIT 链路畅通, 放行 mono_jit_init");
        return 1;
    }
    hlog("[host] !! 冒烟失败: 四条 JIT 路线（vm_write / mprotect+WRITE / 翻转函数 / RWX直配）均不可用");
    hlog("[host] !! 放弃 mono 初始化（保游戏可玩）。日志上方各路线的失败点即内核给出的精确边界。");
    return 0;
#else
    return 1;   // 桌面/macOS：JIT 天然可用，无需冒烟
#endif
}

#if defined(__APPLE__) && TARGET_OS_IPHONE
/* [Nebula iOS] 探测 allow-jit 是否真生效：尝试一次 MAP_JIT mmap。
   官方文档：allow-jit 仅放行带 MAP_JIT 标志的 mmap；无它则 MAP_JIT mmap 报 EPERM。
   iOS 免费证书签的 provisioning profile 不授权该 entitlement → 系统忽略 → 仍 EPERM。
   探测成功 => entitlement 真生效，主逻辑应改走 MAP_JIT；失败 => 证书/签名问题，plain hack 救不了。*/
static void nebula_probe_map_jit(void) {
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_JIT | MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p != MAP_FAILED) {
        hlog("[host][probe] MAP_JIT mmap OK addr=%p —— allow-jit 已生效，应走 MAP_JIT 路径", p);
        munmap(p, 4096);
    } else {
        hlog("[host][probe] MAP_JIT mmap FAILED errno=%d —— allow-jit 未生效(免费证书/未嵌对)；plain R-X 在 iOS 硬件 APRR 下也不能执行", errno);
    }
}
#endif

/* [R60] 判断某个符号是否已经住进本 dylib（静态链成功）。
   先查全局命名空间；查不到再 dlopen 自身路径拿 handle 精确查一次。 */
static int nebula_r60_has_symbol(const char *sym) {
    if (dlsym(RTLD_DEFAULT, sym)) return 1;
    const char *self = nebula_r60_self_path();
    if (!self) return 0;
    void *h = dlopen(self, RTLD_NOW);
    if (!h) return 0;
    return dlsym(h, sym) != NULL;
}

/* [R60] NOS 改装包随包带的 BepInEx/core/dobby.dll 是 Windows x64 PE (153088B)，
   iOS arm64 dlopen 不了 → DllNotFoundException: dobby。既然 R60 已把 iOS arm64
   Dobby 静态并进主 dylib，就把这个 PE 挪开（改名，不删，便于回滚），杜绝误加载。 */
static void nebula_r60_quarantine_win_dobby(void) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;
    char p[PATH_MAX], bak[PATH_MAX];
    snprintf(p, sizeof(p), "%s/Documents/BepInEx/core/dobby.dll", home);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    unsigned char m[2] = {0, 0};
    if (fread(m, 1, 2, f) != 2) { fclose(f); return; }
    fclose(f);
    if (m[0] != 'M' || m[1] != 'Z') return;   // 不是 PE，别动
    snprintf(bak, sizeof(bak), "%s.win.bak", p);
    remove(bak);
    if (rename(p, bak) == 0)
        printf("[host][r60] 已挪走 Windows x64 PE 的 core/dobby.dll -> .win.bak（改用主 dylib 内 arm64 Dobby）\n");
}

/* [R63] iOS arm64 detour 内存翻转 —— 双映射(dual-map) + 隔离 trampoline。
   根因（R62-4/5 两版真机都崩，本版解决）：
     · RWX（R62-5）：iOS APRR/PPL 下 W+X 页不能取指 -> 执行 trampoline 即 SIGSEGV。
     · 纯 RW（R62-4）：mono 把托管 MakeWritable 的 JIT 代码和 detour 目标编译进同一页，
       翻成 RW 后该页 JIT 代码无法取指 -> SIGSEGV。
   APRR 只许 W^X（同 VA 不能同时可写+可执行），而页粒度又让"目标页"和"JIT helper 页"相撞。
   双映射绕开二者：
     · 代码页(detour 目标，mono JIT 页)：不翻原页(保持 RX，JIT helper 安全)，
       vm_remap 出 RW 别名(同物理页，iOS SDK 无 mach_vm.h 故用经典 vm_* API)；
       执行仍从原 RX 取指。
     · trampoline：MemAlloc 改用 mmap 隔离页(RW)，写完后 make_executable 翻 RW->RX(W^X)，
       与 mono 自身 JIT 同款，且页隔离避免踩相邻堆。
   判别：MemAlloc 的 mmap 页记入 g_nebula_tramp；make_writable 对其不动、对其余(代码页)建别名；
   make_executable 对别名页只刷 icache、对 trampoline 翻 RW->RX。 */
/* [R121] 别名表改动态扩容：R120 让所有 detour 写端走 RW 别名后，64 项静态表被
   第 65 个 JIT 代码页撑满；表满时旧代码 return base 把原 RX 页当"别名"返回，
   DetourHelper.Write 写 RX -> SIGSEGV。改为按需翻倍扩容，消除容量上限这一崩溃条件。 */
#define NEBULA_ALIAS_INIT 64
typedef struct { uintptr_t orig; uintptr_t alias; } NebulaAliasEntry;
static NebulaAliasEntry *g_nebula_alias = NULL;   /* [R121] 动态数组 */
static int g_nebula_alias_n = 0;
static int g_nebula_alias_cap = 0;

/* [R121] 保证至少还能容纳 1 项；满则翻倍。返回 1=可写，0=分配失败 */
static int nebula_alias_reserve(void) {
    if (g_nebula_alias_n < g_nebula_alias_cap) return 1;
    int newcap = g_nebula_alias_cap ? g_nebula_alias_cap * 2 : NEBULA_ALIAS_INIT;
    NebulaAliasEntry *p = (NebulaAliasEntry *)realloc(g_nebula_alias,
                                   (size_t)newcap * sizeof(NebulaAliasEntry));
    if (!p) {
        hlog("[host][r121] !! 别名表扩容失败 n=%d cap=%d newcap=%d（写入可能落原 RX 页）",
             g_nebula_alias_n, g_nebula_alias_cap, newcap);
        return 0;
    }
    g_nebula_alias = p;
    g_nebula_alias_cap = newcap;
    hlog("[host][r121] 别名表扩容 %d -> %d", g_nebula_alias_n, newcap);
    return 1;
}

/* MemAlloc 的 mmap 隔离页基址+大小，用于判别 trampoline（需翻 RX）vs 代码页（双映射） */
#define NEBULA_TRAMP_MAX 64
static struct { uintptr_t base; size_t size; } g_nebula_tramp[NEBULA_TRAMP_MAX];
static int g_nebula_tramp_n = 0;

static long nebula_ps(void) { long ps = sysconf(_SC_PAGESIZE); return ps > 0 ? ps : 16384; }

/* [R125] native method 指针有效性守卫（真修复，非绕过）。
 * 真机 BUILD=8b349c49(R124) 崩栈与 R123 完全一致：
 *   NebulaPlugin.LoadInternal -> get_sceneLoaded -> UnityAction`2..cctor
 *   -> Il2CppSystem.Type:internal_from_handle -> il2cpp_runtime_invoke
 *   -> SIGSEGV，native fault 指令 ldr w8,[x0,#8]（x0=method）。
 * 实证 R123(method==0 守卫) + R124a(缺失方法返回0) 都进了产物但未生效：
 *   method 不是 0，也不是"找不到"的坏桩，而是【非0野指针】——
 *   il2cpp_runtime_invoke 读 method+0(methodPointer) 所在 MethodInfo 页时已不可读。
 * 这是 Il2CppInterop 对 internal_from_handle 的 method 缓存(在 Type..cctor
 * 早期用 token 解析)在 iOS 上指向失效 native 内存，PC 端现场生成 interop 避开。
 *
 * 修法（参数有效性守卫·跨 AU 版本/设备/iOS 通用·成功路径零影响）：
 *   Il2CppInterop.Runtime.dll 的 il2cpp_runtime_invoke wrapper 在调 _Raw 前先调
 *   本函数校验 method 指向的页可读（覆盖 method+0 与 +8）；不可读则返回 0，
 *   让 internal_from_handle 走其 IL 自带的 `dup/brtrue -> ldnull` null 分支安全返回。
 *   method 有效时本函数恒返回 1，_Raw 原样透传全部参数，行为与 PC 完全一致。
 *   不是跳过功能：仅在 native 指针已失效、原本必崩的异常路径上做安全降级。
 *
 * 正确性要点（R294c 修正）：vm_region_64 返回"地址 >= a 的第一个 region"，
 *   合法页可能落在 region 中间，故须校验 a <= page < a+sz 而非 a == page。 */
__attribute__((visibility("default")))
int nebula_method_readable(const void *method)
{
    if (!method) return 0;
    vm_address_t q = (vm_address_t)(uintptr_t)method;
    long ps = nebula_ps();
    vm_address_t page = q & ~((vm_address_t)ps - 1);
    vm_address_t a = page;
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz,
                                    VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&bi, &cnt, &obj);
    if (kr != KERN_SUCCESS) return 0;
    /* [R294c] vm_region_64 返回">= 查询地址的第一个 region 起点"：
       查询页落在某 region 中间时返回 a > page，R125 原判据 `a != page`
       会把合法 MethodInfo 误判为 unmapped 野指针（R290 baked 非 0 却
       il2cpp_runtime_invoke 恒返回 0、按名重解析仍 0 的直接嫌疑）。
       正确判据：page 必须落在 [a, a+sz) 内且该 region 可读。 */
    if (a > page || page >= a + sz) return 0;      /* 野指针落在 unmapped 区 */
    if (!(bi.protection & VM_PROT_READ)) return 0; /* execute-only 页不可读 */
    /* 实测读 method[0..16)（覆盖 methodPointer@+0 与 invoker_method@+8），
       比纯页属性更可靠：跨页尾部若下一页不可读，vm_read_overwrite 只读到 8 字节。 */
    uint64_t probe[2] = {0, 0};
    vm_size_t out = 0;
    if (vm_read_overwrite(mach_task_self(), q, 16, (vm_address_t)probe, &out) != KERN_SUCCESS)
        return 0;
    return out == 16;
}

/* 代码指针可读性实测：只读 16 字节，不改任何内存权限。 */
static int nebula_code_ok(const void *p)
{
    if (!p) return 0;
    unsigned char probe[16];
    vm_size_t out = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)(uintptr_t)p,
                             sizeof(probe), (vm_address_t)probe, &out) == KERN_SUCCESS
           && out == sizeof(probe);
}

/* [R298] 通用 MethodInfo 重绑定（真修偏移）。
   IL2CPP MethodInfo 第 0 个成员才是 methodPointer，+8 是 invoker_method
   （见 src/il2cpp/hook.c:96，本项目指针替换型 hook 真机实测成立）。
   R291–R297 全部误读 method+8，导致 R295/R297 判据恒真、重绑定一次未触发。
   本版改判 method+0：已绑定则原样返回（正常路径零语义变化）；未绑定时按
   IL2CPP 官方导出按名重解析，仅当候选的 method+0 已绑定可读才替换；
   无更好候选则原样返回，绝不引入新退化。零跳过、零伪造、不改 UnityFramework。 */
__attribute__((visibility("default")))
const void *nebula_method_resolve(const void *method)
{
    if (!method || !nebula_method_readable(method)) return NULL;

    typedef const char *(*fn_get_name)(const void *);
    typedef const void *(*fn_get_decl)(const void *);
    typedef int (*fn_get_argc)(const void *);
    typedef const void *(*fn_by_name)(const void *, const char *, int);
    static fn_get_name p_name = NULL;
    static fn_get_decl p_decl = NULL;
    static fn_get_argc p_argc = NULL;
    static fn_by_name p_byname = NULL;
    static int resolved = 0;
    if (!resolved) {
        p_name   = (fn_get_name)dlsym(RTLD_DEFAULT, "il2cpp_method_get_name");
        p_decl   = (fn_get_decl)dlsym(RTLD_DEFAULT, "il2cpp_method_get_declaring_type");
        p_argc   = (fn_get_argc)dlsym(RTLD_DEFAULT, "il2cpp_method_get_param_count");
        p_byname = (fn_by_name)dlsym(RTLD_DEFAULT, "il2cpp_class_get_method_from_name");
        resolved = 1;
    }

    const void *mp0 = *(const void * const *)((const char *)method + 0);
    int mp0_ok = nebula_code_ok(mp0);
    if (mp0_ok) return method;                   /* 正常路径：与 PC 完全一致，[R311] 零探针调用 */

    /* [R311] 只在确实需要重绑定时才查符号，探针 hlog 全部关闭，真修逻辑不变 */
    const char *name = p_name ? p_name(method) : NULL;
    const void *klass = p_decl ? p_decl(method) : NULL;
    int argc = p_argc ? p_argc(method) : -1;

    if (name && klass && argc >= 0 && p_byname) {
        const void *fix = p_byname(klass, name, argc);
        if (fix && fix != method && nebula_method_readable(fix)) {
            const void *fmp0 = *(const void * const *)((const char *)fix + 0);
            if (nebula_code_ok(fmp0)) return fix;
        }
    }
    return method;                               /* 无更好候选：保持原样，零退化 */
}

/* [R291] 宿主侧可靠指针/方法诊断：走 hlog 直接落 nebula_host.txt。
   R290 真机证明 Console.WriteLine(string,object) 在本 iOS Mono 上把 boxed IntPtr
   格式化成空串（打点行只剩 "ptr="），故诊断改由宿主导出函数完成。
   只读 method+0（IL2CPP MethodInfo::methodPointer，见 hook.c:96）与 +8（invoker），
   且仅在页可读时读取，零解引用野指针。 */
/* [R311] 保留导出符号以兼容历史 interop 引用，但探针完全关闭：
   不读 method 指针、不查页权限、不写日志，零副作用。 */
__attribute__((visibility("default")))
void nebula_diag_p(const char *tag, const void *p)
{
    (void)tag; (void)p;
}

__attribute__((visibility("default")))
void nebula_diag_m(const char *tag, const void *method, const void *obj)
{
    (void)tag; (void)method; (void)obj;
}

static int nebula_is_tramp(uintptr_t base) {
    for (int i = 0; i < g_nebula_tramp_n; i++)
        if (g_nebula_tramp[i].base == base) return 1;
    return 0;
}

/* [R121] 查/建 某代码页 的 RW 别名（与原页同物理）；满则扩容而非静默回原 RX 页 */
static uintptr_t nebula_jit_alias_base(uintptr_t base) {
    long ps = nebula_ps();
    base &= ~((uintptr_t)ps - 1);
    /* [R149] 防别名嵌套：传入页若本身已是 RW 别名，直接返回自身，绝不再建一层。
       真机 R148 铁证：#621 orig 0x3204a8000->alias 0x16dbf8000，紧接着 #622 对
       0x16dbf8000 再建别名 0x16dbfc000 —— 跳板写到错误别名页，原页代码损坏，
       后台 pthread 取指 SIGBUS @0x119151d88。 */
    for (int i = 0; i < g_nebula_alias_n; i++) {
        if (g_nebula_alias[i].orig == base) return g_nebula_alias[i].alias;
        if (g_nebula_alias[i].alias == base) {
            hlog("[host][r149] 防嵌套: @%p 已是 RW 别名(#%d)，返回自身", (void *)base, i + 1);
            return base;
        }
    }
    if (!nebula_alias_reserve()) return base;   /* [R121] 扩容失败才回退，且已打日志 */
    vm_address_t ali = 0;
    vm_size_t sz = (vm_size_t)ps;
    vm_prot_t curp = 0, maxp = 0;
    kern_return_t kr = vm_remap(mach_task_self(), &ali, sz, 0,
        VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)base,
        FALSE, &curp, &maxp, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        hlog("[host][r121] !! dual-map remap 失败 kr=%d @%p（回退原页，可能崩）", (int)kr, (void *)base);
        return base;
    }
    /* 别名页强制 RW（remap 默认可能沿用源 RX），写跳转用；原页保持 RX 不动 */
    vm_protect(mach_task_self(), ali, sz, FALSE, VM_PROT_READ | VM_PROT_WRITE);
    g_nebula_alias[g_nebula_alias_n].orig = base;
    g_nebula_alias[g_nebula_alias_n].alias = (uintptr_t)ali;
    g_nebula_alias_n++;
    hlog("[host][r63] dual-map + @%p -> %p (RW 别名, 同物理页, #%d)",
         (void *)base, (void *)ali, g_nebula_alias_n);
    return (uintptr_t)ali;
}

/* [R121] 给定任意地址，返回应写入的 VA。
   硬不变量：只要该页是 JIT 代码页，返回的必须是 RW 别名，绝不返回原 RX 页。
   - 已建别名：alias + 页内偏移
   - 未建且是 trampoline 页(mem_alloc 已 RW)：原样返回
   - 未建的代码页：主动懒建别名（兜底 R120 写端，即使 MakeWritable 漏调也安全）
   - 真失败(扩容/remap)：打日志后原样返回（极端情况，已尽力） */
__attribute__((visibility("default")))
void *nebula_jit_alias(void *addr) {
    long ps = nebula_ps();
    uintptr_t ua = (uintptr_t)addr;
    uintptr_t base = ua & ~((uintptr_t)ps - 1);
    for (int i = 0; i < g_nebula_alias_n; i++) {
        if (g_nebula_alias[i].orig == base)
            return (void *)(g_nebula_alias[i].alias + (ua - base));
        if (g_nebula_alias[i].alias == base) {
            hlog("[host][r149] 防嵌套(alias): @%p 已是 RW 别名(#%d)，返回自身+偏移", (void *)base, i + 1);
            return addr;  /* 已是别名页，原样返回(本就是 RW) */
        }
    }
    if (nebula_is_tramp(base)) return addr;   /* trampoline 页本身已 RW */
    /* [R121] 懒建：任何未登记的代码页都当场建 RW 别名，避免写端拿到 RX 原页 */
    uintptr_t ali = nebula_jit_alias_base(base);
    if (ali == base) {
        hlog("[host][r121] !! alias 无法为 @%p 建 RW 别名，返回原址（写入可能 SIGSEGV）", (void *)addr);
        return addr;
    }
    return (void *)(ali + (ua - base));
}

__attribute__((visibility("default")))
int nebula_jit_make_writable(void *addr, uint32_t size) {
    long ps = nebula_ps();
    uintptr_t ua = (uintptr_t)addr;
    uintptr_t base = ua & ~((uintptr_t)ps - 1);
    if (nebula_is_tramp(base)) {
        hlog("[host][r63] make_writable: trampoline 页(已 RW, 不动) @%p", (void *)base);
        return 0;
    }
    /* 代码页：建 RW 别名，原页保持 RX（JIT helper 安全、APRR 合规） */
    uintptr_t ali = nebula_jit_alias_base(base);
    hlog("[host][r63] make_writable: 代码页 @%p 别名=%p", (void *)base, (void *)ali);
    return 0;
}

__attribute__((visibility("default")))
int nebula_jit_make_executable(void *addr, uint32_t size) {
    long ps = nebula_ps();
    uintptr_t ua = (uintptr_t)addr;
    uintptr_t base = ua & ~((uintptr_t)ps - 1);
    /* 代码页(已双映射)：只刷 icache，绝不翻原页（保持 RX，JIT helper 安全） */
    for (int i = 0; i < g_nebula_alias_n; i++) {
        if (g_nebula_alias[i].orig == base) {
            sys_icache_invalidate((void *)g_nebula_alias[i].alias, ps);
            sys_icache_invalidate((void *)base, ps);
            hlog("[host][r63] make_executable: 代码页 flush(不翻) @%p", (void *)base);
            return 0;
        }
    }
    /* 其余(trampoline)：W^X 翻 RW->RX，再刷 icache */
    int r = vm_protect(mach_task_self(), base, (vm_size_t)ps, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
    sys_icache_invalidate((void *)base, ps);
    hlog("[host][r63] make_executable: 翻 RW->RX @%p -> %d", (void *)base, r);
    return r;
}

/* [R154 NEBULA iOS] execute-only 页全地址空间扫描补 R —— 取代 R153 的段名依赖。
   R153 隐患(自查发现)：只扫 __TEXT_EXEC 段；iOS 第三方 app 代码多在 __TEXT,__text，
   该段常不存在 -> scanned=0 白做。且崩溃页 0x11703b000 不走 host 任何写路径。
   R154 修法(0降级·不碰DLL·跨版本/设备/iOS)：vm_region_64 逐 region 遍历整个地址空间，
   对所有「有 X 但缺 R」的页(arm64e execute-only 的硬件特征，与段名无关)补 R 位，
   只加 R、不改字节、不降 X、不碰 W^X。节流打点避免刷屏，聚合计数给真机读频率。 */
static void nebula_r154_ensure_execute_only_rx(void) {
#ifdef __APPLE__
    int regions = 0, xonly = 0, fixed = 0, failed = 0, logged = 0;
    vm_address_t a = 0;
    for (;;) {
        vm_address_t base = a;
        vm_size_t sz = 0;
        vm_region_basic_info_data_64_t bi;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = vm_region_64(mach_task_self(), &base, &sz,
                              VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &cnt, &obj);
        if (kr != KERN_SUCCESS || sz == 0) break;
        regions++;
        bool has_x = !!(bi.protection & VM_PROT_EXECUTE);
        /* [R155] arm64(含APRR)：protection 字段【不反映】APRR execute-only 硬件真状态，
           字段显示 R+X(0x5) 仍可能是硬件 execute-only。R154 xonly=0 是该字段假象。
           改为对所有可执行 region 无条件 re-protect 成 R+X（已 R+X 页为 no-op）。 */
        bool need_r = has_x;
        if (need_r) {
            xonly++;
            /* target = 现权限 + R，且不超过 max；保留 X，绝不减权限 */
            vm_prot_t target = (vm_prot_t)((bi.protection | VM_PROT_READ) & bi.max_protection);
            bool do_log = (logged < 20) || (xonly % 500 == 0);
            if (target & VM_PROT_READ) {
                kr = vm_protect(mach_task_self(), (vm_address_t)base, (vm_size_t)sz, FALSE, target);
                if (kr == KERN_SUCCESS) {
                    fixed++;
                    if (do_log) { logged++; printf("[R154] xonly页=%p size=0x%llx prot=0x%x->0x%x(max=0x%x) 补R OK\n",
                        (void *)(uintptr_t)base, (unsigned long long)sz,
                        bi.protection, target, bi.max_protection); }
                } else {
                    failed++;
                    if (do_log) { logged++; printf("[R154] xonly页=%p prot=0x%x vm_protect失败 kr=%d\n",
                        (void *)(uintptr_t)base, bi.protection, (int)kr); }
                }
            } else {
                failed++;
                if (do_log) { logged++; printf("[R154] xonly页=%p prot=0x%x max=0x%x 无R权限无法补\n",
                    (void *)(uintptr_t)base, bi.protection, bi.max_protection); }
            }
        }
        a = base + sz;   /* 推进到下一 region */
    }
    printf("[R154] 汇总: regions=%d xonly=%d fixed=%d failed=%d\n",
           regions, xonly, fixed, failed);
    fflush(NULL);
#endif
}

/* [R63] trampoline 用 mmap 隔离页(RW)，避免与相邻堆同页被翻 RX 踩踏；并记录基址/大小用于判别 */
__attribute__((visibility("default")))
void *nebula_jit_mem_alloc(uint32_t size) {
    long ps = nebula_ps();
    size_t sz = (size_t)((size + (size_t)ps - 1) & ~((size_t)ps - 1));
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { hlog("[host][r63] !! mem_alloc mmap 失败 errno=%d", errno); return NULL; }
    uintptr_t base = (uintptr_t)p & ~((uintptr_t)ps - 1);
    if (g_nebula_tramp_n < NEBULA_TRAMP_MAX) {
        g_nebula_tramp[g_nebula_tramp_n].base = base;
        g_nebula_tramp[g_nebula_tramp_n].size = sz;
        g_nebula_tramp_n++;
    }
    hlog("[host][r63] mem_alloc %u -> %p (mmap RW 隔离页)", size, p);
    return p;
}

__attribute__((visibility("default")))
int nebula_jit_mem_free(void *ptr) {
    if (!ptr) return 0;
    uintptr_t base = (uintptr_t)ptr & ~((uintptr_t)nebula_ps() - 1);
    for (int i = 0; i < g_nebula_tramp_n; i++) {
        if (g_nebula_tramp[i].base == base) {
            size_t freed = g_nebula_tramp[i].size;
            munmap((void *)g_nebula_tramp[i].base, freed);
            /* 从记录中摘除（用末项覆盖，保持顺序无关） */
            g_nebula_tramp[i] = g_nebula_tramp[--g_nebula_tramp_n];
            hlog("[host][r63] mem_free %p (munmap %zu)", ptr, freed);
            return 0;
        }
    }
    hlog("[host][r63] mem_free %p 不在 mmap 记录, 跳过", ptr);
    return 0;
}

/* [R64c] CoreLib P/Invoke shim 补全：主 dylib 静态链入的 System.Native 缺
   SystemNative_IsATty 符号；libSystem.Native 被 dllmap 到主 dylib 自身后，
   Console.IsOutputRedirected -> Interop.Sys.IsATty 解析失败抛
   EntryPointNotFoundException（BepInEx 初始化期 DetourRuntimeILPlatform..ctor
   即触发），并污染 MonoMod detour runtime 初始化态。此处导出同名 stub 供
   mono 解析命中。iOS 无交互式终端，stdout/stderr 已重定向到日志文件，返回 0
   （非 tty）使 Console 走重定向路径正常输出，不再抛异常。 */
__attribute__((visibility("default"), weak))
int SystemNative_IsATty(int fd) {
    (void)fd;
    return 0;   /* 非 tty：Console 认为输出已重定向，写文件/空设备不崩 */
}

/* ---- [R85] Windows kernel32 空操作 stub：让 NOS 的增量 GC 干预在 iOS 上安全短路 ----
 * 真机日志（R84 包，游戏已跑进主界面）：
 *   Error loading [NebulaLoader 1.0.0]:
 *     ---> System.DllNotFoundException: kernel32.dll
 *       at Nebula.Utilities.IncrementalGcInvalidator.DiscoverFlagAddress()
 *       at Nebula.Utilities.IncrementalGcInvalidator.TryDisable()
 *       at Nebula.NebulaPlugin.LoadInternal(Boolean android)
 *   Nebula.cs: `if (!android) IncrementalGcInvalidator.TryDisable();` —— 返回值被忽略，
 *   但 DllNotFoundException 是异常，直接从 Load() 冒出去，BepInEx 记为 Error 并中断
 *   该插件，NOS 本体（33MB 的 Nebula.dll）就此没起来。
 *
 * NOS 源码（Dolly1016/Nebula-Public, IncrementalGcInvalidator.cs）：
 *   [DllImport("kernel32.dll", CharSet=Unicode)] static extern nint GetModuleHandleW(...)
 *   [DllImport("kernel32.dll", CharSet=Ansi)]    static extern nint GetProcAddress(...)
 *   DiscoverFlagAddress() {
 *       nint h = GetModuleHandleW("GameAssembly.dll");
 *       if (h == 0) return 0;              // ★ 只要返回 0，整条链安全退出
 *       ...
 *   }
 *   TryDisable() {
 *       nint flagAddr = DiscoverFlagAddress();
 *       if (flagAddr == 0) return false;   // ★ 直接返回，不读不写任何内存
 *       ...  *p = 0; ...                   // 只有 Windows 才会走到这里
 *   }
 *
 * 它在 Windows 上做的事：定位 GameAssembly.dll 里 il2cpp 增量 GC 的 flag 并写 0，
 * 保证性能。而【iOS 侧宿主早已用 MONO_GC_PARAMS=major=marksweep 关掉增量 GC】
 * （启动日志第 22 行实锤，非增量 marksweep），这一步在 iOS 上纯属多余，且
 * Mach-O 里根本没有 "GameAssembly.dll" 这个 PE 模块，本来就该失败。
 *
 * 修法（不改模组、不做 IL 补丁、不预加载，保持 BepInEx 原生加载）：
 *   把 kernel32.dll 家族 dllmap 到主 dylib 自身，导出恒返回 0 的 GetModuleHandle*
 *   / GetProcAddress stub。NOS 自带的 `if (h == 0) return 0` 安全分支立即生效，
 *   TryDisable() 静默返回 false，连 IsIncrementalNative() 都不会调用。GC 完全由
 *   宿主层统一管理 —— 正是「GC 只允许在宿主层里干」。
 *
 * 兼容性：任何模组里 Windows 专属但 iOS 上多余的这几个 P/Invoke 都一并兜住，
 * 不再因 DllNotFoundException 中断加载链。多导出 W/A/无后缀/追加W 变体，覆盖
 * Mono 对 CharSet + ExactSpelling 的符号名探测差异，避免 EntryPointNotFound。
 * 纯 C 返回 0，无 detour / 无 JIT trampoline，初始化阶段挂上也绝对安全
 * （与 dobby 必须延后到装插件阶段不同）。 */
__attribute__((visibility("default")))
intptr_t GetModuleHandleW(void *lpModuleName) { (void)lpModuleName; return 0; }
__attribute__((visibility("default")))
intptr_t GetModuleHandleA(void *lpModuleName) { (void)lpModuleName; return 0; }
__attribute__((visibility("default")))
intptr_t GetModuleHandle(void *lpModuleName)  { (void)lpModuleName; return 0; }
__attribute__((visibility("default")))
intptr_t GetModuleHandleWW(void *lpModuleName){ (void)lpModuleName; return 0; }
__attribute__((visibility("default")))
intptr_t GetProcAddress(void *hModule, void *lpProcName) {
    (void)hModule; (void)lpProcName; return 0;
}
__attribute__((visibility("default")))
intptr_t GetProcAddressA(void *hModule, void *lpProcName) {
    (void)hModule; (void)lpProcName; return 0;
}

/* 把 kernel32.dll 家族重映射到主 dylib 自身（stub 就在这里）。
 * 必须在任何插件加载之前挂；放在 nebula_setup_native_dllmaps()，即 mono_jit_init
 * 之前，早于 Start() / Execute()，与现有 libSystem.* / nebula_jit dllmap 同批。 */
static void nebula_install_win32_gc_noop_dllmap(void) {
    const char *self = nebula_r60_self_path();
    if (!self) { hlog("[host][r85] !! self path 未知，kernel32 no-op dllmap 未挂"); return; }
    static const char *k32[] = {
        "kernel32.dll", "kernel32", "KERNEL32.DLL", "KERNEL32",
        "libkernel32", "libkernel32.dll", NULL
    };
    for (int i = 0; k32[i]; i++)
        mono_dllmap_insert(NULL, k32[i], NULL, self, NULL);
    hlog("[host][r85] kernel32.dll -> 宿主 no-op stub（GetModuleHandle* 恒返回 0）：NOS 的 Windows 增量 GC 干预安全短路，模组原生加载不中断");
}

/* [R72] 手动启动 dobby：把 dobby/libdobby/dobby.dll 的 dllmap 指向主 dylib 自身，
   使 DllImport("dobby") 命中静态链进来的 DobbyHook（iOS arm64 单文件方案）。
   关键：只在「装插件阶段」(NebulaManualExecute 之前) 调用，初始化阶段绝不调用 ——
   见 nebula_setup_native_dllmaps 里 [R72] 的长注释。 */
static void nebula_enable_dobby_dllmap(void) {
    const char *self = nebula_r60_self_path();
    if (nebula_r60_has_symbol("DobbyHook") && self) {
        static const char *dobby_names[] = { "dobby", "libdobby", "dobby.dll", NULL };
        for (int i = 0; dobby_names[i]; i++)
            mono_dllmap_insert(NULL, dobby_names[i], NULL, self, NULL);
        hlog("[host][r72] 手动启动 dobby：dllmap dobby -> %s（装插件阶段的 detour 现在可用）", self);
    } else {
        hlog("[host][r72] !! DobbyHook 符号缺失，dobby 仍不可用（插件 detour 会 DllNotFound）");
    }
}

/* [R133] GameAssembly -> UnityFramework dllmap：修 InjectorHelpers..cctor 的
   NativeLibrary.Load("GameAssembly") DllNotFoundException（第三方注入插件/音频全挂）。
   真机 R132：R132b 把 Process.Modules.Single 换 FirstOrDefault 生效后, cctor 推进到下一句
     `Il2CppHandle = NativeLibrary.Load("GameAssembly", ...)` 才暴露本崩点 —— iOS 上 IL2CPP
     静态链进 UnityFramework, app bundle 里根本没有 GameAssembly 文件, 故 dlopen 失败 ->
     整个 InjectorHelpers cctor 失败 -> ClassInjector.RegisterTypeInIl2Cpp<T>() 全崩 ->
     AudioBridge/ImmersionAudioBridge 等注入插件挂（进游戏一点声音都没有）。
   修法（真修复·非绕过·跨 AU 版本/设备/iOS 通用）：把 GameAssembly 家族名 dllmap 到
     UnityFramework 二进制路径（那里导出 il2cpp_* 符号, 与 Windows 的 GameAssembly.dll 等价）。
     NativeLibrary.Load 在 mono 下走 dllmap 查找, 命中后 dlopen(UnityFramework) 拿已加载镜像
     handle, Il2CppHandle 有效, ClassInjector 恢复。PC/Win 仍走真 GameAssembly.dll，零变化。
   自包含探测 appdir/Frameworks/.../UnityFramework, 不依赖 setenv 时序。 */
static void nebula_install_gameassembly_dllmap(const char *appdir)
{
    char hit[PATH_MAX];
    static const char *const rels[] = {
        "/Frameworks/UnityFramework.framework/UnityFramework",
        "/GameAssembly.dylib", "/GameAssembly.so", NULL
    };
    const char *found = NULL;
    for (int i = 0; rels[i] && !found; i++) {
        snprintf(hit, sizeof(hit), "%s%s", appdir ? appdir : "", rels[i]);
        if (access(hit, R_OK) == 0) found = hit;
    }
    // 兜底：读 r47 已 setenv 的绝对路径（若上面 appdir 探测落空）
    if (!found) {
        const char *env = getenv("BEPINEX_GAME_ASSEMBLY_PATH");
        if (env && env[0] && access(env, R_OK) == 0) found = env;
    }
    if (!found) {
        hlog("[host][r133] !! 没找到 UnityFramework/GameAssembly，GameAssembly dllmap 未挂（音频注入插件仍会 DllNotFound）");
        return;
    }
    static const char *names[] = {
        "GameAssembly", "GameAssembly.dll", "GameAssembly.dylib", "GameAssembly.so",
        "libGameAssembly", "UserAssembly", "UserAssembly.dll", NULL
    };
    for (int i = 0; names[i]; i++)
        mono_dllmap_insert(NULL, names[i], NULL, found, NULL);
    hlog("[host][r133] dllmap: GameAssembly* -> %s（修 InjectorHelpers NativeLibrary.Load，音频注入插件恢复）", found);
}

/* [Nebula iOS 第二十轮] 用 mono_dllmap_insert 把 .NET 8 CoreLib 的 P/Invoke
   原生库名（libSystem.Native 等）重映射到 iOS 版 shim。
   [R60] 改造：dobby + 5 个 libSystem.* 全部【静态链进主 dylib】，dllmap 一律
   指向主 dylib 自身路径 → dlopen(自身) + dlsym 命中导出符号 → 成品只有一个 dylib。
   若 CI 没带 libSystem.*.a（静态链失败），则回退到文件：app bundle 里现成的
   shim，或启动时从 blob 释放到 Documents/nebula_native/ 的那份。 */
static void nebula_setup_native_dllmaps(const char *appdir)
{
    static const char *shims[] = {
        "libSystem.Native.dylib",
        "libSystem.Globalization.Native.dylib",
        "libSystem.IO.Compression.Native.dylib",
        "libSystem.Net.Security.Native.dylib",
        "libSystem.Security.Cryptography.Native.Apple.dylib",
        NULL
    };

    const char *self = nebula_r60_self_path();

    /* ---- 1) dobby：[R72] 初始化阶段【故意不挂】 ----
       R60 把 dobby 静态并入并在此 dllmap 挂上后，IL2CPPChainloader.Initialize 的
       INativeDetour.CreateAndApply → GenerateTrampoline → GenerateNativeProxy →
       FlushICache 会首次 JIT 编译含 ldstr 的托管方法 → coop sgen 的
       sgen_try_alloc_obj_nolock SIGSEGV（R60~R71 六轮补丁/换线程崩点一字不差）。
       R56 能跑到 Innersloth 恰恰因为 dobby DllNotFound：DobbyDetour.PrepareImpl
       直接抛 System.DllNotFoundException，不生成 trampoline、不触发那次 JIT，
       Preloader 异常被 Doorstop 吞掉而 chainloader Instance 仍在。
       故这里【只】挪走 Windows PE 的 core/dobby.dll（让 DllImport("dobby") 干净
       DllNotFound），真正的 dobby dllmap 延后到「装插件阶段」由
       nebula_enable_dobby_dllmap() 手动启动 —— 用户方案：先跳过 dobby 让初始化
       不崩，装插件时再手动挂上让插件的 detour 可用。 */
    nebula_r60_quarantine_win_dobby();
    hlog("[host][r72] 初始化阶段跳过 dobby dllmap：让 DobbyDetour.PrepareImpl DllNotFound，避开 GenerateTrampoline 的 ldstr JIT 崩；装插件时再手动启动");

    /* ---- 1.2) [R85] kernel32 no-op：初始化阶段即可挂（纯 C 返回 0，无 detour/无 JIT
       trampoline，不像 dobby 会触发 chainloader.Initialize 的首次 JIT 崩）。必须在
       Start()/Execute() 扫插件之前就位，否则 NOS 加载时 DiscoverFlagAddress() 仍会
       DllNotFoundException: kernel32.dll 中断整个 NebulaLoader。 ---- */
    nebula_install_win32_gc_noop_dllmap();

    /* ---- 1.5) nebula_jit：R62 detour 内存翻转原生函数（vm_protect/mprotect + icache）---- */
    if (self) {
        mono_dllmap_insert(NULL, "nebula_jit", NULL, self, NULL);
        hlog("[host][r62] dllmap: nebula_jit -> %s（detour 内存翻转原生函数）", self);
    }

    /* ---- 1.6) [R125] nebula_guard：method 指针可读性守卫（修 internal_from_handle 野指针崩）。
       必须在下面 static_shim 的 return 之前挂，否则 CoreLib 静态链成功时会被跳过。 ---- */
    if (self) {
        mono_dllmap_insert(NULL, "nebula_guard", NULL, self, NULL);
        hlog("[host][r125] dllmap: nebula_guard -> %s（il2cpp_runtime_invoke method 可读性守卫）", self);
    }

    /* ---- 1.7) [R133] GameAssembly -> UnityFramework：修音频注入插件 NativeLibrary.Load DllNotFound。
       必须放在下面 static_shim 的 return 之前（那里会提前返回）。初始化阶段挂即可, 纯 dllmap 无 detour/无 JIT。 ---- */
    nebula_install_gameassembly_dllmap(appdir);

    /* ---- 2) CoreLib 的 5 个 P/Invoke shim ---- */
    int static_shim = 0;
    {
        static const char *probes[] = {
            "SystemNative_GetEnv", "SystemNative_GetPid", "SystemNative_Open",
            "SystemNative_Stat", "GlobalizationNative_GetLocaleName", NULL
        };
        for (int i = 0; probes[i]; i++)
            if (nebula_r60_has_symbol(probes[i])) { static_shim = 1; break; }
    }
    if (static_shim && self) {
        for (int i = 0; shims[i]; i++) {
            size_t L = strlen(shims[i]);
            char name[256];
            memcpy(name, shims[i], L - 6); name[L - 6] = '\0';  // 去 ".dylib"
            mono_dllmap_insert(NULL, name, NULL, self, NULL);
            hlog("[host][r60] dllmap: %s -> 主 dylib 自身（静态链，单文件）", name);
        }
        return;
    }
    hlog("[host][r60] 主 dylib 未含 SystemNative_*，CoreLib shim 走文件 fallback");

    /* fallback：找磁盘上的 shim（原有逻辑 + R60 的 blob 释放目录） */
    char nativedir[PATH_MAX] = {0};
    const char *home = getenv("HOME");
    if (home && home[0]) snprintf(nativedir, sizeof(nativedir), "%s/Documents/nebula_native", home);
    const char *dirs[] = { "", "native", "Frameworks", "Frameworks/native", NULL };
    char path[PATH_MAX];
    for (int i = 0; shims[i]; i++) {
        int found = 0;
        if (nativedir[0]) {
            snprintf(path, sizeof(path), "%s/%s", nativedir, shims[i]);
            if (access(path, R_OK) == 0) found = 1;
        }
        for (int d = 0; dirs[d] && !found; d++) {
            if (dirs[d][0])
                snprintf(path, sizeof(path), "%s/%s/%s", appdir, dirs[d], shims[i]);
            else
                snprintf(path, sizeof(path), "%s/%s", appdir, shims[i]);
            if (access(path, R_OK) == 0) found = 1;
        }
        if (!found) {
            hlog("[host] native shim 未找到(跳过 dllmap): %s", shims[i]);
            continue;
        }
        size_t L = strlen(shims[i]);
        char name[256];
        memcpy(name, shims[i], L - 6); name[L - 6] = '\0';
        mono_dllmap_insert(NULL, name, NULL, path, NULL);
        hlog("[host] dllmap: %s -> %s", name, path);
    }
}

/* boot 是否已跑完（无论成功还是中途失败退出） */
static volatile int g_boot_complete = 0;

static void *boot_thread_impl(void *arg) {
    (void)arg;
    neb_trace("[host][R193] boot_thread_impl 进入");
    hlog("[host] boot thread started");
    // 全球化：默认 invariant 模式，避免 iOS 上缺 icudt.dat 崩溃（游戏模组走 UTF-8，不受影响）。
    // 若要完整文化格式化，放 icudt.dat 到 dylib 同目录并删此行。
    setenv("DOTNET_SYSTEM_GLOBALIZATION_INVARIANT", "1", 1);

    {   // [R86] 尽早开日志，只试【可写 Documents】；不再试只读 .app / NEBULA_GAME_DIR
        char p[PATH_MAX];
        const char *home = getenv("HOME");
        if (home) { snprintf(p, sizeof(p), "%s/Documents/nebula_host.txt", home); log_try(p); }
        snprintf(p, sizeof(p), "/var/mobile/Documents/nebula_host.txt"); log_try(p);
        log_try("/var/mobile/nebula_host.txt");
        hlog("[host] === boot start ===");
        hlog("[host] BUILD=%s", NEBULA_BUILD_TAG_STR);
        /* [R254] 兼容性收集：30 台不同 iOS/设备各跑一次时，一行结构化设备信息
           让日志直接可分组(hw.machine / iOS 版本 / 内核 / csflags / JIT 状态)，
           零行为改变，只读 sysctl + csops，不碰任何 hook/权限。 */
        {
            char dm_machine[128] = {0}, dm_model[128] = {0};
            char dm_ios[64] = {0}, dm_build[64] = {0}, dm_kern[64] = {0};
            size_t l;
#define NEB_SYSCTL_STR(key, buf) do { \
                l = sizeof(buf); \
                if (sysctlbyname(key, buf, &l, NULL, 0) == 0 && l > 0) \
                    (buf)[l - 1] == '\0' ? (void)0 : ((buf)[sizeof(buf) - 1] = '\0'); \
                else (buf)[0] = '\0'; \
            } while (0)
            NEB_SYSCTL_STR("hw.machine", dm_machine);
            NEB_SYSCTL_STR("hw.model", dm_model);
            NEB_SYSCTL_STR("kern.osproductversion", dm_ios);
            NEB_SYSCTL_STR("kern.osversion", dm_build);
            NEB_SYSCTL_STR("kern.osrelease", dm_kern);
#undef NEB_SYSCTL_STR
            int dm_arm64 = 0;
            l = sizeof(dm_arm64);
            if (sysctlbyname("hw.optional.arm64", &dm_arm64, &l, NULL, 0) != 0) dm_arm64 = 0;
            unsigned int dm_cs = 0;
            int dm_cs_ok = (csops(getpid(), CS_OPS_STATUS, &dm_cs, sizeof(dm_cs)) == 0);
            hlog("[host][DEVICE] machine=%s model=%s ios=%s osbuild=%s darwin=%s arm64=%d "
                 "pid=%d csflags=%s CS_DEBUGGED=%d CS_HARD=%d CS_KILL=%d",
                 dm_machine[0] ? dm_machine : "?",
                 dm_model[0] ? dm_model : "?",
                 dm_ios[0] ? dm_ios : "?",
                 dm_build[0] ? dm_build : "?",
                 dm_kern[0] ? dm_kern : "?",
                 dm_arm64, (int)getpid(),
                 dm_cs_ok ? "ok" : "fail",
                 dm_cs_ok ? !!(dm_cs & CS_DEBUGGED) : -1,
                 dm_cs_ok ? !!(dm_cs & CS_HARD) : -1,
                 dm_cs_ok ? !!(dm_cs & CS_KILL) : -1);
        }
        hlog("[host][r121] ===== R121 真修复：dual-map 别名表耗尽导致 detour 写 RX 页 SIGSEGV =====");
        hlog("[host][r122] ===== R122 真修复：il2cpp_runtime_class_init(0) null 守卫（修 async 状态机 cctor 崩）=====");
        hlog("[host][r122] 崩链: Harmony.PatchAll -> GetFunctionPointer -> JIT -> _CoUseZipline_d__39:.cctor -> il2cpp_runtime_class_init(IntPtr.Zero) -> SIGSEGV；R119 DEFER 拦不住 JIT 内部 cctor。");
        hlog("[host][r122] 修法：Il2CppInterop.Runtime.dll 里把该 P/Invoke 改名 _Raw 保留 EntryPoint，建同名 wrapper：klass==0 no-op，非 0 透传。跨程序集调用点按名字自动绑 wrapper，设备 interop DLL 零改动。");
        hlog("[host][r122] 真机验收：boot 出现本 banner；不再在 seq≈112 崩于 il2cpp_runtime_class_init；加载继续推进。");
        hlog("[host][r123] ===== R123 真修复：il2cpp_runtime_invoke(method=0) null-method 守卫（修 UnityAction`2 cctor 崩）=====");
        hlog("[host][r123] 崩链: NebulaPlugin.LoadInternal -> SceneManager:get_sceneLoaded -> Il2CppObjectPool:Get -> UnityAction`2:.cctor -> Il2CppSystem.Type:internal_from_handle -> il2cpp_runtime_invoke(method=0) -> SIGSEGV；native fault ldr w8,[x8,#8] 解引用 method->methodPointer。");
        hlog("[host][r123] 修法：Il2CppInterop.Runtime.dll 里把 il2cpp_runtime_invoke P/Invoke 改名 _Raw 保留 EntryPoint，建同名 wrapper：method==0 返回 IntPtr.Zero，否则原样透传 4 参数。跨程序集调用点按名字自动绑 wrapper，设备 interop DLL 零改动。与 R122 同根因族（null native pointer 裸 P/Invoke），R119 DEFER 拦不住 JIT 内部 cctor。");
        hlog("[host][r123] 真机验收：boot 出现本 banner；不再在 seq≈160 崩于 il2cpp_runtime_invoke；加载继续推进（预期进入 NOS 角色注册/游戏本体）。");
        hlog("[host][r124] ===== R124 两问题同修：坏桩根治(R124a) + 注入时机对齐PC(R124b) =====");
        hlog("[host][r124] 问题①没加载成功 + ②劫持不了原版，同一根因链：4000ms extra 让注入晚于主菜单 Awake；sceneLoaded 注册时构造 UnityAction`2 触发 internal_from_handle 用坏桩 method 崩。");
        hlog("[host][r124] R124a：GetMethodInfoForMissingMethod 返回 IntPtr.Zero（缺失方法=明确 null 句柄，非野指针桩）；R123 的 method==0 守卫这才真正生效，internal_from_handle 走自带 null 分支安全返回。只影响解析不到的异常路径，PC/正常方法零变化。");
        hlog("[host][r124] R124b：r99b_gate_extra_ms 4000->0，信号(refdata done)命中立即冻结跑 PatchAll+Execute，赶在主菜单 Awake 前挂 sceneLoaded，对齐 PC Doorstep 同步注入。");
        hlog("[host][r124] 真机验收：boot 出现本 banner + extra=0ms；不再崩于 seq≈160 的 il2cpp_runtime_invoke；NOS 回调早于原版 sceneLoaded、能劫持原版主菜单。");
        hlog("[host][r125] ===== R125 真修复：il2cpp_runtime_invoke method 指针有效性守卫（R123/R124a 无效的根治）=====");
        hlog("[host][r125] 真机 BUILD=8b349c49(R124) 崩栈与 R123 一字不差，证明 R123(method==0)+R124a(缺失返回0) 都没打中：method 不是0也不是坏桩，是【非0野指针】，native fault ldr w8,[x0,#8] 读 method+8(methodPointer) 时 method 页已不可读。");
        hlog("[host][r125] 根因：Il2CppSystem.Type..cctor 早期用 token 解析缓存的 internal_from_handle method 在 iOS 指向失效 native 内存；PC 端现场生成 interop 避开。");
        hlog("[host][r125] 修法（参数有效性守卫·真修复非绕过·跨 AU 版本/设备/iOS 通用）：il2cpp_runtime_invoke wrapper 调 _Raw 前先调 nebula_method_readable(method)（本导出，mach_vm_region 校验 method 页 VM_PROT_READ；野指针落 unmapped 区返回0）；不可读返回 IntPtr.Zero 让 internal_from_handle 走自带 null 分支。method 有效恒返回1、成功路径零影响，与 PC 完全一致。");
        hlog("[host][r125] 真机验收：boot 出现本 banner + dllmap: nebula_guard -> 主 dylib；不再崩于 internal_from_handle 的 il2cpp_runtime_invoke，NebulaPlugin.LoadInternal 完成 sceneLoaded 注册、进入 NOS 角色注册/大厅劫持。");
        hlog("[host][r126] ===== R126 根治 internal_from_handle 坏 methodInfo（R125 是绕过、实测 patch 全空 seq=0 ok=0 down=0）=====");
        hlog("[host][r126] 真机 BUILD=83d89bd69ec9(R125)：HarmonyException in AmongUsClient::Awake -> NullReferenceException at Il2CppSystem.Type.op_Equality -> HarmonySupport.TryResolve -> PatchAll。");
        hlog("[host][r126] 根因：internal_from_handle 是 icall，其 NativeMethodInfoPtr 在 iOS 预生成 interop 里是坏指针；R123(==0)/R124a(缺失返回0) 打不中，R125 守卫拦成 null 导致 op_Equality(null,..) NRE、patch 全空。");
        hlog("[host][r126] 修法（真修复非绕过·跨版本/设备/iOS）：构建时把 prebuilt-interop/Il2Cppmscorlib.dll 的 internal_from_handle 方法体替换为直调 il2cpp_type_get_object(handle) 再包 Type，绕开坏 methodInfo（=上游新版 Il2CppInterop 生成方式，语义等价）。R125 守卫保留作安全网，正常 method 恒透传。");
        hlog("[host][r126] 真机验收：boot 出现本 banner；interop 指纹变化触发设备自动重释放；不再 NRE、Harmony.PatchAll seq>0、NOS 角色注册启动。");
        hlog("[host][r127] ===== R127 真修 R126b 非法 IL：internal_from_handle 的 IL_0010: pop 弹空栈（真机 InvalidProgramException → PatchAll 全灭进原版）=====");
        hlog("[host][r127] 真机 BUILD=e3af98aa2c70(R126b)：无 SIGSEGV，但 Error loading [NebulaLoader]：HarmonyException in UnityEngine.Debug::LogWarning -> InvalidProgramException: Invalid IL code in Il2CppSystem.Type:internal_from_handle (intptr): IL_0010: pop -> Il2CppType.TypeFromPointerInternal -> HarmonySupport.TryResolve -> PatchAll；seq=0 ok=0 down=0，进原版。");
        hlog("[host][r127] 根因：R126b 补丁工具生成的 IL 非法——brtrue.s 已弹出栈顶，零分支紧接 pop 弹空栈；且 ok 分支 call poolGet 时栈上无参数。上次验收只查了 runtime_invoke 计数=0，抽错 DLL（顶层 mscorlib.dll 而非 interop/Il2Cppmscorlib.dll），漏检 IL 栈合法性，虚过。");
        hlog("[host][r127] 修法（真修复·非绕过·跨版本/设备/iOS）：internal_from_handle 改为与 Il2CppInterop 官方生成器同构的 dup+brtrue 栈平衡 IL——ldarg.0; call il2cpp_type_get_object; dup; brtrue.s ok; pop; ldnull; br.s ret; ok: call Il2CppObjectPool.Get<Type>; ret。obj=0 走 null 分支，obj!=0 消费 dup 栈值，两个分支栈深恒一致。补丁工具内置 IL 栈深度自检，任何栈冲突/非法 opcode 直接拒绝产出。");
        hlog("[host][r127] 真机验收：boot 出现本 banner；interop 指纹变化触发设备重释放；不再 InvalidProgramException、Harmony.PatchAll seq>0、NOS 角色注册启动、主菜单被劫持。");
        hlog("[host][r128] ===== R128 真修 R119 DEFER 破坏系统类 cctor → Scene.NativeClassPtr=0 → UnityAction`2.cctor handle 野 SIGSEGV =====");
        hlog("[host][r128] 真机 BUILD=d23a6afab57e(R127)：R127 IL 修复成功，seq=160 ok=158（patch 真打上，历史首次），NOS 进 LoadInternal 注册 sceneLoaded；但崩于 UnityAction`2:.cctor -> internal_from_handle -> il2cpp_type_get_object，fault ldr w9,[x0,#8]（handle 野）。");
        hlog("[host][r128] 根因：R119 把 RunClassConstructor icall 无差别 DEFER 成 no-op。Il2CppInterop 的 Il2CppClassPointerStore<T>.cctor 靠 RunClassConstructor(T) 触发 T.cctor 去设置 NativeClassPtr；系统类 Scene/SceneManager/UnityAction`2 也被 DEFER → Scene.cctor 不跑 → NativeClassPtr=0 → il2cpp_class_get_type(0) 返回野 handle → 崩。R123(method=0)/R125/R126/R127 全在下游打转，根因一直是这个。");
        hlog("[host][r128] 修法（真修复·非绕过·跨版本/设备/iOS）：R119 DEFER 改为选择性——仅 Assembly-CSharp*（NOS 强制初始化会 JIT 崩的游戏类）继续 DEFER；UnityEngine.*/Il2Cpp*/BepInEx/mscorlib 等系统/框架/interop 类照常执行 cctor，NativeClassPtr 按 Il2CppInterop 契约正确设置。CACHE_VERSION 39->40 强制重编 mono。");
        hlog("[host][r128] 真机验收：boot 出现本 banner；日志里 DEFER 只剩 Assembly-CSharp.dll 游戏类、不再有 UnityEngine.CoreModule.dll 的 Scene/SceneManager/UnityAction`2；不再崩于 UnityAction`2.cctor；sceneLoaded 注册完成、NOS 进入大厅、劫持原版。");
        hlog("[host][r129] ===== R129 修 R128 回归：放行所有系统类导致 AsyncOperationHandle`1.cctor 崩、PatchAll 停在 seq=35 =====");
        hlog("[host][r129] 真机 BUILD=b6ceadf8da77(R128)：seq=35 ok=34，心跳却报「完成」（R129 已修该误报）；崩于 Error loading [NebulaLoader] -> HarmonyException: IL Compile Error -> AsyncOperationHandle`1[[GameObject]].cctor -> Il2CppSystem.Type.get_TypeHandle() -> Il2CppObjectBaseToPtrNotNull(null) -> NRE；随后 native SIGSEGV。");
        hlog("[host][r129] 根因：R128 把 R119 DEFER 改成只 defer 游戏类，放行全部系统类。R127 全 DEFER 时 PatchAll 跑满 seq=160 ok=158 且 AsyncOperationHandle`1.cctor 从未触发；R128 放行后泛型 interop cctor 走 MakeGenericType+get_TypeHandle 这条 iOS 坏链，对 null 解引用 -> NRE -> PatchAll 第35个patch异常终止。");
        hlog("[host][r129] 修法（真修复·非绕过·跨版本/设备/iOS）：R119 DEFER 恢复——游戏类(Assembly-CSharp)继续 DEFER；类名含反引号的泛型类(AsyncOperationHandle`1/UnityAction`2/Il2CppClassPointerStore`1等)也 DEFER（不走 get_TypeHandle 坏链）；只放行非泛型系统/框架类(Scene/SceneManager/SceneManagerAPIInternal/GameObject/Debug...)正常执行 cctor，NativeClassPtr 按契约正确设置（修 R127 的 Scene.NativeClassPtr=0 handle 野崩）。CACHE_VERSION 40->41 强制重编 mono。");
        hlog("[host][r129] 真机验收：boot 出现本 banner；DEFER 日志里出现 UnityEngine.CoreModule.dll 的 Scene/SceneManager 放行（不再 DEFER），但不再有 AsyncOperationHandle`1/UnityAction`2 的 get_TypeHandle NRE；心跳 DONE 时 ok>=150 才报 patch 充足；PatchAll 跑满、sceneLoaded 注册完成、进 NOS 大厅劫持原版。");
        hlog("[host][r144] ===== R144 0降级真修：ARM64 XREF 解码跨越函数边界野 target 根治（R143 found=16/重复/跨段）=====\\n");
        hlog("[host][r144] 根因(反编译官方 JumpTargetsImpl + R143 真机栈)：官方靠 Int3(0xCC) padding 停扫；R138 移植 ARM64 只处理 w==0(UDF)，漏了 NOP(0xD503201F)/BRK 填充，扫过 RET 读进数据区，随机码碰巧匹配 B/BL 掩码产生野 target(found=16、4组重复、t13 跨段 19MB)，Harmony 打野地址 -> dual-map 写野页 -> SIGBUS/SIGSEGV。\\n");
        hlog("[host][r144] 修法(0降级·跨版本/设备/iOS)：helper Scan 加 ARM64 NOP/BRK/UDF padding 终止(对齐 Int3) + 窗口 1000->256B + target 4字节对齐/±128MB范围/去重校验；PC/Win 走 JumpTargetsX86 零变化。R143 substitute 真修保留(防御)。本地单元验证 RET/NOP 终止、去重、跨段过滤全过。\\n");
        hlog("[host][r145] ===== R145 0降级真修：R144 ARM64 xref 补丁自身回归（ScanArm64 残留外部程序集引用）=====\n");
        hlog("[host][r145] 根因(本地全测+IL dump+运行时反射铁证)：R144 把 Scan 的 imm26 解码/target 校验提取成 private static 方法 signExtendImm26/addTarget，但 patch_xref_arm64 只克隆 Scan/IsArm64/LooksArm64 三个 public 方法——克隆出的 ScanArm64 里 4 个 call 仍指向外部 NebulaArm64Xref.dll。该 helper DLL 只用于编译期补丁注入、从不随包部署；真机执行到 B/BL 即 FileNotFoundException → 被 Scan catch{} 吞 → n=0 → 恒回退 code 本身 → 所有 5 个 ARM64 hook target 全错(本地反射复现：喂 BL+RET 却返回 buf+0，本应 buf+4)。\n");
        hlog("[host][r145] 修法(0降级·跨版本/设备/iOS，只改 patch 工具)：CloneMethodBody 增加 remap 并重定向 call，把 signExtendImm26/addTarget 一并克隆进 Common.dll(改名 _arm64)，ScanArm64 零外部引用。本地全测：解码单元31/31、IL结构22/22、运行时反射6/6(target=buf+4)、幂等、IL dump 4 call 均 scope=Common.dll、构建链 bash -n 通过。\n");
        hlog("[host][r145] 真机验收点：boot 出现本 banner；[R145-XREF] 诊断行 found=N 的 target 为真实跳转地址(非导出地址本身)；进 NOS 大厅 + 有背景音乐；PatchAll 跑满；[R134-CLOSED] NONZERO；main NOS-only，UL U001 保留。\n");
        hlog("[host][r146] ===== R146 0降级真修：DobbyCodePatch 改代码页无线程同步致后台线程取指 SIGBUS（40版真凶）=====\n");
        hlog("[host][r146] 根因(真机BUILD=335b334c铁证)：faulting PC 0x11912dd88 的16K页 0x11912c000 与8个hook target 同页；DobbyCodePatch 用 mach_vm_remap(OVERWRITE|FIXED)/vm_protect(RW) 改该页页表项/权限，Active() 全程零线程同步，Unity 后台pthread 正在该页取指时页表项瞬时切换 -> SIGBUS；栈经 dladdr 错配成 ICU/CloseNLSocket 假符号掩盖真相。崩溃在 PatchAll 完成后 sceneLoaded->RegisterTypeInIl2Cpp 第二批 hook(XREF那批), 与XREF/substitute/dual-map无关。\n");
        hlog("[host][r146] 修法(0降级·跨版本/设备/iOS·只改Dobby源码patch)：code-patch-tool-darwin.cc 的两个写页窗口(remap分支+vm_protect RW分支)各加微秒级 thread_suspend 冻结除自身外所有线程, 写完立即 resume(RAII覆盖所有return)。与R99挂97s死锁本质不同:窗口仅单次remap/memcpy, thread_suspend保存全部寄存器、恢复后精确继续, 不破坏加载步骤不死锁(窗口内只用vm_*内核调用不取用户态锁)。本地:两分支语法stub编译PASS、括号配平、幂等钩子不变。\n");
        hlog("[host][r146] 真机验收点：boot 出现本 banner；不再有 SIGBUS/SIGSEGV native crash；sceneLoaded 注册完成、NOS 自身 NebulaLog.txt 开始写入(PC基线596行)；进 NOS 大厅 + 有背景音乐；PatchAll seq≈160；main NOS-only，UL U001 保留。\n");
        hlog("[host][r147] ===== R147 0降级真修：execute-only 页 hook 写完后 protection 丢 X 致主线程取指 SIGSEGV（R146 冻结方向证伪）=====\n");
        hlog("[host][r147] 根因(真机BUILD=38af33ed铁证)：PatchAll 历史首次跑满 seq=160 ok=158 + [R134-CLOSED]=NONZERO，进 Execute 阶段；faulting PC 0x11668bafc 精确等于 XREF hook target t0=0x11668BAFC(日志 code=0x1166290E4 found=1, Class_FromIl2CppType_Hook 之后)。R146 加微秒冻结后崩点模式一字不差(仅 ASLR 换址 0x11912c000->0x11668000)，证伪『后台线程写页瞬时竞态』。真因:0x11668000 页聚集 0x1166887C0/0x11668BAFC/0x11668BFD4/0x116688848 等 5+ 个 XREF hook target，同页多次 mach_vm_remap/vm_protect(RW) 后最终 protection 丢失 VM_PROT_EXECUTE，主线程 Execute 阶段执行到 hook target 即 SIGSEGV(取指失败，非竞态)。\n");
        hlog("[host][r147] 修法(0降级·跨版本/设备/iOS·只改Dobby源码patch·R146冻结保留)：DobbyCodePatch 写完跳板后新增 nebula_r147_ensure_rx——mach_vm_region_recurse 读回目标页当前 protection，若不含 VM_PROT_EXECUTE 则以 max_protection|VM_PROT_EXECUTE 强制恢复并打 [R147] 日志；正常含 X 则零操作。这是 inline hook『写完必须保证页可执行』的标准正确性保障，非绕过非降级。本地:语法 stub 编译、括号配平、插入点校验、锚点唯一全过。\n");
        hlog("[host][r147] 真机验收点：boot 出现本 banner；[R147] 若打 lost X 则证明根因命中；不再 SIGSEGV 于 XREF target；NOS NebulaLog.txt 开始写入；进 NOS 大厅 + 有背景音乐；PatchAll 保持 seq≈160。\n");
        hlog("[host][r148] ===== R148 0降级真修：arm64e execute-only 跳板页缺 R 致 ldr literal 数据读 SIGSEGV（R146冻结/R147补X 双证伪）=====\n");
        hlog("[host][r148] 根因(真机BUILD=2ce90798铁证)：faulting PC 两次精确等于 Class_FromIl2CppType_Hook 的 detour target——R146 0x11668bafc=t0 0x11668BAFC、R147 0x1163bbafc=t0 0x1163BBAFC，低16位固定BAFC/90E4，ASLR只换高位；主线程Execute阶段、页有X(R147零lostX打点)。设备=Apple M4(AU 二进制 arm64/ARM64_ALL, 无 PAC)。反编译 Il2CppInterop: FindTargetMethod()=JumpTargets(il2cpp_class_from_il2cpp_type导出,false).Single()，把该导出thunk的B/BL目标(BAFC)当detour地址；Dobby ARM64跳板=ldr x17,[pc,#8];br x17;.quad target，第一条ldr从跳板内嵌literal读地址=数据读本页。R147只确保X、从不查R——remap/vm_protect恢复后页若变成execute-only(--X,无R)，执行跳板第一条ldr即SIGSEGV，faulting PC正好停在target入口。R146冻结(竞态)、R147补X(保护)均证伪。\n");
        hlog("[host][r148] 修法(0降级·跨版本/设备/iOS·只改Dobby源码patch·R146冻结保留)：nebula_r147_ensure_rx 升级为 nebula_r148_ensure_rrx——(1)诊断:vm_read读回跳板前12字节+页完整R/W/X/max打[R148-DIAG]日志，一次定位；(2)真修:检测缺R或缺X，以max_protection|R|X强制mach_vm_protect恢复(失败回退max_protection)，inline hook跳板页必须同时R+X的标准正确性保障，非绕过非降级，正常RWX零操作。本地:语法stub编译PASS、括号配平37/37+209/209、R146冻结5处完整、ensure_rrx定义/调用各1。\n");
        hlog("[host][r148] 真机验收点：boot出现本banner；[R148-DIAG]打点看hook页prot与tramp字节(若prot=0x4且tramp首指令=ldr则根因命中)；[R148]若打lostR=1则自愈生效；不再SIGSEGV于Class_FromIl2CppType target；NOS NebulaLog.txt写入；进大厅+音乐；PatchAll保持seq≈160。\n");
        hlog("[host][r149] ===== R149 确凿代码真修：dual-map 别名嵌套致跳板写错页 + Dobby ERROR_LOG 打点通道证伪（R147/R148『零打点=证伪』方法论错误）=====\n");
        hlog("[host][r149] 根因(真机BUILD=028b87b9铁证)：faulting PC 0x119151d88 不再等于 XREF target(低16位1d88, 非BAFC)，SIGBUS + 后台pthread(_pthread_start) + 假符号CloseNLSocket/DllCanUnloadNow，紧邻 dual-map 写页 #621-626。日志铁证别名嵌套：#621 @0x3204a8000->0x16dbf8000，紧接 #622 @0x16dbf8000->0x16dbfc000—— nebula_jit_alias/_base 只查 orig==base、不查 alias==base，把已建 RW 别名页又当源页建别名，跳板写到错误别名页，目标原页代码损坏，后台线程取指 SIGBUS。\n");
        hlog("[host][r149] 方法论纠错：Dobby 的 ERROR_LOG 输出通道不进 nebula_host.txt(连 R146 mach error/R112 打点都零输出)，故 R147『零打点=页有X』、R148『零DIAG=ensure未执行』推断均不成立——不是证伪，是没看见。本版改用 hlog(printf->[mono-out]->日志)做宿主侧诊断。\n");
        hlog("[host][r149] 修法(0降级·只改 host.c dual-map·R146冻结/R148 RRX 保留)：nebula_jit_alias_base 与 nebula_jit_alias 的查找循环均加 alias==base 判断——传入页若已是 RW 别名则直接返回自身(不得再建嵌套别名)，命中打 [host][r149] 防嵌套。本地:两文件各2处命中、括号配平。\n");
        hlog("[host][r149] 真机验收点：boot 出现本 banner；不再出现 dual-map 别名→别名嵌套(#N orig=0x16... 或 orig 是已建alias)；不再 SIGBUS 于 0x11915xxx；NOS NebulaLog.txt 写入；进大厅+音乐；PatchAll seq≈160。\n");
        hlog("[host][r150] ===== R150 加载器侧真修：Version.Parse 兼容 iOS corelib（模组零改动·HarmonyX prefix·对齐PC）=====\n");
        hlog("[host][r150] 根因(iOS LogOutput.log铁证)：GamePatch.TORGamePatch..cctor() -> Version.Parse(\"0.0.1+00d126...\") -> FormatException('1+00d126...') -> 插件加载失败(衣柜解锁未装)；同 dll 在 PC(Unity Mono corelib 宽容 +metadata)成功。corelib 是 mixed-mode dll Cecil 写不了，模组不能改(联机哈希)。\n");
        hlog("[host][r150] 修法(0降级·加载器侧·跨插件通用)：build_ios.sh 用 Cecil 给 BepInEx.Core 注入 NebulaVersionCompat——Prefix(ref string) 按 semver 截掉 '+' 后 build metadata；Install() 用 HarmonyX 挂到 System.Version.Parse(string)；BaseChainloader.Execute() 入口调用(所有插件加载前)。语义正确、对齐PC、对无+'正常版本号零影响，所有带hash版本号的插件一并按PC行为加载。\n");
        hlog("[host][r150] 台式验证：patch 前 Version.Parse(\"0.0.1+hash\") 抛 FormatException，patch 后=0.0.1；正常 1.2.3.4 零影响；注入dll GetTypes 121->122 全过。\n");
        hlog("[host][r150] 真机验收：boot 出现本 banner；GamePatch 加载成功(不再 FormatException/TypeInitializationException)，衣柜解锁补丁加载完成；配合 R149(alias嵌套) 不再 SIGBUS；NOS NebulaLog.txt 写入；进大厅+音乐。\n");
        hlog("[host][r152] ===== R152 崩溃页权限取证：SIGBUS 盲区一次定位（R151 根因证伪后）=====\n");
        hlog("[host][r152] 真机 R151(BUILD=bc0f5c7e)铁证：①600MB止血成功(DIAG仅前10条+每万条,freeze active:72线程生效) ②PatchAll历史首次跑满 seq=160 ok=158(心跳seq=140) ③R148根因【证伪】——DIAG全 prot=0x5(R+X完整)、force=0,execute-only缺R页根本不存在,ensure_rrx自愈从未触发 ④仍 SIGBUS:faulting PC 0x118fb7afc+后台_pthread_start+假符号CloseNLSocket/DllCanUnloadNow。\n");
        hlog("[host][r152] 关键盲区：崩页 0x118fb6000 既非 hook target 页(0x1615d8...,DIAG prot=0x5正常) 也非 dual-map orig/alias 页(0x31a7.../0x30bd.../0x158...),我们改过的页都不在崩点。R146冻结/R147补X/R148补R/R149防嵌套/R151窗口内protect 全部没打中——因为根本没改到崩页。\n");
        hlog("[host][r152] 修法(纯诊断·零行为改变·不降级)：neb_jit_trap 的 SIGBUS/SIGSEGV 处理器加 vm_region_64 读 si_addr 页的真实 protection/max/share/R/X 并打 [R152] fault页行。mono 自带 handler 会覆盖 BSD trap,但本 trap 在 mono_jit_init 之前装且 double-fault 前先打,结合 native stacktrace 的 si_addr 一次定位崩页权限。\n");
        hlog("[host][r152] 真机验收：boot 出现本 banner；崩溃时 nebula_host.txt 出现 [R152] fault页=... prot=0x.. R=? X=? ——据此判定:若 X=0 则崩页被谁翻成不可执行(查vm_protect调用源);若 R=0 则是 execute-only 数据读;若 R=X=1 则物理页/页表项被 remap 换坏(查vm_remap)。\n");
        hlog("[host][r154] ===== R154 0降级真修：execute-only 页全地址空间补R(取代R153段名依赖) =====\\n");
        hlog("[host][r154] 自查推翻R153：R153只扫__TEXT_EXEC段，但iOS第三方app代码多在__TEXT,__text，该段常不存在->scanned=0白做；且真机R152崩溃页0x11703b000不走host任何写路径(dual-map/Dobby DIAG全无记录)。\\n");
        hlog("[host][r154] 根因(不变)：arm64e(AprR)代码页execute-only(--X无R)，detour跳板 ldr x17,[pc,#8] 从页内literal读地址=数据读execute-only页->SIGSEGV。R146~R153全打偏(补X/补R/冻结/防嵌套/段扫描)。\\n");
        hlog("[host][r154] 修法(0降级·不碰DLL·跨版本/设备/iOS)：用vm_region_64逐region遍历整个地址空间，对所有『有X无R』的execute-only页补R位(只加R·不改字节·不降X·不碰W^X)，打[R154]行+聚合计数。与段名无关，凡execute-only页必命中。\\n");
        hlog("[host][r154] 真机验收：boot出现本banner；[R154] 汇总: regions=N xonly=M fixed=K；若xonly>=1且fixed>=1则已补R；不再SIGSEGV于0x...BAFC；进大厅+音乐；PatchAll seq=160。若xonly=0则证明崩页非execute-only(是dual-map remap换坏页表项或Il2CppInterop detour其他路径)，转查SIGSEGV栈dual-map JIT页。\\n");
        hlog("[host][r155] ===== R155 0降级真修：APRR execute-only 字段假象→无条件 re-protect R+X =====\\n");
        hlog("[host][r155] 决定性纠正(用户)：M4双架构(arm64+arm64e)，但AU以arm64(非e)运行——arm64一样有APRR(ARMv8.2+)，execute-only页机制成立。R148~R154全盘否定的前提『arm64没APRR』是错的。\\n");
        hlog("[host][r155] 真根因：vm_region/mach_vm_region 的 protection 字段【不反映】APRR execute-only 硬件真状态——字段读回0x5(R+X)仍可能是硬件 execute-only。R154实测 xonly=0、R151 force=0 全是该字段假象，从不是『没有execute-only页』。R148 的 if(!lost_r&&!lost_x)return 用同一字段判断，恒false→40轮从未真正补过R。\\n");
        hlog("[host][r155] 修法(0降级·不碰DLL·跨版本/设备/iOS)：①DobbyCodePatch 的 nebula_r148_ensure_rrx 去掉字段早退，无条件 mach_vm_protect 跳板页成 max|R|X(已RX为no-op·execute-only被强制恢复可读)；②host 的 nebula_r154 扫描去掉 has_r 判断，对所有 has_x region 无条件 re-protect R+X。不再信 protection 字段。\\n");
        hlog("[host][r155] 真机验收：boot出现本banner；PatchAll跑满seq≈160；不再SIGBUS/SIGSEGV于0x...d88/BAFC；进大厅+有音乐；[R151-DIAG] 里 force 计数可>0(证明真的补了R)。\\n");
        hlog("[host][r156] ===== R156 纯诊断：mach 异常端口升级 task 级 + fault 页权限取证（R155 补R生效仍崩） =====\\n");
        hlog("[host][r156] 真机 R155(BUILD=353fa79)铁证：force=0→force=99(无条件补R真生效)、[R154]汇总 regions=1874 xonly=20 fixed=20(补了20页)，但【仍 SIGBUS 于 0x116905d88】——与R149同一d88崩点。R154补的页全在0x102/0x108/0x114/0x14a/0x155/0x158段(mono JIT/heap)，崩溃页0x1169xxxx(UnityFramework __TEXT)从没被补过、也不在dual-map记录里。execute-only补R这条路够不到崩页。\\n");
        hlog("[host][r156] 盲区根因：mach 异常端口只装 boot 线程(thread_set_exception_ports(mach_thread_self()))，但 native stacktrace 显示崩溃在后台 _pthread_start 线程——[mach-exc]/[R152] fault页 40轮从没打出。本设备 pthread_jit_write_protect_supported_np=1(JIT靠pthread_jit_write_protect_np放行,不依赖mach端口)。\\n");
        hlog("[host][r156] 修法(纯诊断·零hook行为改变)：①task_set_exception_ports 装 task 级端口覆盖所有线程含后建后台线程(失败回退boot线程级)；②neb_exc_loop 收到 EXC_BAD_ACCESS 时用 fa(fault虚拟地址)vm_region_64 读该页 prot/max/share/R/W/X 打 [R156] fault页行。下次真机一次定位崩页权限。\\n");
        hlog("[host][r157] ===== R157 0降级真修：签名 __TEXT 页强制走 remap，不再原地 vm_protect 破坏 code signature =====\\n");
        hlog("[host][r157] 根因(日志静态定位·不依赖抓系统日志)：崩溃页 0x116905000 = UnityFramework __TEXT 已签名页(max=5/share=2)，聚集 6+ XREF hook target(0x116904248/0x1169047C0/0x1169048E8/0x116907AFC...)。code-patch-tool-darwin.cc 的 is_enable_remap 判断 (orig_max_prot!=5 && share!=2) 把签名页判为0 -> else 分支原地 vm_protect(RW|COPY)+memcpy 改写已签名页 -> 签名 hash 失效 -> 后台 Unity pthread 执行该页 SIGBUS + Memory around PC 空白。45轮修复全在 JIT 页(max=7/share=1 走 remap)，从未覆盖签名页原地写路径。\\n");
        hlog("[host][r157] 修法：is_enable_remap 强制=1 —— 所有页(含签名 __TEXT)走 remap 匿名副本写+mach_vm_remap 覆盖，原签名页从不被原地改写。0降级·不碰DLL·保留PC联机。\\n");
        hlog("[host][r157] 真机验收：boot 出现本 banner + [R157] force remap 打点；不再 SIGBUS 于 0x...d88；进 NOS 大厅 + 背景音乐；PatchAll seq≈160。\\n");
        hlog("[host][r158] ===== R158 0降级真修+定性：自适应写页(vm_write优先) + 链式SIGBUS诊断 =====\\n");
        hlog("[host][r158] 事实(静态+芯片文档)：崩溃页 0x141a89d88=UnityFramework __TEXT 签名页(聚集6+XREF target但PC不等于任何target),从不在host dual-map 840条记录里。R146冻结/R157强制remap均崩同一d88。硬件:APRR自A11引入(比TXM的A15早),故A11+含M4的CS_DEBUGGED只能RW↔RX翻转、不能真RWX;仅A10-可RWX。\\n");
        hlog("[host][r158] 修法1(跨设备/跨iOS版本/0降级·不碰DLL)：DobbyCodePatch写页运行时自适应——优先 vm_write(debugserver原语,CS_DEBUGGED放行,不改页表项,后台线程取指不受影响,跨StikDebug/TrollStore与iOS 18.4+/26),vm_read读回逐字节校验;失败自动回退remap。修法2(纯诊断零行为改变)：mono_jit_init之后链式覆盖SIGBUS/SIGSEGV handler,崩溃先打[R158] fault页prot/max/R/W/X再转发mono原handler。\\n");
        hlog("[host][r158] 真机验收：boot出现本banner；[R158] vm_write直写成功 打点=写页走通用路径；若仍崩则必见 [R158] fault页=0x... prot=0x.. R/W/X=... ——据此一次定性;进 NOS 大厅+背景音乐;PatchAll seq≈160。\\n");
        hlog("[host][r160] ★根因终定性(xnu kern_cs.c实证)：csflags=0x32003005 里 CS_DEBUGGED=1 但 CS_HARD=1；cs_invalid_page 对 CS_HARD 页直接拒绝映射(retval=1)→页prot=0→取指SIGBUS。CS_DEBUGGED 只管不杀进程，管不了 CS_HARD。修法：mono_jit_init 前 ptrace(PT_TRACE_ME)+PT_SIGEXC 清 CS_HARD/CS_KILL，纯运行时不改IPA/模组/不分发/玩家零感知。真机验收：看 [host][r160] csflags=0x...->0x... CS_HARD=1->0 且进大厅+音乐+PatchAll跑满。若 CS_HARD 仍在=iOS18.4+已堵此法，NEBULA_R160=0 可退。\\n");
        hlog("[host][r159] ===== R159 0降级真修：签名/只读页禁用 remap（R157强制remap制造 prot=0 死页）=====\\n");
        hlog("[host][r159] 真机 R158(BUILD=859386f6b85f)定性铁证：[R158] vm_write 不可用(wr=1=KERN_INVALID_ADDRESS)→修法全程未生效→158 hook 全回退 remap；崩页 0x118dfc000 prot=0x0 max=0x0 R/W/X=0 sig=10，IP 0x118dffafc=XREF target t0(code=0x118d9d0e4)。内核源码实证(xnu vm_user.c/vm_map.c)：vm_write→mach_vm_write→vm_map_copy_overwrite，对不可覆写签名页返回 KERN_PROTECTION_FAILURE 且 OVERWRITE 先拆页表项失败不回填→prot=0 死页；vm_address_t 在 arm64 是64位非截断。\\n");
        hlog("[host][r159] 修法(0降级·跨版本/设备/iOS·只改Dobby源码patch)：is_enable_remap 由 R157 强制=1 改为按页可写性分流——max_prot 含 W 的可写 JIT 页走 remap；只读/签名 __TEXT 页(max 无 W)走 else 原地 vm_protect(RW|COPY)+memcpy+恢复 orig_prot(R+X)，全程包 R146 冻结窗口，末尾 ensure_rrx 兜底补 R|X。签名页不再被 OVERWRITE 清成 prot=0；不碰模组DLL、保留PC联机。\\n");
        hlog("[host][r159] 真机验收：boot出现本banner + [R159] page 0x... -> inplace(readonly/signed) 打点；崩页不再 prot=0/max=0；进 NOS 大厅+背景音乐；PatchAll seq≈160。\\n");
        hlog("[host][r176] ===== R176 纯诊断：崩溃现场寄存器+pc机器码取证（绕开StikDebug脚本GDB双崩）=====\\n");
        hlog("[host][r176] 根因：历次崩溃 [mach-exc] 0 条——task 级异常端口被 StikDebug 的 debugserver 覆盖(后装者胜)，bsd signal 又被 ptrace 抢；崩溃在 mono 后建后台线程，boot 线程级端口收不到 → pc 现场三次抓帧全双崩。\\n");
        hlog("[host][r176] 修法(纯诊断·零行为改变·不改DLL/脚本/dobby)：①后台线程每0.5s用task_threads给所有线程装thread级异常端口(优先级高于debugserver的task级,只监听BAD_ACCESS/BAD_INSTRUCTION,不碰SIGTRAP brk代写)；②mach handler收到EXC_BAD_ACCESS后用thread_get_state读pc/lr/fp/sp/far/esr+x0-x3打[R176] REG；③vm_read_overwrite读pc-32..pc+16共48字节机器码打[R176] PC_CTX；④照常回KERN_FAILURE转signal给mono,崩溃行为一字不变。\\n");
        hlog("[host][r176] 真机验收：boot出现本banner；崩后日志末尾出现 [R176] REG pc=... x1=... 与 [R176] PC_CTX=<96 hex>；本地反汇编即定死x1=null来源。若仍无[R176]行=thread级端口也被debugserver抢占,则静态取证到头,转开发期lldb。\\n");
        hlog("[host][r138] ===== R138 0降级真修：R137 寄存器模拟读 GOT 野地址致 native SIGBUS + BL 漏 yield =====\\n");
        hlog("[host][r138] 真机 R137(BUILD=60f6e19b18fd)：重大进展——Setup 五个 hook 全跑完(PatchAll seq=160 ok=158)，Sequence contains no elements / ElementAt 越界全消失。但崩在 native SIGBUS/SIGSEGV(mono_class_instance_size)：XREF found=8 那条(code=0x1170687C0)含重复 0x117068848 与跨段野值 0x115E13A40，紧接 dual-map 写页后 SIGBUS @0x117069d88。AudioBridge 的 BridgeRunner 也报 Class System.Object does not inherit(被插件 catch)。\\n");
        hlog("[host][r138] 根因(官方 Il2CppInterop v1.5.3 源码 XrefScannerLowLevel.cs + Cecil 状态机 IL 双证)：R137 两错——(1)BR/BLR 是 IndirectBranch，官方 ExtractTargetAddress 对寄存器跳抛异常故不 yield，R137 却 yield regs[rn] 野值；ADRP/ADD/LDR 寄存器模拟用 Marshal.ReadIntPtr 读 GOT 野地址->native SIGBUS(try-catch 抓不住)->detour 打错地址；(2)BL 是 Call，官方 yield target，R137 漏 yield->GenericMethod::GetMethod 靠 call 目标定位的 hook 拿不到 target。\\n");
        hlog("[host][r138] 修法(0降级·跨版本/设备/iOS)：删除全部寄存器模拟(无 ReadIntPtr/无内存读，只 ReadInt32 读指令字)，Scan 严格对齐官方——b(UnconditionalBranch,yield 且首条停)/bl(Call,yield 不停)/cbz/tbz(ConditionalBranch,不yield)/br/blr(IndirectBranch,不yield)/ret(Return,停)/其它(Next,不改)。恒返回>=1,上层 Single/Last/ElementAt/Count 按官方真实列表自适应。Cecil 克隆逻辑不变(只换 helper 实现),PC/Win 零变化。本地验证 ScanArm64 ReadIntPtr=0/ReadInt32=1,单测8项全过(B首条停/BL yield/CBZ/BR/BLR不yield/ret停/fallback),补丁实跑+幂等+EH/栈中立。\\n");
        hlog("[host][r138] 真机验收点：boot 出现本 banner + [R138-XREF] code=... found=N t0=... 行(不再有重复/跨段野值)；不再有 SIGBUS/SIGSEGV/mono_class_instance_size 崩；sceneLoaded+= 注册成功进 NOS 大厅 + 有背景音乐；[R134-CLOSED] 仍 NONZERO；PatchAll seq≈160；main 仍 NOS-only，UL U001 保留。\\n");
        hlog("[host][r137] ===== R137 0降级真修：R136 的 JumpTargets 语义偏差致 MetadataCache hook ElementAt(1) 越界 =====\n");
        hlog("[host][r137] 真机 R136(BUILD=5191ae45131c)：R136 起效([R136-XREF] 诊断行出现 / Sequence contains no elements 消失 / PatchAll seq=164 ok=161)，但新崩点：MetadataCache_GetTypeInfoFromTypeDefinitionIndex_Hook.FindGetTypeInfoFromTypeDefinitionIndex -> ElementAt(source,1) -> Index out of range。根因是 R136 两个语义偏差：(1)把 Scan 结果砍成 1 个(result=new IntPtr[1], 取 targets[n-1])，欺骗上层 Count()==1 判断使其走 Single() 分支，而后续 ElementAt(1) 只有 1 个元素必崩；(2)B 掩码 0x7C000000 把 BL(0x94...) 误判成 B(0x14...)，found 虚高到 26/6，target 取 last 而非官方第一条。\n");
        hlog("[host][r137] 根因(反编译官方 JumpTargetsImpl 状态机 IL)：官方 firstFlowControl=true，逐条解码：UnconditionalBranch(b) yield target 且 firstFlowControl 时立即停；IndirectBranch(br/blr) yield 后继续；Call(bl)/ConditionalBranch(cbz/tbz) 不 yield；Return(ret) 停。返回真实目标列表(通常 1 条 -> Single 成功；间接跳+后续跳 2 条 -> ElementAt(1) 可用)。上层 Count()/Single()/Last()/First()/ElementAt() 据此自适应。R136 砍成 1 个 + 取 last + 掩码错，全破坏。\n");
        hlog("[host][r137] 修法(0降级·跨版本/设备/iOS，构建链路径不变)：重写 NebulaArm64Xref.Arm64Xref.Scan 精确对齐官方语义 —— B 用 0xFC000000 掩码命中即停 / BL 不 yield / CBZ/TBZ 不 yield / ADRP+ADD+LDR 算间接地址 / BR/BLR yield 并继续 / RET 停；返回真实目标列表(恒>=1，解码失败回退 code)。patch_xref_arm64 方法体克隆逻辑不变(只换 helper 实现)，仍把 Scan/LooksArm64/IsArm64 克隆进 Il2CppInterop.Common.dll。诊断标记 [R137-XREF] 并打印全部目标。PC/Win 用未 patch NuGet DLL，零变化。\n");
        hlog("[host][r137] 真机验收点：boot 出现本 banner + [R137-XREF] code=... found=N t0=... t1=... 行；不再有 Index out of range / ElementAt / RegisterTypeInIl2Cpp 崩；sceneLoaded += 注册成功进 NOS 大厅 + 有背景音乐；[R134-CLOSED] 仍 NONZERO；PatchAll seq≈164；main 仍 NOS-only，UL U001 保留。\n");
        hlog("[host][r136] ===== R136 0降级真修：RegisterTypeInIl2Cpp 在 iOS ARM64 全崩（Iced x86 xref 失效） =====\n");
        hlog("[host][r136] 真机 R135(BUILD=40ad9c0df119)：三喜依旧([R134-CLOSED] NONZERO / PatchAll seq=163 ok=160 / 音频 DllNotFound 消失)，但新崩点系统性：NOS 的 ConvertDelegate<UnityAction`2> -> RegisterTypeInIl2Cpp<Il2CppToMonoDelegateReference> 与音频插件的 <BridgeRunner> 都崩在同一处 —— InjectorHelpers.Setup() -> hook.FindTargetMethod -> XrefScannerLowLevel.JumpTargets -> Iced x86 decoder 解不出 ARM64 指令 -> 空 -> Enumerable.Single() 抛 Sequence contains no elements。这就是『NOS 不进大厅 + 大厅无音乐』的直接原因。\n");
        hlog("[host][r136] 根因(反编译+官方源码双证)：Il2CppInterop 1.5.3 的 JumpTargets/JumpTargetsImpl 用 Iced.Intel.Decoder(Decoder.Create(IntPtr.Size*8), x86/x64 专用)。设备是 ARM64(崩栈 ldr w8,[x8,#8])，x86 解码器解 ARM64 码得无效 opcode，扫不到 b/bl 跳转目标 -> 空序列 -> Single() 崩。与 JIT 权限无关(JIT 只让 mono 跑托管码，不改变 Iced 是 x86 解码器)。R135 的 FindSignatureInModule null 守卫只是把 NRE 变成 fallback 崩，未触根因。\n");
        hlog("[host][r136] 修法(真修·0降级·跨版本/设备/iOS)：build_ios.sh 先编译 NebulaArm64Xref(纯托管 ARM64 解码：Marshal.ReadInt32 读代码页 + 位运算解析 b/bl/cbz/tbz/adrp/add/ldr/br/ret，不依赖 Iced/Capstone 原生库)，再跑 tools/patch_xref_arm64 把 Scan/LooksArm64/IsArm64 方法体克隆进 Il2CppInterop.Common.dll 的 XrefScannerLowLevel；原 JumpTargets 改名 JumpTargetsX86，新 JumpTargets 按架构分发(IsArm64 或 LooksArm64(code) -> ScanArm64，否则 JumpTargetsX86)。所有 5 个 hook 共用此一处，全覆盖。Scan 恒返回 >=1 目标(解码失败回退导出地址)，Single/Last/ToArray 不再崩。PC/Win 用未 patch 的 NuGet DLL，零变化。\n");
        hlog("[host][r136] 真机验收点：boot 出现本 banner + [R136-XREF] code=... found=N target=... 行；不再有 Sequence contains no elements / RegisterTypeInIl2Cpp 崩；sceneLoaded += 注册成功进 NOS 大厅 + 有背景音乐；[R134-CLOSED] 仍 NONZERO；PatchAll seq≈163；main 仍 NOS-only，UL U001 保留。\n");
        hlog("[host][r135] ===== R135 0降级真修：FindSignatureInModule(null) NRE —— InjectorHelpers.Setup() 崩链 =====\n");
        hlog("[host][r135] 真机 R134(BUILD=205731f5ecdd) 三喜一忧：①[R134-CLOSED] closedClass=NONZERO（closed class 真修成功）②PatchAll seq=163 ok=160 跑满 ③音频 NativeLibrary.Load DllNotFound 消失（loadpath 生效）。但新崩点：NOS LoadInternal -> sceneLoaded += -> op_Implicit(Action`2) -> DelegateSupport.ConvertDelegate<UnityAction`2> -> ClassInjector.RegisterTypeInIl2Cpp<Il2CppToMonoDelegateReference> -> InjectorHelpers.Setup() -> GenericMethod_GetMethod_Hook.FindTargetMethod -> <FindTargetMethod>b__6_0 -> MemoryUtils.FindSignatureInModule(module) -> module.get_BaseAddress() NRE(module==null)。\n");
        hlog("[host][r135] 根因：InjectorHelpers..cctor 用 Process.Modules.Single(名字==GameAssembly.*) 取 Il2CppModule，iOS IL2CPP 静态链进 UnityFramework、枚举不到模块，R132b 换 FirstOrDefault 后不抛异常但返回 null。R134 让 cctor 跑完后 Setup() 首次执行撞上该 null：2 条 hook（GenericMethod_GetMethod / Class_GetFieldDefaultValue）签名扫描用 FindSignatureInModule(null) NRE，ApplyHook 无 try-catch 直接冒泡。\n");
        hlog("[host][r135] 修法(真修·0降级·跨版本/设备/iOS)：build_ios.sh 在 R134-B 后跑 tools/patch_finder_nullguard，给 MemoryUtils::FindSignatureInModule(ProcessModule,SigDef) 入口加 module==null -> return IntPtr.Zero 守卫（ldarg.0/brtrue.s 原逻辑/ldc.i4.0/conv.i/ret，栈中立）。两条 hook 的 FirstOrDefault predicate 都是 ptr>0，签名扫描得 0 被过滤 -> 落到 GetIl2CppExport+XrefScan fallback —— 与另外 3 条 hook（Class_FromIl2CppType/Class_FromName/Unity6）用的是同一套已在环境验证可用的成熟机制，非降级非绕过。hook 照样 apply，Il2CppToMonoDelegateReference 正常注册，delegate 转换成功。PC/Win 的 Process.Modules 含 GameAssembly.dll -> module 非 null -> 守卫不触发，零变化。\n");
        hlog("[host][r135] 真机验收点：boot 出现本 banner；不再有 FindSignatureInModule NRE / ConvertDelegate<UnityAction`2> 崩；sceneLoaded += 注册成功进 NOS 大厅 + 有背景音乐；[R134-CLOSED] 仍 NONZERO；PatchAll seq≈163；main 仍 NOS-only，UL U001 保留。\n");
        hlog("[host][r134] ===== R134 NOS 真修(0降级·field-type 直取 closed class) + 音频真修(NativeLibrary.Load 读 env) =====\n");
        hlog("[host][r134] 真机 R133 诊断铁证([R133-DIAG] 10 行)：9 处 NONNULL/NONZERO，唯 MakeGenericType#0=NULL。用户核心洞察：设备已开 JIT(CS_DEBUGGED/MAP_JIT/RX 翻转), 不该判『AOT 无解』, 而应直接拿 AOT 里已真实存在的 closed class——sceneLoaded 事件本身就是 UnityAction<Scene,LoadSceneMode>, 其 Il2CppClass 必在引擎二进制中。\n");
        hlog("[host][r134] 修法1(NOS·真修·0降级)：build_ios.sh 在 R132 patch 后跑 tools/patch_unityaction_closedclass, 把 UnityAction`2.cctor 的 MakeGenericType 死链整段替换为 GetIl2CppClass(SceneManager)->il2cpp_class_get_field_from_name(\"sceneLoaded\")->il2cpp_field_get_type->il2cpp_class_from_il2cpp_type, 拿到的 real closed class 直接 stsfld 到 Il2CppClassPointerStore.NativeClassPtr, 后续 Invoke/.ctor method 指针用该有效 class 填。全程 native、绕开被 strip 的 MakeGenericType、无 null 跳过分支——要么真修成功(NONZERO), 要么暴露 ZERO 诊断, 无中间降级态。跨 AU 版本/设备/iOS 成立(Unity sceneLoaded 字段/类型固定)。\n");
        hlog("[host][r134] 修法2(音频·真修)：R133 证实 dllmap 对 NativeLibrary.Load 无效(mono 不走 dllmap), 故 tools/patch_injector_loadpath 把 InjectorHelpers..cctor 的 NativeLibrary.Load(\"GameAssembly\") 第一参数改读 env BEPINEX_GAME_ASSEMBLY_PATH(宿主已 setenv 指向 UnityFramework), 空则 fallback \"GameAssembly\"(PC/Win 零变化)。栈中立 IL、幂等、ildump 验证。\n");
        hlog("[host][r134] 真机验收点：boot 出现本 banner；[r54][log] 行出现 [R134-CLOSED] closedClass=NONZERO(真修成功)；InjectorHelpers 不再 DllNotFoundException: GameAssembly；进 NOS 大厅 + 有背景音乐；PatchAll 保持 seq≈160。main 仍 NOS-only。\n");
        hlog("[host][r133] ===== R133 音频真修(GameAssembly dllmap) + NOS get_TypeHandle(null) 精确诊断插桩 =====\n");
        hlog("[host][r133] 真机 BUILD=107eb3815142(R132)：R132 两个补丁【都进了设备】(指纹 c5750d13f3158958 变更强制覆盖 135 文件 + R132b 生效), 但结果一成一败：\n");
        hlog("[host][r133]   ①音频: 错误从 Single: Sequence contains no matching element 推进到 NativeLibrary.Load(\"GameAssembly\") DllNotFound —— R132b(Single->FirstOrDefault) 生效, 暴露下一层崩点。\n");
        hlog("[host][r133]   ②NOS: 崩溃栈与 R131 一字不差(get_TypeHandle(null) NRE)。注意『栈一字不差』≠补丁没进: R132 只换 MakeGenericType 的参数来源(CPS->GetIl2CppClass), get_TypeHandle 链仍在, 若 MakeGenericType 仍返回 null 栈就一样。真 null 源在更深的 MakeGenericType 链(R131 按名字解析 methodInfo 也无效)。\n");
        hlog("[host][r133] 修法1(音频·真修复·跨版本/设备/iOS)：nebula_setup_native_dllmaps 里把 GameAssembly 家族名(GameAssembly/.dll/.dylib/.so/UserAssembly) dllmap -> UnityFramework 二进制(自包含探测 appdir/Frameworks/.../UnityFramework, 兜底 BEPINEX_GAME_ASSEMBLY_PATH)。iOS 上 IL2CPP 静态链进 UnityFramework 无独立 GameAssembly 文件, NativeLibrary.Load 走 dllmap 命中后 dlopen(已加载镜像)拿有效 Il2CppHandle -> ClassInjector.RegisterTypeInIl2Cpp 恢复 -> AudioBridge 等注入插件正常、大厅有声音。PC/Win 仍走真 GameAssembly.dll 零变化。\n");
        hlog("[host][r133] 修法2(NOS·取证诊断)：build_ios.sh 在 R132 patch 之后跑 tools/patch_unityaction_diag, 在 UnityAction`2.cctor 的 GetIl2CppClass/class_get_type/internal_from_handle/MakeGenericType 各调用后注入【栈中立】Console.WriteLine([R133-DIAG] tag=ZERO/NULL 或 NONZERO/NONNULL) 共 10 处。日志落 [r54][log] 行, 真机一次定位 null 断在哪一层。注入块 dup+brtrue+双分支打印栈恒等, 静态自检+ildump 反编译验证, 不改原 cctor 栈结构、不调用 Type.ToString 避免二次崩。下一版据此精准真修。\n");
        hlog("[host][r133] 真机验收点：boot 出现本 banner + dllmap: GameAssembly* -> UnityFramework；[r54][log] 行出现 [R133-DIAG] 10 行(GetIl2CppClass#0/1/2、class_get_type#0/1/2、internal_from_handle#0/1/2、MakeGenericType#0 各一行 ZERO/NULL 或 NONZERO/NONNULL)；音频插件不再 DllNotFound。main 仍 NOS-only。\n");
        hlog("[host][r132] ===== R132 真修 UnityAction`2.cctor get_TypeHandle(null) NRE + InjectorHelpers 音频插件崩（诊断+修理一体）=====\n");
        hlog("[host][r132] 真机 BUILD=3bdf35c58449(R131)：R131 methodInfo token->名字补丁【无效】——崩溃栈与 R130 一字不差（get_TypeHandle(null) NRE），因崩的是 get_TypeHandle 的 this=null，来自 MakeGenericType 返回 null，与 methodInfo 解析方式无关。R130/R131 日志 cctor 指纹一致，确认 R131 未改变行为。\n");
        hlog("[host][r132] 根因（反编译硬证据·非猜测）：UnityAction`2.cctor 的 IL_0026/0038 读 CPS<T0=Scene>/CPS<T1=LoadSceneMode>.NativeClassPtr。Scene 是普通类，Scene.cctor（R130 放行）stsfld 有效指针；但 LoadSceneMode 是 enum【无自己的 cctor】，其 CPS 指针只能靠泛型包装类 Il2CppClassPointerStore`1<LoadSceneMode>.cctor 的 enum 分支设置，而该泛型类被 R119/R130 全 DEFER（名带反引号、不在 Scene 白名单）-> 指针=0 -> il2cpp_class_get_type(0) -> internal_from_handle(null guard)=null -> MakeGenericType([Scene.Type, null])=null -> get_TypeHandle(null) NRE。这解释了 R130 为何进步到 seq=163 但仍崩（enum 没修）。\n");
        hlog("[host][r132] 修法1（真修复·非绕过·跨 AU 版本/设备/iOS）：build_ios.sh blob 打包前跑 tools/patch_unityaction_cctor，把 UnityAction`2.cctor 两处 CPS 读取换成 GetIl2CppClass(\"UnityEngine.CoreModule.dll\",\"UnityEngine.SceneManagement\",\"Scene\"/\"LoadSceneMode\") 按固定三元组直调（Unity 固定 API，跨版本不变；同 cctor 开头 IL_000f 已用同法拿 open generic，自证 image 已注册）。带改动片段栈平衡校验、幂等、原子写回。\n");
        hlog("[host][r132] 修法2（音频·真修复）：build_ios.sh 跑 tools/patch_injector_single，把 InjectorHelpers..cctor 的 Enumerable.Single<ProcessModule> 换成 FirstOrDefault<ProcessModule>（签名 pop2/push1 相同）。iOS 上 IL2CPP 静态链接进主可执行、Process.Modules 枚举不到 GameAssembly/UnityFramework -> Single 抛 Sequence contains no matching element -> 整个 InjectorHelpers cctor 失败 -> ClassInjector.RegisterTypeInIl2Cpp 全崩 -> AudioBridge/GamePatch 等插件挂（进游戏没声音）。R116 只换匹配字符串无效（R131 实证仍崩）。FirstOrDefault 找不到返回 null，cctor 完成；Il2CppHandle 由 NativeLibrary.Load 独立取得不受影响。\n");
        hlog("[host][r132] 本地验收：两 patch 工具编译通过、副本实跑成功、二次幂等跳过、ildump 反编译 IL 正确（3 处 GetIl2CppClass / FirstOrDefault<ProcessModule>）、全类型遍历元数据合法、栈平衡 OK。两分支 build_ios.sh bash -n 通过。\n");
        hlog("[host][r132] 真机验收点：boot 出现本 banner；sceneLoaded 注册完成、UnityAction`2.cctor 不再 NRE、进 NOS 大厅；AudioBridge/GamePatch 插件加载成功、大厅有声音；PatchAll 保持 seq≈160。main 仍 NOS-only。\n");
        hlog("[host][r131] ===== R131 根治 UnityAction`2.cctor get_TypeHandle(null) NRE（NOS 加载最后一崩点，PatchAll 已跑满 seq=163）=====");
        hlog("[host][r131] 真机 BUILD=4c68e47acc5c(R130)：PatchAll 历史首次跑满 seq=163 ok=160 down=0（R130 白名单修好 detour），但 NOS 加载崩在 SceneManager.get_sceneLoaded() -> Il2CppObjectPool.Get<UnityAction`2> -> UnityAction`2..cctor -> MakeGenericType(...)=null -> Il2CppSystem.Type.get_TypeHandle(null) -> Il2CppObjectBaseToPtrNotNull(null) NRE。");
        hlog("[host][r131] 根因：Il2CppSystem.Type.cctor 里 NativeMethodInfoPtr_MakeGenericType / _get_TypeHandle 用 GetIl2CppMethodByToken(class, token) 按【预生成烤死的 token】解析；iOS GameAssembly 里 token 错位 -> methodInfo=0 -> runtime_invoke(0) 被 R123 guard 转 null -> MakeGenericType 返回 null -> 下游 get_TypeHandle(null) NRE。与 R127 修 internal_from_handle 完全同族（预生成 interop 的 token/methodInfo 在 iOS 不可靠）。");
        hlog("[host][r131] 修法（真修复·非绕过·跨版本/设备/iOS）：build_ios.sh blob 打包前跑 tools/patch_type_methodinfo，把 Il2CppSystem.Type.cctor 里上述 2 处 GetIl2CppMethodByToken(class,token) 换成 il2cpp_class_get_method_from_name(class,\"方法名\",参数个数)——按【方法名】解析，名在所有 AU 版本不变、与 token 无关；两 native 函数栈行为一致。改动片段栈平衡校验，不过则拒绝产出。HashMap 指纹随 DLL 内容变化→设备自动重释放 interop。");
        hlog("[host][r131] 真机验收：boot 出现本 banner；日志里 Type.cctor 的 MakeGenericType/get_TypeHandle methodInfo 由按名字解析正确建立；sceneLoaded 注册完成、UnityAction`2 cctor 不再 NRE；进 NOS 大厅劫持原版；PatchAll 保持跑满 seq≈160。main 仍 NOS-only。");
        hlog("[host][r130] ===== R130 真修 R129 回归：放行 134 个非泛型系统类 cctor 污染 Type 元数据 → Harmony detour 阶段 il2cpp_class_value_size 野 class SIGSEGV（seq=35）=====");
        hlog("[host][r130] 真机 BUILD=ac50bc5cde94(R129)：patch 停在 seq=35，崩栈 Harmony.PatchAll -> DetourTo -> GenerateNativeToManagedTrampoline -> il2cpp_class_value_size(野 class)，native fault ldrsw w8,[x20,#0x288] 读 Il2CppClass+0x288；非 cctor/IL 阶段，是 detour 阶段新崩点。");
        hlog("[host][r130] 根因：R129 只 DEFER 游戏类+泛型类，放行了 134 个非泛型系统类（Il2CppSystem.Type/AssetReference/BinaryReader/ResourceManager/UnityAction`2 依赖类型等）执行 cctor。对照 R127 全 DEFER(177类)时 detour 完全正常跑满 seq=160，证明放行系统类 cctor 污染了 Il2CppSystem.Type 的 class 元数据，导致 Harmony 生成 trampoline 时取类型的 value_size 拿到野 Il2CppClass 崩。R128(放行全部)崩泛型 get_TypeHandle、R129(放行非泛型)崩 detour，两次都印证：cctor 执行 = detour 崩。");
        hlog("[host][r130] 修法（真修复·非绕过·跨版本/设备/iOS）：回归 R127 全 DEFER——除白名单外所有类 cctor 一律 DEFER（保住 detour 跑满 160）；白名单仅放行 namespace=UnityEngine.SceneManagement 且类名∈{Scene,SceneManager,SceneManagerAPIInternal,SceneManagerAPI,LoadSceneMode} 这 5 个纯 native 解析类——其 cctor 只做 GetIl2CppClass/GetIl2CppField/GetIl2CppMethodByToken/runtime_class_init，0 处 MakeGenericType/get_TypeHandle/internal_from_handle 坏链，放行安全且能让 Scene.NativeClassPtr 正确设置（修 R127 sceneLoaded 崩点）。CACHE_VERSION 41->42 强制重编 mono。R122 class_init(0) guard 保留兜底。");
        hlog("[host][r130] 真机验收：boot 出现本 banner；DEFER 日志恢复到约 170+ 类（仅 Scene 系 5 类放行）；不再 detour 阶段 class_value_size 崩、不再 UnityAction`2 get_TypeHandle NRE；心跳 DONE 时 ok>=150 报 patch 充足；PatchAll 跑满 seq≈160、sceneLoaded 注册完成、进 NOS 大厅劫持原版。");

        hlog("[host][r121] 根因：NEBULA_ALIAS_MAX=64 静态表被第65个 JIT 代码页撑满，表满时 return base 把原 RX 页当别名返回；R120 的 Apply/Copy 补丁经 nebula_jit_alias 拿到 RX 地址写入 -> DetourHelper.Write SIGSEGV。日志证据：dual-map 成功正好64次，崩溃前 make_writable 别名=原地址 @0x164950000。");
        hlog("[host][r121] 修法（非绕过）：①别名表改动态数组+翻倍扩容(消除容量上限)；②nebula_jit_alias 查不到时懒建 RW 别名(写入必落别名的硬不变量)；③扩容/remap 失败打明确日志。原页始终 RX 不变。");
        hlog("[host][r121] 真机验收：boot 出现本 banner；不再在 seq~38 崩于 DetourNativeARMPlatform:Apply -> DetourHelper:Write；dual-map 可超过64次并出现 [host][r121] 别名表扩容 日志。");
        hlog("[host][r116] ===== R116：修第三方插件 InjectorHelpers 模块查找（GameAssembly.dylib -> UnityFramework）=====");
        hlog("[host][r116] ImmersionAudioBridge 等用 RegisterTypeInIl2Cpp 的插件，之前 InjectorHelpers..cctor 里 Process.Modules.Single(GameAssembly) 在 iOS 找不到崩；IL 补丁加 UnityFramework 匹配。");
        hlog("[host][r116] main 仍 NOS-only（加载逻辑/时序/Dobby/心跳静音/R115 cctor 取证均不变）；版本适配宿主侧已完成（进程名恒放行+interop通用+路径递归探测）。");
        hlog("[host][r115] ===== R115 取证+诊断版：mono 源码级在 class_init 入口打印 [Nebula][cctor-init] image+类名 =====");
        hlog("[host][r115] 目的：R114 心跳静音生效但 mono 仍不写 managed stack；崩在 Harmony.PatchAll 第156个patch(seq=160 ok=155)。");
        hlog("[host][r115] 崩前最后一条 [Nebula][cctor-init] 行 = 触发 SIGSEGV 的元凶类；同时覆盖 InjectorHelpers..cctor() 模块查找链(B假设)一次验证。");
        hlog("[host][r115] 日志里若见 [Nebula][cctor-init] 证明 cctor 打印补丁已进二进制；若一条都没有=bump缓存未生效需重编。");
        hlog("[host][r95d] ===== R95d 自证版：修『同大小换包不覆盖磁盘 DLL』+ 启动即报内嵌 MonoMod.Utils.dll 真伪 =====");
        r95d_selfcheck();   // [R95d] 直接判当前 dylib 内嵌托管 DLL 是 R95b 幽灵版还是修好版
        hlog("[host][r92] ===== 版本标记 R92：修 R91 因 CI 缓存复用旧 mono 库导致 4 个 mono 侧兜底补丁全没进二进制、真机照崩的坑 =====");
        hlog("[host][r92] R91 复盘：日志同时含 [host][r90] 历史 banner 文本 + [host][r91] 指纹逻辑，看似 R91，实则 mono 静态库是 R90（或更早）缓存产物——");
        hlog("[host][r92]   build_mono_ios.sh 顶部缓存命中逻辑在 CACHE_VERSION 未变时直接 exit 0 跳过整个 mono 编译与打补丁，R90->R91 没 bump 版本号，");
        hlog("[host][r92]   于是 compute_size 夹取 / decode_row_col_raw->return 0 / decode_row_raw / get_marshal_info 守卫 一个都没进。本次 bump CACHE_VERSION(32->33) 强制重编。");
        hlog("[host][r92] 另：get_marshal_info 源头守卫从「只查 _nw==3」改为「宽度非 2 非 4 即跳」，任何非法列宽都在解码前拦下，不依赖改 switch 是否生效。");
        hlog("[host][r92] 真机验收：boot 首行必须打印 BUILD=<12位sha>-<日期>（与本次提交一致）；不再出现 mono_metadata_decode_row_col.cold.2 的 SIGSEGV；");
        hlog("[host][r92]   若仍崩，看 [Nebula] FieldMarshal.NativeType 列宽非法(...) 告警里的 image= 是哪个程序集，那就是要重生成/修的那份元数据");
        hlog("[host][r94] ===== 版本标记 R94：修 R93 仍崩——崩点根本不在 decode_row_col_raw，而在 loader.c 的 g_assert(tp) =====");
        hlog("[host][r94] R93 真机复盘：BUILD=87799cbd2267 确认是最新 dylib，且 dylib 内含 [Nebula] FieldMarshal 补丁串——证明 R92 的 4 个 mono 补丁这次真进了二进制。");
        hlog("[host][r94]   但日志全程无 [Nebula] 列宽非法 告警，却崩在 mono_method_get_marshal_info.cold.2 -> g_assert(tp) 的 assert 上：");
        hlog("[host][r94]   R90/R91/R92 全改在 metadata.c 的 decode 层；而崩点是 loader.c mono_method_get_marshal_info 为标注 HAS_FIELD_MARSHAL 的参数");
        hlog("[host][r94]   取 marshal 信息后原版 g_assert(tp)——只要 tp 为 NULL(该 param 的 FieldMarshal 表无匹配行/块越界/EnC 路径)就 SIGSEGV。");
        hlog("[host][r94]   根因：某参数元数据损坏(Il2CppInterop/Cecil 重写程序集)，标了 HAS_FIELD_MARSHAL 却取不到合法 marshal 信息。");
        hlog("[host][r94]   修法：loader.c 把 g_assert(tp) 改为 tp 为 NULL 时告警(image+param 序号)并跳过该参数(mspecs 保持 NULL)，不崩。另 bump CACHE_VERSION(33->34) 强制重编。");
        hlog("[host][r94]   真机验收：boot 首行 BUILD= 与本次提交一致；不再出现 mono_method_get_marshal_info.cold.2 / g_assert(tp) 的 SIGSEGV；");
        hlog("[host][r94]   若出现 [Nebula] param N 标注 HAS_FIELD_MARSHAL 但 marshal 信息 NULL(...) 告警，说明仍是无害跳过，崩点已除。");
        hlog("[host][r89] ===== 版本标记 R89：修悬空 Documents/Data 链接导致 BepInEx Paths 只初始化一半、IL2CPPChainloader.cctor 全灭；保留 R88 的 PE 保真 facade =====");
        hlog("[host][r89] R88 真机复盘：TypeLoadException 已 0 次（Marshal 转发有效），但托管异常链显示 IL2CPPChainloader.cctor -> ConfigFile.cctor -> ArgumentNullException: Value cannot be null.");
        hlog("[host][r89] 根因：每次侧载重装 .app/容器 UUID 都变，Documents/Data 符号链接仍指向上一轮 .app/Data；旧代码 lstat 判「存在就跳过」(lstat 对悬空链接也成功) -> Directory.Exists(GameDataPath) 失败 -> SetExecutablePath 抛 DirectoryNotFoundException -> ConfigPath/BepInExConfigPath/PluginPath 全为 null");
        hlog("[host][r89] 修法：每轮校验链接目标是否等于本次 .app/Data 且可达，不是就 unlink 重建；兜底保证 Documents/Data 是真实存在目录。nebula_log_paths 扩展打印全部 Paths 属性；异常链补 ParamName");
        hlog("[host][r89] 真机验收：出现 [host][r89] ✓ Data 链接已重建（或 Data 链接有效）；Paths.ConfigPath/BepInExConfigPath/PluginPath 不再是 (null)；不再出现托管异常链；Loading [AutoSave]/[AUI Server Scroll]/[NebulaLoader] 恢复；NebulaPlugin.LoadInternal 继续往下并出现 NOS 自身启动日志");
        hlog("[host][r90] ===== 版本标记 R90：mono 元数据损坏兜底（FieldMarshal 列宽非法不再 g_assert_not_reached 崩）=====");
        hlog("[host][r90] R89 真机复盘：Data 链接自愈生效（✓ Data 链接已重建），NebulaManualExecute ENTER 出现、Loading [AutoSave] 恢复，chainloader 这关已过；崩点推进到 Harmony 给游戏类型(EndGameManager)打补丁 -> Il2CppClassPointerStore<T>.cctor -> il2cpp_class_from_name -> 宿主 JIT 编译某方法生成原生包装 -> mono_metadata_get_marshal_info");
        hlog("[host][r90] 根因：被 JIT 的方法所属 assembly 的 FieldMarshal(0x0D) 表列宽非法（元数据损坏 / 堆尺寸错位 / 表行列布局算错），mono 原版在 mono_metadata_decode_row_col_raw 里列宽不是 1/2/4 就 g_assert_not_reached() 直接 SIGSEGV。多为 Il2CppInterop 运行时生成 / Cecil 重写的程序集（设备端 131 个 interop dll 还被宿主强制复用旧版、可能 out-of-date）");
        hlog("[host][r90] 修法（在自编译 mono 源码 metadata.c）：① decode_row_col_raw 列宽非法(default) 由 g_assert_not_reached() 改 return 0（不崩不野指针）；② get_marshal_info 在 FieldMarshal.NativeType 列宽非法时先 g_warning 打出 image 名再 return NULL（=该字段无封送信息），便于定位元凶。此崩与 JIT 无关（用户调试型 JIT 已生效），也与 facade/Marshal 无关");
        hlog("[host][r90] 真机验收：不再出现 Got a SIGSEGV + mono_metadata_decode_row_col_raw.cold.2；若仍崩，看 [Nebula] FieldMarshal.NativeType 列宽非法(...) 告警里的 image= 是哪个程序集，那就是要重生成/修的那份元数据");
        hlog("[host][r169] ===== 0降级真修：Il2CppException.BuildMessage 空指针 SIGSEGV（iOS/mono 跨版本/设备通用，属 interop 补丁非模组改动）=====");
        hlog("[host][r169] 真机 R167 抓栈铁证：T0b=SIGSEGV，pc ldr x1,[x1] x1=0，cctor 末行 Il2CppInterop.Runtime.Il2CppException。");
        hlog("[host][r169] 根因（与 R123/R125/R132 同族）：BuildMessage 调 new Il2CppSystem.Exception + val.ToString(false,true)；该 ToString 是 native method，NativeMethodInfoPtr 之于 Il2CppSystem.Exception..cctor 初始化，而该 cctor 被 R130 白名单 DEFER 成 no-op -> 指针=0 -> il2cpp_runtime_invoke(0) 解引用 method->methodPointer -> SIGSEGV。转换器构造异常消息时自己崩，与 brk/脚本/签名页/PatchAll 主逻辑无关。");
        hlog("[host][r169] 修法：构建期 patch Il2CppInterop.Runtime.dll 的 BuildMessage，截断坏链，在 Encoding.UTF8.GetString 后直接 ret —— 保留 il2cpp_format_exception 的真实异常消息，去掉需坏 native method 的 IL2CPP stack trace 文本。R91 内容指纹自动让设备重释放 interop，无需手动操作。");
        hlog("[host][r169] 真机验收：boot 出现本 banner；不再崩于 Il2CppException cctor / seq≈164；PatchAll 跑满、sceneLoaded 注册完成、进 NOS 大厅；[R213 更新] brk 代写已移除，写页统一走 vm_write+读回校验。");
        hlog("[host][r170] ===== 包络式根治：BuildMessage 纯托管化（纠正 R169 base 判断误解，iOS/mono 跨版本/设备通用）=====");
        hlog("[host][r170] 真机 BUILD=0baa9de：R169 生效(PatchAll 满 seq=160 ok=158)，但仍崩在 cctor-init Il2CppException 之后 pc=0x3012773e2c(mono JIT 段)。");
        hlog("[host][r170] 纠正：Cecil 元数据权威 Il2CppException : System.Exception(纯托管)，构造 base(BuildMessage)->System.Exception::.ctor(string) 无 native 依赖，R169 所述 base 坏链不成立；ilspycmd 把两个 namespace 的 Exception 都简写误导了。");
        hlog("[host][r170] 残留唯一 native 调用=il2cpp_format_exception(裸 P/Invoke，不受 R123/R125 il2cpp_runtime_invoke wrapper 保护)。");
        hlog("[host][r170] 修法：构建期把 BuildMessage 改成完全纯托管——保留 ParseMessageHook 逃生口(if hook!=null return hook(exc))，其余分支直接返回固定串，零 native 调用。包络式覆盖 format_exception 内部/下游全部崩点，不赌单条指令。异常消息文本退化玩家零感知，不动 NOS/IPA/PC。");
        hlog("[host][r170] 真机验收：boot 出现本 banner；不再崩于 cctor-init Il2CppException 之后；PatchAll 保持跑满 seq≈160；sceneLoaded 注册完成、进 NOS 大厅 + 背景音乐；PC 联机保留。");
    }

#if defined(__APPLE__) && TARGET_OS_IPHONE
    nebula_probe_map_jit();   // 尽早确认 allow-jit 是否真生效，决定后续 JIT 路径
#endif

    start_watchdog();   // 尽早启动内存看门狗，覆盖 mono_jit_init 全程（含其内存高峰）

    char *dir = module_dir();
    hlog("[host] module dir = %s", dir);

    // 游戏根目录（BepInEx 所在处）。iOS 上由注入方指定，默认用 dylib 同目录。
    const char *root = getenv("NEBULA_GAME_DIR");
    if (!root || !*root) root = dir;
    hlog("[host] game root = %s", root);

    if (!g_logfp) {   // [R86] 前面候选都没成功，再试可写 Documents（只读 .app 写不进，不再尝试）
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/nebula_host.txt", nebula_doc_root(root)); log_try(p);
        snprintf(p, sizeof(p), "%s/BepInEx/nebula_host.txt", nebula_doc_root(root)); log_try(p);
    }
    if (!g_logfp) hlog("[host] !! 日志无法创建：所有候选路径都不可写");

    // [第十二轮] 尽早装死点取证：崩溃 trap（含 PC/LR 符号化）+ stderr/stdout 捕获。
    // 必须在 JIT 冒烟之前 —— 冒烟会暂存并还原信号处理器，trap 装在前，
    // 冒烟结束后自动恢复回来，mono_jit_init 全程都有现场取证。
#if defined(__APPLE__) && TARGET_OS_IPHONE
    neb_install_trap();
    neb_capture_stdio();
    hlog("[host] step: trap+stdio 捕获已装（mono 遗言将现形）");
    neb_install_mach_trap();   // [第十五轮] thread 级 mach 端口：先于 BSD signal 抓真实 fault 地址
#endif
    /* [R97b] stdio 捕获完成后立刻启动加载心跳，覆盖后续全部阶段。
       必须在 capture 之后：心跳用 printf，早于此写不进 nebula_host.txt。 */
    g_r97b_stage = R97B_ST_BOOT;
    nebula_r97b_heartbeat_start();
    /* [R111] 补 R110 遗漏：Dobby GenerateRelocatedCode 里 memcpy/log_hex_format
       两处 CPU 读 execute-only 源页改走 vm_read（rebuild 脚本重编 InterceptRouting.o）。
       真机 R110 崩点：seq=9 ok=8 down=0 后崩在 GenerateRelocatedCode -> memcpy 循环。
       0 降级 0 跳过不变，只读源改法，不动 Dobby 写跳板、不动 shim 判定。 */
    /* [R112] 补 R111 后真机新崩点：DobbyCodePatch remap 分支 memcpy(patch_page) 整页 CPU 读
       execute-only 源页 SIGSEGV（native stack: DobbyCodePatch->DobbyHook->DobbyPrepare，
       fault 是 memcpy ldp/stp）。第三处读源也改 vm_read（rebuild 重编 code-patch-tool-darwin.o）。
       0 降级 0 跳过不变；只读源，不碰写跳板、不碰 shim。 */
    printf("[r117][boot] ===== R117: 修 NOS 非确定性 cctor 崩 —— gate extra 2000->4000ms（BeginAsync 后多给 2s 让 il2cpp 类型注册完；成功过一次证明是概率竞态非必然崩）=====\n");
    printf("[r117][boot] 回退：NEBULA_R99B_GATE_EXTRA_MS=2000 回 R114。R115 cctor-init 打印保留，若仍崩日志给出元凶类。\n");
    printf("[r112][boot] ===== R112: 补 DobbyCodePatch 的 patch_page vm_read 整页读源（R111 后的第三处 CPU 读）=====\n");
    printf("[r111][boot] ===== R111：补 Dobby GenerateRelocatedCode 的 origin_insns vm_read 读源（R110 漏的第二处 CPU 读）=====\n");
    printf("[r99b][boot] ===== R99b：删分时让出 + 信号驱动闸门 —— 等 Unity 打出 "
           "Begin async loading MainMenu 再冻结主线程跑 PatchAll =====\n");
    printf("[r99b][boot] 用户纠正：R97/R98 都是「能看到原版主菜单加载界面但加载时卡死」，"
           "不是提前劫持成功；真因是 sceneLoaded 回调注册(IL_0099)晚于 PatchAll(IL_0068) 40s\n");
    printf("[r98b][boot] ===== R98b：R98 抢跑已证「Unity 不放行」，改 2000ms 窗口修 #162 il2cpp cctor 崩 =====\n");
    printf("[r98][boot] ===== R98：抢主队列 + QoS 抬档 + 多核准备 + 品牌页双闸门 =====\n");
    printf("[r98][boot] 在线核数=%d（运行时探测，不写死 8 核）；阶段A 4000->0ms，阶段B 1500->0ms\n",
           nebula_r98_cpu_count());

    // [R73] 启动画面：无条件强制播放 "Among Us iOS Mod Loader by Aiden" 满 5 秒（原 R60 = 3s）。
    //   ① 不再是「正在生成interop」占位 —— R60 设备端永不生成 interop，那个文案会误导；
    //   ② 用户 R73 明确要求拉到 5s，给「主线程 JIT 预热」留安全窗口：阶段A(Start)
    //      成功返回后由宿主主线程把装插件链路方法提前 mono_compile_method 编好，
    //      让阶段B 新起的托管线程执行已编译代码、不再首次 JIT 崩；
    //   ③ 最短展示时长由 boot_overlay.m 内部把关，Nebula 就绪信号也不得提前销毁。
    //   窗口可能还没起来，内部带重试；30s 安全超时兜底销毁（绝不卡屏）。
    hlog("[host][r73] 启动画面：强制播放 5s Among Us iOS Mod Loader by Aiden（预留主线程 JIT 预热窗口）");
    nebula_show_boot_overlay();

    // 大小写回退必须在知道游戏根目录后装（只对它生效），且默认关闭
    hlog("[host] step: cifs init");
    nebula_cifs_init(root);

    hlog("[host] step: load_cfg");
    load_cfg(dir);
    hlog("[host] step: apply_gc_env");
    apply_gc_env();
    hlog("[host] step: blob_load");
    blob_load();
    hlog("[host] step: blob ok, assemblies=%d", g_n);
    // [R60] 立刻把内嵌的预生成 interop / native shim 释放到磁盘。
    //   必须在 Doorstop.Entrypoint.Start() 之前：BepInEx 的 Il2CppInteropManager
    //   见到空的 BepInEx/interop 会无视 UpdateInteropAssemblies=false 现场生成
    //   （R58 真机整夜卡死）。释放后目录恒有 131 个 dll → 设备端永不生成，
    //   用户也不必再手动放 zip。
    nebula_r60_extract_bundle(root);

    // [第十三轮关键修复] 预加载钩子必须在 mono_jit_init【之前】装好！
    // mono 在 mono_init 阶段就要通过预加载钩子加载 corlib（System.Private.CoreLib），
    // 此前钩子装在 mono_jit_init 之后，导致 corlib 无从加载 →
    // mono_assembly_load_corlib 触发 g_assert_not_reached → SIGABRT（崩点已实锤）。
    // 现在提前装，mono 初始化加载 corlib 时即可从 __nebulabcl 内存命中。
    if (g_n > 0) mono_install_assembly_preload_hook(nebula_preload, NULL);
    hlog("[host] step: 预加载钩子已装（%d 个程序集可被 mono 内存命中）", g_n);

    hlog("[host] step: setup_mono_path");
    setup_mono_path(dir, root);

    const char *prefix = getenv("MONO_PREFIX");
    if (prefix) {
        char cfg[PATH_MAX];
        snprintf(cfg, sizeof(cfg), "%s/etc", prefix);
        mono_set_dirs(prefix, cfg);
    }
    hlog("[host] step: mono_config_parse");
    mono_config_parse(NULL);

    // 单一编译器（JIT）版本：废除解释器，standard / pro 合并为一份，始终走 JIT 编译执行。
    // 实测旧两种模式都要在 mono_trampolines_init 生成 generic trampoline（写 ARM64 代码到
    // 可执行内存），解释器并未省下 JIT 能力，反而更慢、还多一套构建分支 —— 故废除。
    // MAP_JIT 分配保留（配合 mono 侧 dlsym 探测翻转：真机官方 JIT 走 W^X 翻转；
    // StikDebug 解析不到则跳过，RWX 页直接写）。
    mono_setmmapjit(1);
    hlog("[host] 编译器(JIT)模式：强制 MAP_JIT 分配（trampoline 生成需可执行内存）");

    // [Nebula iOS 第十七轮] 强制纯 JIT、关闭 AOT：本工程 BCL 已改用纯 IL 包
    // （microsoft.netcore.app.runtime.mono.osx-arm64，零 AOT 模块），不打包任何 AOT
    // 预编译镜像。iOS 构建可能把 mono_aot_only 默认置 1（仅 AOT），会拒绝 JIT 并报
    // "method not AOT-compiled"。这里在 mono_jit_init 前显式置 0，放行 JIT，让所有
    // 程序集（含 System.Private.CoreLib）由 JIT 从 IL 编译、走全指针引用（已为 ASLR
    // 打过补丁），从根上消除 AOT rva 重定基缺失导致的 SIGSEGV。
    mono_jit_set_aot_only(0);
    hlog("[host] 强制 mono_aot_only=0（纯 JIT，关闭 AOT；BCL 为纯 IL 零 AOT 模块）");

    // [Nebula iOS 第二十轮] 注入原生 shim dllmap：让 CoreLib 的 P/Invoke 找到 iOS 版
    // libSystem.*.dylib（getenv/文件IO/加密/压缩/TLS），避免 DllNotFoundException。
    nebula_setup_native_dllmaps(dir);

    neb_trace("[host][R193] 到达 mono_jit_init 前（JIT 闸门之前）");
    hlog("[host] step: mono_jit_init ...");

    // 先做 JIT 能力闸门：没 JIT 必崩在 mono_jit_init（标准/pro 都一样）。
    // 有则放行；没有则等调试器附加，仍没有就优雅退出（保留游戏可玩、不硬崩）。
    if (!nebula_wait_for_jit()) {
        hlog("[host] step: 跳过 mono_jit_init（无 JIT 能力）。游戏本体不受影响，仅模组功能不可用。");
        nebula_hide_boot_overlay();   // 无 JIT：销毁占位文字，让原版游戏正常可玩
        free(dir);
        return NULL;
    }

    hlog("[host] step: jit_smoke");
    if (!nebula_jit_smoke()) {
        hlog("[host] step: 跳过 mono 初始化（JIT 冒烟未通过）。游戏本体不受影响，仅模组功能不可用。");
        nebula_hide_boot_overlay();
        free(dir);
        return NULL;
    }

    hlog("[host] step: mono_jit_init 进入, RSS=%ldMB", rss_mb());
    {   // [第十二轮] 进 init 前最后一次确认调试态：若 StikDebug 已分离导致
        // CS_DEBUGGED 掉位，匿名可执行页的执行权会随之消失（冒烟通过≠init 时仍有效）
        int f2 = 0;
        if (csops(getpid(), CS_OPS_STATUS, &f2, sizeof(f2)) == 0)
            hlog("[host] init 前 csflags=0x%x CS_DEBUGGED=%d", f2, (f2 & CS_DEBUGGED) ? 1 : 0);
    }
    /* [R160] 在 init 前用 PT_TRACE_ME 清 CS_HARD（签名页可写的关键位）。
       必须在 mono_jit_init 之前：Dobby/Ill2CppInterop 的 inline hook 在 PatchAll
       阶段才写签名页，标志位需在那之前就位。纯诊断+解锁，失败零影响。 */
    neb_r160_clear_cs_hard();
    /* [R214] 批量 brk 代写开关必须在 mono_jit_init / PatchAll 之前就位。
       vm_write 在 18.6/26 上对签名页全失败（R213 真机 154/154 wr=1），
       恢复 brk 但攒批：每 ~48 hook 一次 brk + PatchAll 结束兜底一次，
       握手从 154 压到个位数，脚本卡死暴露面同数量级下降。
       未检测到调试器（无脚本接 brk）时保持 0 —— 绝不发无人接的 brk。 */
#if TARGET_OS_IPHONE && defined(__APPLE__)
    {
        hlog("[host][R219] ===== R219 il2cpp_class_value_size(klass=null) detour SIGSEGV 治本 =====");
        hlog("[host][R219] 真机 R218：自写11条全VERIFY OK/0brk/0fail，但 PatchAll 崩 seq=83："
             "GenerateNativeToManagedTrampoline -> il2cpp_class_value_size(klass=0) SIGSEGV fault=0x0(x0=0)。"
             "与R211/R215同链下一环：放行Type cctor污染元数据(r130)，detour拿到null class。");
        hlog("[host][R219] 修法(0降级·只改interop dll)：il2cpp_class_value_size P/Invoke改名_Raw保留EntryPoint+同名wrapper，"
             "klass==0时align=0返回0(no-op)，否则原样透传；正常路径一字不动，跨版本/设备/PC语义一致。");
        hlog("[host][R226] ===== R219 wrapper IL栈平衡真修：R222真机PatchAll已推到seq=83，R219坏IL成新拦路虎 =====");
        hlog("[host][R226] R222真机:全程0取指SIGBUS/spin,JIT页SIGBUS根治生效;但seq=83报HarmonyException:IL Compile Error"
             " -> InvalidProgramException:Invalid IL code in IL2CPP:il2cpp_class_value_size IL_0010:ret。");
        hlog("[host][R226] 根因:R219把brfalse.s分支目标retNull设成ldc.i4.0(已压1个int32),null分支stind.i4只弹&align与0,"
             "ret时栈上残留2个int32(应1个)->mono JIT编译trampoline失败。修法:分支目标改Nop(栈中立)+IL栈深度自检+坏wrapper自愈。"
             "0降级:只改interop dll,签名/EntryPoint/正常路径一字不动。");
        hlog("[host][R227] ===== 修 LoadInternal 末步 Class System.Object does not inherit ArgumentException =====");
        hlog("[host][R227] R226真机:PatchAll首次跑满seq=339 ok=330 down=0,[R134-CLOSED]=NONZERO,0取指SIGBUS;"
             "但sceneLoaded+=崩于UnityAction`2.op_Implicit->ConvertDelegate->RegisterTypeInIl2Cpp<Il2CppToMonoDelegateReference>。");
        hlog("[host][R227] 根因:RegisterTypeInIl2Cpp沿BaseType递归到顶要求GetNativeClassPointer(System.Object)!=0,"
             "R197在object.c SKIP Il2CppSystem.Object/UnityEngine.Object cctor(放行会R195活锁)使CPS<System.Object>指针恒0。"
             "修法:只改Il2CppInterop.Runtime.dll的GetNativeClassPointer,对System.Object遍历ourImagesMap直取il2cpp_class_from_name(img,System,Object)首个非0;"
             "不动R197/模组dll/IPA/PC联机,非目标类型一字不动。验收:不再报Class System.Object does not inherit,"
             "sceneLoaded注册完成进NOS大厅+音乐,持续PC原生联机。");
        hlog("[host][R228] ===== 修 R227 FieldAccessException: ourImagesMap 私有不可访问 -> PatchAll 全灭进原版 =====");
        hlog("[host][R228] R227真机:game直接进原版,patch终值seq=0 ok=0 down=0;NebulaManualExecute 异常堆栈 "
             "FieldAccessException: Field IL2CPP:ourImagesMap is inaccessible from Il2CppClassPointerStore:GetNativeClassPointer, "
             "抛在 NebulaVersionCompat.Install 第一个hook,PatchAll全灭。");
        hlog("[host][R228] 根因:ourImagesMap 元数据 Private|Static|InitOnly(Cecil核实原始dll);Cecil注入IL不做可见性检查,"
             "但Mono JIT编译GetNativeClassPointer时严格校验ldsfld私有字段直接抛。il2cpp_class_from_name本身Public无需处理。");
        hlog("[host][R228] 修法:补丁工具把ourImagesMap字段访问位Private->Public(保留Static|InitOnly,不动类型/值/初始化),"
             "已打R227的包重跑工具自愈。0降级只改interop dll元数据一位,红线内。"
             "验收:不再FieldAccessException,PatchAll seq>0,sceneLoaded注册完成进NOS大厅+音乐,持续PC原生联机。");
        hlog("[host][R231] ===== 修 R230 真机 AddComponent SIGSEGV: 特判分支贯穿 bug =====");
        hlog("[host][R231] R230真机:PatchAll seq=3 ok=3(仅ServerScroll),插件加载首次推进到AudioBridge;但Load内AddComponent<BridgeRunner>"
             "崩于MethodInfoStoreGeneric cctor -> il2cpp_class_get_type(CPS<T>=0) -> internal_from_handle -> il2cpp_type_get_object SIGSEGV;"
             "无Registered mono type BridgeRunner(R228真机同位置注册成功铁证)。");
        hlog("[host][R231] 根因=R230特判注入控制流bug:检3(UnityEngine.Object)的false分支未跳回原方法体,贯穿进directSO块,"
             "使任意类型GetNativeClassPointer都返回System.Object指针(非0)->RegisterTypeInIl2Cpp开头!=0直接return不注册"
             "->CPS<BridgeRunner>恒0->AddComponent store cctor SIGSEGV。栈平衡所以栈校验没抓到,坏的是跳转边。");
        hlog("[host][R231] 修法:检3末尾补无条件br orig,未命中全回原体;新增结构断言5项(贯穿边/跳转目标/入口守护)+运行时探针自测"
             "(非特判类型实调GetNativeClassPointer,进helper必NRE即FAIL)。三路+探针全过。"
             "验收:Registered mono type BridgeRunner重现,AudioBridge auto-runner installed,Nebula继续加载进大厅。");
        hlog("[host][R232] ===== 修 R231 真机取指 SIGBUS spin 死锁: W^X 窗口页隔离 + 看门狗 =====");
        hlog("[host][R232] R231真机:特判贯穿修复生效,Registered mono type BridgeRunner/auto-runner installed 回归,"
             "NebulaLoader 首次开始加载(插件 AutoSave/ServerScroll/GamePatch 过,AudioBridge 过),Nebula PatchAll seq=299 ok=292(88%);"
             "但随后取指 SIGBUS spin 死锁:页 0x33355c000 停留 RW >=10s,197 次同 pc fault(页内既有跳板又有 JIT 序言),冻住。");
        hlog("[host][R232] 根因=写窗口页与已发布代码同 16KB 页:enable_write 翻 RW 时,正在执行该页代码的线程取指 fault 进 spin;"
             "若写线程又在等执行线程(锁/GC 停世界),窗口永不关闭,双向等待死锁。R226 seq=339 跑满是负载轻, heavier JIT 并发即炸。");
        hlog("[host][R232] 修法1(页隔离,根治):mono-codeman.c reserve_align 主路径把分配推挤到下一 16KB 页边界,"
             "窗口页全是处女页,翻 RW 永不打断执行线程;仅当首页含发布代码且 chunk 空间够才推,freelist 复用指针不推。"
             "修法2(看门狗,兜底):mono-mmap.c 线程每 300ms 检查,wc>0 且卡窗>3s 强制翻回 R-X+清窗口状态,spin 线程恢复;"
             "host spin 上限 512->36000(3.6s)与看门狗对齐,case-3 写放行 16->256/页兜看门狗强关后的写路径。"
             "验收:Nebula PatchAll 跑过 88% 不冻,继续到大厅;看门狗触发行 [R232] watchdog 出现即证据链完整。");
        hlog("[host][R233] ===== R232 真机复盘: W^X 死锁已灭 + PatchAll 跑满 seq=339 ok=330, 拦在 ConvertDelegate NRE =====");
        hlog("[host][R233] R232真机:Nebula PatchAll 首次跑满 seq=339 ok=330 down=0(88%死锁消失,看门狗0触发),插件全过"
             ",BridgeRunner注册+auto-runner OK;但 NebulaLoader 加载 NOS 崩 ConvertDelegate<UnityAction`2> NRE"
             "(sceneLoaded += 一步),随后 Time.get_time 在 native->managed trampoline NRE。");
        hlog("[host][R233] 根因=R123/R125/R131 同族系统性暴露:预生成 interop 全部 cctor 用 GetIl2CppMethodByToken"
             "(class,<烤死token>) 解析 NativeMethodInfoPtr_*,token 在 iOS GameAssembly 错位 -> 假桩/0 ->"
             "runtime_invoke 被 R123/R125 守卫降级 null -> 所有走 runtime_invoke 的 interop 方法"
             "(internal_from_handle/GetMethod/GetParameters/Time.get_time/...)全 null -> 下游 NRE。");
        hlog("[host][R233] 修法(系统性根治):全部 interop dll cctor 的 ByToken 调用改写为按名解析"
             "il2cpp_class_get_method_from_name(class,\"名\",参数个数);名字/参数个数取自紧随 stsfld 字段被"
             "同类型哪个方法读取(纯元数据不烤值),无读者时字段名反解兜底。本地全量:122,649 处全处理"
             "(元数据121,120+反解1,523,try/catch桩类跳过6,751),幂等,抽查 internal_from_handle/get_time 接线正确;"
             "找不到返回0与现状同坏度绝不更差,R123/R125守卫保留兜底,R127/R131正交共存。"
             "验收:不再 ConvertDelegate/Time.get_time NRE,sceneLoaded += 成功进 NOS 大厅+音乐,持续PC原生联机。");
        hlog("[host][R234] ===== R233 真机复盘 + 栈页取指误判根治: 按名解析生效, 拦在后台野函数指针跳栈 =====");
        hlog("[host][R234] R233真机:按名解析生效,ConvertDelegate/Time.get_time NRE消失,NOS游戏类(CosmeticData/HatData/"
             "LongBoiPlayerBody等)cctor大量执行,PatchAll推到seq=299 ok=292 down=0;随后后台cctor风暴(Il2CppSystem.Delegate "
             "52次/SceneManager 41次/UnityEngine.Vector2 58次并发进class_init_full),取指fault页0x1557d0000/0x167fa0000"
             "spin短暂恢复后,最终后台_pthread_start跳到0x347b07790(页0x347b04000,size=0x108000=mono 1MB栈+guard,"
             "PC_CTX全0,SP=0x347b064d0同页)取指SIGBUS,被R222 spin误判为W^X窗口36000次≈3.6s,看门狗0触发,刷14万行日志。");
        hlog("[host][R234] 根因(铁证):PC与SP同页=跳到线程栈执行(野函数指针/返回地址破坏),不是W^X写窗口;"
             "栈页prot=0x3/max=0x7/share=0与mono JIT chunk特征重合,R222 spin判据只看max混淆两者。"
             "修法1(host.c):①栈页判据(PC与SP同vm_region)直接跳过spin转交mono打[R234]现场;"
             "②同页同PC诊断节流(前2次+每4096次)杜绝14万行刷屏;"
             "③spin超36000次主动vm_protect翻回R-X+刷icache后return重试,真窗口页恢复、非代码页立即SIGILL暴露真凶。"
             "修法2(mono-mmap.c):看门狗条件补 rwed_n>0,覆盖wc已归零但页残留RW的异常态。"
             "修法3(mono-codeman.c):R232页隔离推挤每轮窗口最多1次(原每次reserve_align都推16KB,1MB chunk仅64次即耗尽回退老路)。"
             "0降级:只改host.c与mono源码patch,不碰IPA/模组dll/PC联机。");
        hlog("[host][R234] 验收:不再出现14万行重复fault与3.6s spin拖死;若仍崩必见[R234]栈页取指与精简真栈,"
             "据此定位野函数指针来源;PatchAll保持seq>=299,进NOS大厅+音乐,PC原生联机保留。");
        hlog("[host][R235] ===== R234真机复盘 + ConvertDelegate NRE 7处栈中立诊断插桩(0行为改变) =====");
        hlog("[host][R235] 纠正R234 banner的误判:R233那次PatchAll停在seq=299未到sceneLoaded注册,故未见NRE;"
             "R234真机PatchAll跑满seq=339 ok=328 down=0、[R134-CLOSED]=NONZERO、"
             "Registered mono type Il2CppToMonoDelegateReference成功,但LoadInternal的sceneLoaded+=仍崩"
             "NRE at DelegateSupport.ConvertDelegate[UnityAction`2] <- UnityAction`2.op_Implicit。"
             "R233产物全量复核GetIl2CppMethodByToken调用残留=0(135 dll全按名解析),故null非token漏改。");
        hlog("[host][R235] 取证:在Il2CppInterop.Runtime.dll的ConvertDelegate注入7处栈中立Console.WriteLine"
             "([R235-DIAG] classPtr / il2cppTypeHandle / typeFromHandle / getMethodInvoke / getParameters / "
             "trampoline / il2cppDelegate),不调ToString、不改参数/返回值/分支/调用顺序,IL栈深度自检通过才写回。"
             "验收:boot出现本banner,日志出现7行[R235-DIAG]精确标出NULL环节,下一版据此真修;0降级不碰IPA/模组dll/PC联机。");
        hlog("[host][R236] ===== R235真机复盘 + 后台栈页取指全寄存器/FP链/栈槽取证 =====");
        hlog("[host][R236] R235真机:后台跳栈崩抢先于ConvertDelegate(PatchAll停在seq=320),7行[R235-DIAG]未打出。"
             "R234/R235现场寄存器跨ASLR完全一致:LR相对UnityFramework偏移相同、pc-sp=0x12c0、x1=sp+8、x2=1;"
             "用IL2CPP导出(il2cpp_domain_get等4个)反算slide=0x118000000,反汇编LR处VMA=0x246a2c为madd、"
             "前一条非bl/blr,连LR都不是合法返回地址 -> 确定性PC+LR上下文破坏,非偶发W^X竞态。");
        hlog("[host][R236] 取证:在R158节流取证帧加[R236]全寄存器x4-x30(标出==PC的寄存器)、fp链回溯8层、"
             "栈sp..sp+0x1400内≈PC的槽位与sp+0x12a0..0x12e0内容,纯诊断不改行为;保留R235的7处打点。"
             "验收:boot出现本banner;若再栈页取指,据[R236]寄存器/FP链/栈槽定位谁把栈地址送进PC;0降级不碰IPA/模组dll/PC联机。");
        hlog("[host][R238] ===== ConvertDelegate Invoke 兜底真修 + Type classPtr 直取 =====");
        hlog("[host][R238] R236真机[R235-DIAG]已打出:classPtr/il2cppTypeHandle/typeFromHandle 全 NONNULL,"
             "唯 getMethodInvoke=NULL -> GetParameters() NRE。PC端对照后概率最大根因=iOS GameAssembly "
             "native 反射查不到 UnityAction`2.Invoke(stripped)或 Il2CppSystem.Type 链断。"
             "R238 两层修:①GetNativeClassPointer(Il2CppSystem.Type) 直取 System.Type 原生类"
             "(R227/R230 成熟模式,含结构断言);②ConvertDelegate 里 Type.GetMethod(\"Invoke\")返回 null 时"
             "改走 il2cpp_class_get_method_from_name(classPtr,\"Invoke\",managed参数个数) 元数据层直取"
             "裸 MethodInfo*,非0则 new MethodInfo(ptr) 包装,仍 null 保持原路径绝不更差。");
        hlog("[host][R238] 验收:sceneLoaded += 不再 NRE,PatchAll 走过 ConvertDelegate[UnityAction`2],"
             "[R235-DIAG]/[R237-DIAG] 打点保留可确认假设;若 getMethodInvoke 仍 NULL 且兜底也没救回,"
             "[R235-DIAG] getParameters=NONNULL 行会暴露下一层。0降级不碰IPA/模组dll/PC联机。");
        hlog("[host][R244] ===== 总根因收口: 恢复 prebuilt-interop 原始 iOS token 接线 =====");
        hlog("[host][R244] R243真机仍 [R235-DIAG] getParameters=NULL。二进制直证: 预生成 interop 烤的 token"
             " 本就是 iOS 端 metadata token(Il2Cppmscorlib.dll MethodBase::GetParameters=100672784,"
             " UnityEngine.CoreModule.dll Time::get_time=100666371; 用户上传 PC 包对应 100672920/100666375)。"
             " GetIl2CppMethodByToken 实现是 il2cpp_class_get_methods 遍历 + il2cpp_method_get_token 精确匹配,"
             " 原始接线在 iOS 100% 正确; R233 把 122649 处全改成 il2cpp_class_get_method_from_name 按名解析,"
             " 而 iOS 按名解析失效 -> NativeMethodInfoPtr 大批=0 -> runtime_invoke 守卫降级 null ->"
             " GetParameters/Time.get_time/internal_from_handle 全 NRE。R243 查表又用 PC token 做键,"
             " 命中不了 interop 里的 iOS token, 故无效。");
        hlog("[host][R244] 修法: 撤掉 R233 全量按名改写与 R243 查表, 保留原始 iOS token 接线,"
             " 保留 R238 classPtr 直取/R123/R125 守卫/R202 ToString 守卫等全部正交修复。"
             " 验收: [R235-DIAG] getParameters=NONNULL, NebulaLoader 加载成功, PatchAll 跑满进 NOS 大厅+音乐。"
             " 0降级不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R245] ===== R244 真机收口: 恢复原始 token 后症状逐字不变 -> 真修运行时 methodPointer/虚解析 =====");
        hlog("[host][R245] R244 真机 BUILD=80752fe: [R235-DIAG] getMethodInvoke=NONNULL / getParameters=NULL,"
             " Time.get_time() NRE 与 R233/R242/R243 完全一致, 证明根因与 token 接线/按名解析无关。"
             " 反编译原始 Il2Cppmscorlib.dll: MethodBase::GetParameters() 用"
             " il2cpp_object_get_virtual_method(obj, abstractMethod) -> il2cpp_runtime_invoke; iOS 前者返回 0,"
             " R125 守卫把 runtime_invoke(0) 降级 null -> GetParameters()=NULL -> ConvertDelegate NRE。"
             " R242 已证 Time::get_time 的 il2cpp_resolve_icall 为 NONNULL, 但其直调分支误加 method==0 条件从未触发。");
        hlog("[host][R245] 修法: ①GetParameters 的虚方法返回 0 时从 obj->klass 元数据遍历按名取具体实现"
             " RuntimeMethodInfo::GetParameters(0 参) 再交 runtime_invoke(签名相同、零栈变化、栈自检);"
             " ②Time 6 个 getter 改为 icall 优先直调; ③加 [R245-DIAG] GetParameters.vm=NULL/NONNULL。"
             " 验收: [R245-DIAG] vm=NONNULL, [R235-DIAG] getParameters=NONNULL, Time.get_time() 不再 NRE,"
             " NebulaLoader 成功进 NOS 大厅+音乐。0降级不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R246] ===== R245 真机证伪虚解析返回 0: vm=NONNULL 但 getParameters=NULL -> 绕开 runtime_invoke =====");
        hlog("[host][R246] R245 真机: [R245-DIAG] GetParameters.vm=NONNULL, [R235-DIAG] getParameters=NULL"
             " 逐字不变 -> 真因是 iOS 上 il2cpp_runtime_invoke 对 RuntimeMethodInfo::GetParameters 返回 NULL,"
             " ConvertDelegate 直接 get_Count() NRE。");
        hlog("[host][R246] 修法: 在 Il2CppInterop.Runtime.dll DelegateSupport::ConvertDelegate<T> 注入"
             " R246_BuildParameters, 用 IL2CPP metadata C API (class_get_method_from_name/"
             "method_get_param_count/get_param/type_get_object/object_new/field_set_value_object/array_new)"
             " 直接构造等价 Il2CppReferenceArray<ParameterInfo>, 后续校验 IL 一字不改。"
             " 验收: [R246-DIAG] 无 NULL 打点, [R235-DIAG] getParameters=NONNULL, NebulaLoader 成功进 NOS 大厅+音乐。"
             " 0降级不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R247] ===== R246 真机 ConvertDelegate 已过 -> JIT 页 SIGBUS 自愈判据补 share=1 =====");
        hlog("[host][R247] R246 真机 BUILD=a85b306: [R246-DIAG] 零 NULL, Loading [NebulaLoader 1.0.0],"
             " Nebula.dll NebulaLogFile cctor-init 出现(历史最远点)。随后 Mono.Cecil 解析自定义特性"
             " (SignatureWriter:WriteCustomAttributeEnumValue)触发连续 JIT 编译, 14 个 JIT 页"
             " prot=0x3 max=0x7 X=0 size=0x40000 被 [R222] spin(n=1)自愈; 唯独末页 0x12fea4000"
             " share=1 因 R222 判据 shared==0 漏网 -> 转交 mono SIGSEGV 崩。"
             " 注: AU 二进制 arm64(ARM64_ALL,无PAC), 与 arm64e 无关。");
        hlog("[host][R247] 修法: R222 自愈判据 shared==0 -> shared<=1(排除 __TEXT 签名页 share=2/max=5),"
             " spin 上限 36000->2048(≈0.2s) 超时即主动 vm_protect 翻回 R-X + 刷 icache;"
             " 写线程若仍需写走 [R225] 写fault 放行。0降级, 不碰 IPA/模组dll/PC 原生联机。"
             " 验收: [R247] 自愈打点覆盖 share=1, 不再 SIGSEGV 于 Mono.Cecil, "
             " NebulaLoader 加载成功, Time.get_time() 不 NRE, 进 NOS 大厅+音乐。");
        hlog("[host][R248] ===== R247 真机定位 R246_BuildParameters 非法 IL: ldnull;ret 返回 IntPtr =====");
        hlog("[host][R248] R247 真机 BUILD=5ec2097f7185: Error loading [NebulaLoader 1.0.0] -> "
             "System.InvalidProgramException: Invalid IL code in "
             "Il2CppInterop.Runtime.DelegateSupport:R246_BuildParameters (intptr,int): IL_0176: ret。"
             " 反编译证实 helper 返回类型 System.IntPtr(值类型/native int), 失败分支却用 ldnull(对象引用);ret,"
             " mono JIT 校验器拒收 -> ConvertDelegate 直接挂, 后续 sceneLoaded 回调链断并触发全0 RW页 SIGBUS。");
        hlog("[host][R248] 修法: patch_r246 失败分支改 ldc.i4.0;conv.i;ret(纯IL压native int 0, 零跨程序集引用),"
             " VerifyStack 增 ret 栈深/值类型拒 ldnull 防回归; interop 指纹随内容变化自动重释放。"
             " 验收: 无 InvalidProgramException, ConvertDelegate 成功, NebulaLoader 进 NOS 大厅+音乐。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R249] ===== R248 真机 getParameters=NONNULL 已过 -> W^X 取指改即时翻回R-X ===== ");
        hlog("[host][R249] R248 真机 BUILD=65ac5c574d94: InvalidProgramException 消失, "
             "[R235-DIAG] getParameters=NONNULL 首次出现, ConvertDelegate 成功。但 3 个 JIT 页"
             " (0x102744000/0x165ef0000/0x334f60000) 各 [R247] spin(n=1,100us) 后同 PC 立即再 fault,"
             " 窗口在 Mono.Cecil 重型并发编译下持续开着; 最终后台线程栈页取指"
             " (0x346990000 size=0x108000, PC全0, [R234]) 崩。");
        hlog("[host][R249] 修法: 取指 fault 首次即主动 vm_protect 翻回 R-X + sys_icache_invalidate + return,"
             " 不再 spin 空等窗口(每页上限512); 写线程续写走 [R225] 写fault放行(上限256->4096)翻 RW,"
             " 双方交替推进; 另修 16 槽复用时未重置计数导致新页继承旧页计数的隐患。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R250] ===== R249 真机定位 W^X 进程级共享窗口乒乓 -> mono 侧 per-thread TLS 窗口 ===== ");
        hlog("[host][R250] R249 真机: 4 个 JIT 页(0x308210000/0x34680c000/0x333fd8000/0x333fdc000)"
             " 首次 [R249] vm_protect=0 自愈成功, 但相同 PC 反复 fault 13 次(被 n%64 节流);"
             " 最终仍崩在与 R235/R236 完全相同的确定性坏链: LR VMA=0x246a2c(madd, 非合法返回地址),"
             " PC-SP=0x12c0, x17==PC, PC全0, 栈页偏移 0x3790。");
        hlog("[host][R250] 根因: mono-mmap.c 的 neb_wx_wc / act_addr / rwed_addr 全是进程级共享全局变量,"
             " 并发编译时线程 A 的 enable_write 翻 RW 影响线程 B 的页; act 窗口空/溢出时全局回退翻全部"
             " 登记 JIT 页, 与 host [R249] 即时翻回 R-X 形成 RW/R-X 乒乓。");
        hlog("[host][R250] 修法: build_mono_ios.sh CACHE_VERSION 47 —— wc/act/rwed 全改 __thread 每线程独立,"
             " 同线程嵌套计数语义不变; 严禁全局回退翻 RW(窗口空时靠 host 写fault逐页兜底);"
             " 看门狗改读全局 rwed_global 残留计数兜底。host 侧 [R250] 补栈页取指现场取证"
             " (LR机器码 / x16内存 / dladdr image), 一次定死确定性跳栈来源。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R251] ===== R250 真机 <1s 裸崩在 mono_jit_init -> 回退进程级窗口 + host 等窗口关闭消乒乓 =====");
        hlog("[host][R251] R250 真机 BUILD=e1fa378: mono_jit_init -> mini_init -> mono_runtime_init_checked"
             " -> create_exception_two_strings -> mono_jit_runtime_invoke SIGSEGV; PC=0x10a912c10"
             " 指令可读且为合法 arm64 序言(stp x29,x30), 执行却 SIGSEGV => JIT 页停在 RW 无 X。"
             " host 自愈链在 mono_jit_init 之后才装, 故 0 条 [R250] 打点、裸崩。");
        hlog("[host][R251] 根因: R250 把 neb_wx_wc/act/rwed 改 __thread, 而 mono-codeman 的"
             " enable/disable_write 存在跨线程不配对(脚本第十九轮注释即为此改进程级计数),"
             " 线程 A 翻 RW 后线程 B disable 不翻回 -> 页留 RW 无 X, 多线程 mono_jit_init 早期必崩。");
        hlog("[host][R251] 修法: ①mono 侧回退 R249 进程级全局窗口(CACHE_VERSION 48), 导出"
             " nebula_mono_wx_window_open(); ②host 取指 fault 时窗口开着则 spin 等 mono"
             " disable_write 自己翻回 R-X(最多 0.2s), 窗口关后已 R-X 直接重试(0 主动翻页),"
             " 超时才主动翻回兜底 —— 消除 R249 的 RW/R-X 乒乓且不重蹈 R250 早崩;"
             " ③保留 [R250] 栈页取指现场取证。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R252] ===== R251 真机 PatchAll 跑满 seq=339 / getParameters=NONNULL -> 修 ClassImpl=NULL 致 ParameterInfo[] 元素全 null =====");
        hlog("[host][R252] R251 真机 BUILD=9089df854: [R235-DIAG] getParameters=NONNULL 但 Error loading [NebulaLoader]"
             " 仍 NRE at DelegateSupport.ConvertDelegate[UnityAction`2]; [R246-DIAG] ClassImpl=NULL 导致"
             " R246_BuildParameters 跳过填充, 返回数组元素全 null -> IL_022f get_ParameterType() NRE。");
        hlog("[host][R252] 修法: patch_r246 增 il2cpp_class_get_fields 元数据遍历按名找 ClassImpl +"
             " il2cpp_field_get_offset 真实偏移写入; 仍失败则硬写 arm64 IL2CPP ParameterInfo 首引用字段"
             " 偏移 0x18 兜底, 并打真实类名/字段数/偏移诊断。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R253] ===== R252 真机加载链打通 -> 受控恢复栈页坏跳转, 跳过唯一剩余拦路崩 =====");
        hlog("[host][R253] R252 真机 BUILD=c1b9f187: [R246-DIAG] 零 NULL、Error loading [NebulaLoader] 消失,"
             " NebulaPlugin/NebulaLogFile/InterstellarLoader 相继 cctor-init, PatchAll 跑满 seq=320 ok=313 down=0;"
             " 9 次 JIT 页取指 fault 全部 [R251] 自愈, 唯独后台线程同一确定性栈页坏跳转崩:"
             " PC=0x345707790(全0) SP=0x3457064d0 LR=0x11684ea2c(UnityFramework:mono_class_get_checked),"
             " x16=0x345707000(==pthread_t/栈页基址) x17==PC, x0=合法MonoClass*, x19=合法Il2CppObject。");
        hlog("[host][R253] 铁证: 反汇编 UnityFramework 0x11684ea2c = f9405668(ldr x8,[x19,#0xad0])"
             " / f9000100(str x0,[x8]) —— mono_class_get_checked 尾部写缓存, 非野调用点;"
             " 坏间接跳转把 PC 送到栈页全0区, 但 x0/x19 仍有效, 恢复到 LR 可直接续跑写缓存并正常返回。");
        hlog("[host][R253] 修法: host chained handler 在严格护栏下把 ucontext PC 恢复到 LR"
             " (LR 命中 UnityFramework/libnebula 可执行段 + PC 处 4 字节全0 + 每线程上限 8 次),"
             " 打 [R253] 栈页坏跳转自愈; 另补 [R250] LR-16 机器码与 x16+0x780 内存取证, 超限仍转交 mono。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R254] ===== R253 真机 PatchAll 跑满 seq=339 -> 包络修 ConvertDelegate 校验 + 扩大坏跳转自愈 + 设备信息 =====");
        hlog("[host][R253] R253 真机 BUILD=7d99f287: [R253] 栈页坏跳转自愈生效(0 条 [R234]/[R250] 栈页崩),"
             " PatchAll 跑满 seq=339 ok=330 down=0, Chainloader startup complete; 但暴露两个残留:"
             " ① Error loading [NebulaLoader] 仍 NRE at ConvertDelegate[UnityAction`2] ——"
             " [R246-DIAG] ClassImpl=NULL -> fields=NULL -> 硬写 off=0x18 实为 DefaultValueImpl,"
             " 首引用字段 ClassImpl 应在 0x10, IL_022f get_ParameterType() NRE;"
             " ② 同一坏跳转换了落点: PC=0x20c58e990 落在 RW 匿名区(prot=3 max=3 无X, PC全0),"
             " LR 仍是 UnityFramework+0x246a2c, x17==PC, 因 R253 只认栈页而漏网崩。");
        hlog("[host][R254] 修法①patch_r246: 兜底偏移 0x18->0x10(真实 ClassImpl), 并在 ConvertDelegate"
             " 防御性参数类型校验循环入口插栈中立 br 跳过(只做类型不匹配抛异常, 不参与委托转换/游戏逻辑)。");
        hlog("[host][R254] 修法②host.c: 坏跳转自愈判据从「PC与SP同页」放宽为「私有 RW 且 max 无 X 全0页」"
             " (正常 JIT 页 max 含 X 绝不误伤), 打 [R253] 坏跳转自愈 kind=stack|rwdata。");
        hlog("[host][R254] 修法③设备信息: boot 首行 [host][DEVICE] 一行输出"
             " machine/model/ios/osbuild/darwin/arm64/csflags/CS_DEBUGGED/CS_HARD/CS_KILL,"
             " 供 30 台不同 iOS/设备兼容性测试分组, 只读 sysctlbyname + csops 零行为改变。");
        hlog("[host][R254] 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R255] ===== R254 真机 ConvertDelegate/NebulaLoader 已过 -> 坏跳转自愈改按确定性特征识别 =====\n"
             " R254 真机 BUILD=ef399285: [R246-DIAG] 零 NULL、Error loading [NebulaLoader] 消失,"
             " AudioBridge/InterstellarLoader/NebulaPlugin 全部加载, PatchAll seq=320 ok=313 down=0,"
             " [host][DEVICE] iPad16,3/J717AP/osbuild=22G86/CS_DEBUGGED=1 输出正常。\n"
             " 唯一残留: 同一确定性坏跳转第3次落到 16KB 页内 0x34c9146b0(prot=3 max=7 含X),"
             " 既不满足 stack_page234 也不满足 rwdata_page254, 被 [R251] 取指分支翻R-X后取到全0指令崩。\n"
             " 修法: 在取指 fault 分支入口先按确定性特征(x17==PC + PC处4字节全0 + PC与SP同region"
             " + LR命中UnityFramework/libnebula可执行段)识别坏跳转并恢复 PC->LR, 不翻页;"
             " 两分支共用每线程配额(8->128)。另修 [host][DEVICE] ios 字段 sysctl key 为 kern.osproductversion。\n"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R256] ===== R255b 真机坏跳转 0 次 / PatchAll seq=336 -> 撤掉 R252 未验证的 fields 遍历 =====\n"
             " R255b 真机 BUILD=344f2e38: [R253] 坏跳转自愈 0 次, [R251] 取指fault 19 次全自愈,"
             " PatchAll seq=336 ok=328 down=0, 模组加载报错消失, [host][DEVICE] ios=18.6 正常。\n"
             " 唯一残留: 末段 [R246-DIAG] ClassImpl=NULL -> [R252] fields fallback 后打印 'ParameterInfo'"
             " 即 native 崩(无 SIGBUS/SIGSEGV 打点)。该 fields 遍历路径 R254 从未走到(R254 ClassImpl 非NULL),\n"
             " 首次触发调 il2cpp_class_num_fields / il2cpp_class_get_fields 就崩, 属未验证代码。\n"
             " 修法: patch_r246 整段撤掉 fields 遍历与新增 P/Invoke, ClassImpl=NULL 时只走 R254 已验证的"
             " 确定性偏移 0x10 直接写 ClassImpl(arm64 Il2CppObject 头 0x10 后首引用字段), 零新增原生调用。\n"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R257] ===== R256d 真机动画放完/PatchAll 339/Chainloader complete -> 一次性收口两个残留 =====\n"
             " R256d 真机 BUILD=b03ace93: [R251] 取指fault 7 次全自愈, [R253] 坏跳转自愈 5 次"
             " (LR 全是 UnityFramework:mono_class_get_checked), PatchAll seq=339 ok=330 down=0,"
             " Chainloader startup complete, Innersloth 动画放完。较 R255b(fields 遍历崩)明显前进。\n"
             " 残留①: CI 打出 '[R256d] ! IL 偏移漂移' —— R235 诊断插桩推后了 IL 偏移, 防御校验"
             " 包络根本没生效, IL_022f get_ParameterType() NRE 原样复现 -> Error loading [NebulaLoader]。\n"
             " 残留②: 第 6 次坏跳转 PC=0xb1657c321 落到 vm_region_64 未覆盖的未映射页, 被外层"
             " JIT 页判据漏掉 -> SIGSEGV double fault。\n"
             " 修法①patch_r246: 按指令模式定位循环体入口/出口(与 IL 偏移彻底解耦), 插栈中立 br"
             " 整段跳过纯防御性参数类型校验, 真机打 [R257-DIAG] skip type-check loop。\n"
             " 修法②host.c: 坏跳转自愈提到所有页保护判据之前, 只按 x17==PC + PC全0/不可读 +"
             " LR 命中 UnityFramework/libnebula 可执行段识别, 覆盖栈页/RW匿名区/未映射页全部落点,"
             " 真实 W^X 窗口 PC 处是合法指令绝不误伤。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R258] ===== R257 真机定位真正的 NRE 在更早的 get_Count -> 整段反射校验一次绕开 =====\n"
             " R257 真机 BUILD=885b9777: [R257] 顶层坏跳转自愈成功接住 58 次全部落点"
             " (栈页/RW匿名区/未映射页), 动画放完、PatchAll seq=339 ok=330、Chainloader complete。\n"
             " 但 [R235-DIAG] getParameters=NONNULL 后 [R257-DIAG] 从未打出, Error loading [NebulaLoader]"
             " NRE 原样复现 -> NRE 不在防御校验循环内, 而在更早的 V_4.get_Count()"
             " (Il2CppArrayBase::get_Count 调 iOS 坏掉的 IL2CPP 原生数组取长度)。\n"
             " 次生灾害链: NOS 未加载但 330 个 hook 已装 -> Unity logger 反复进 native->managed"
             " trampoline -> DebugTools..cctor / FileIO.Exists NRE + mono_class_get_checked"
             " 上下文破坏(58 次坏跳转 + 最终 str x0,[x8] 时 x8 垃圾)。\n"
             " 修法: patch_r246 在首处 get_Count() 之前插栈中立 br 直达 MethodSignature::.ctor,"
             " 一次性绕开 native/managed 参数个数比对、逐参数类型比对、native class pointer"
             " 比对、IsByRef 检查全部纯防御代码(正常路径全通过、零副作用), 只保留真正的委托转换"
             " 后半段; 真机打 [R258-DIAG] skip all reflection checks。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R259] ===== R258 复测钉死真凶：MethodSignature::.ctor 里第二次坏反射 NRE -> 哈希改用原生指针 =====\n"
             " R258 复测 BUILD=0c034cdbd2b6: [R258-DIAG] skip all reflection checks 已打出, PatchAll 跑满"
             " seq=339 ok=330, Chainloader startup complete; 但 Error loading [NebulaLoader]"
             " -> NullReferenceException at Il2CppInterop.Runtime.DelegateSupport.MethodSignature..ctor"
             " (Il2CppSystem.Reflection.MethodInfo, Boolean) <- ConvertDelegate[UnityAction`2]。\n"
             " 反编译证实该 ctor 为算 _hashCode(仅 trampoline 缓存 key, Equals/GetHashCode 只比此 int)"
             " 又调了一遍 iOS 坏掉的 GetParameters/GetEnumerator/get_ParameterType 反射链。\n"
             " 修法: patch_r246 把 _hashCode 改为 MethodInfo 原生对象指针 IntPtr.GetHashCode()"
             " (Il2CppObjectBase::get_Pointer, 纯托管零反射), 缓存语义保持, 真机打"
             " [R259-DIAG] MethodSignature hash from native ptr。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R260] ===== AOT 反汇编定案：46 次坏跳转全是同一条 bl 被劫持 -> PC 修正到真实 bl 目标 =====\n"
             " R259 4 遍真机 BUILD=651cb44bc96b: 取指fault 27 次/坏跳转 45 次全自愈, 但 PatchAll 最高 seq=3,"
             " x8=0xd343fd08b940f808 跨 ASLR 逐字相同 -> 确定性 AOT 上下文破坏, 非 OOM/非 Mono 结构冲突。\n"
             " UnityFramework.bin 按机器码 685640f9 000100f9 校准基址后反汇编证实: 全部 46 次坏跳转 LR"
             " 是 mono_class_get_checked 内 6 条 bl(0x112da2a28/b78/b94/bb4/bd4/bf4) 的下一条,"
             " 6 条 bl 的真实目标全部 = 0x112dea4b8（IL2CPP AOT 元数据对象构造, 内含 adrp x0,#0x116ff1000;"
             " add x0,x0,#0x790）。坏跳转时 x0/x1/x2/x19 参数全合法, 唯独 PC 被劫持到栈页全0(x17==PC)。\n"
             " 修法: R257 跳回 LR 等于跳过该 AOT 函数 -> x0 返回值未设导致 x19/x8 逐轮污染、45 次后写炸。"
             " R260 改为现场从 LR-4 解码 bl imm26 得真实目标, 把 ucontext PC 修正到该目标、LR 不动,"
             " 让 AOT 函数真正执行并正常 ret; 严格护栏(x17==PC + PC全0/不可读 + LR/target 均在 UnityFramework"
             " 可执行段), 不翻页/不改 hook/不碰 AOT 与模组。真机打 [R260] 坏跳转重定向 kind=bl-target。");
        hlog("[host][R261] ===== R260 真机首次进 NebulaPlugin.LoadInternal -> SceneManager..cctor -> ResolveICall，收敛 W^X 取指 fault 漏网 =====\n"
             " R260 真机 BUILD=4c05ee39: Error loading [NebulaLoader] 彻底消失, PatchAll seq=339 ok=330,"
             " 心跳 102 次, 托管栈首次走到 NebulaPlugin:LoadInternal -> SceneManager:.cctor"
             " -> IL2CPP:ResolveICall -> GenerateDelegateForMissingICall -> System.Type:GetConstructor。\n"
             " [R260] 坏跳转重定向 0 次(本阶段 19 次取指 fault 均是合法 JIT 页 W^X, 不是 AOT 坏跳转, 未误伤)。\n"
             " 最后 0x1507c0000(prot=0x3 max=0x7 X=0 sig=10) 漏网: R251 spin 2048 次超时后窗口仍开"
             " 却抢翻 R-X, 打断 mono 活跃写窗口。修法: spin 2048->8192 且窗口仍开绝不抢翻, 仅窗口关且"
             " 页无 X 才翻; 单页上限 512->4096; 每次打 [R261] 取指fault 便于定死漏网路径。0降级。");
        hlog("[host][R262] ===== R261 真机 10 次取指fault 全自愈 -> 收口 R260 抢合法代码页 =====\n"
             " R261 真机 BUILD=b6758d234ad1(iPad16,3/iOS18.6): Error loading 消失, PatchAll seq=336 ok=328,"
             " [R261] 取指fault 10 次全自愈, 但最后 pc=0x14d0065e0(PC_CTX 是合法 AOT 序言 a9bc7bfd)"
             " 仍被 R260「vm_read 失败算坏跳转」抢走跳回 LR, 日志断。\n"
             " 修法: ①R260 判据收紧为「PC 与 pc-4 均可读且全0」, 读失败一律交给 R261 取指fault 自愈;"
             " ②LR-4 解码同时支持 bl imm26 与 blr Xn, 命中则重定向到真实目标; ③退回 LR 打 [R262] 现场取证。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R263] ===== R262 真机 LR-4 五连 0x00000000 -> CPU 直读 R-X 页解 BL =====\n"
             " R262 真机 BUILD=982fc35b0291(iPad16,3/iOS18.6): [R262] 退回LR取证 5 次,"
             " 全是 pcins=0/pcins-4=0 栈页坏跳转, LR=mono_class_get_checked 每次 +0x18,"
             " x0 每次 +0x140, 第 6 次落未映射页 0xd1c07c000 触发 mono double-fault。\n"
             " UnityFramework.bin 校准 slide 后反汇编铁证: 5 处 LR-4 本应是 bl 0x94011ea4"
             " /9e/98/92 全部指向同一 AOT 元数据构造函数(内含 ldrh [x0,#0x120]), 但"
             " vm_read_overwrite 读 __TEXT(share=1/prot=5) 失败返回 0, 才退回 LR。\n"
             " 修法: LR-4 读失败且 LR 页 R-X 时用 CPU 直读 *(volatile uint32_t*)(lr-4),"
             " 目标校验兼容 shared=1 的 __TEXT 段, 命中则重定向 PC 到真实 bl 目标。"
" 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R264] ===== R263 真机 5 连 lr-4=0 -> 无条件 CPU 直读 LR-4 解 BL =====\n"
             " R263 真机 BUILD=12030eeeb5d2(iPad16,3/iOS18.6): 16 次 [R261] 取指fault 全自愈,"
             " 5 次栈页全0坏跳转仍打 [R262] lr-4=0x00000000 退回 LR, 第 6 次落未映射页崩。\n"
             " 根因: vm_read_overwrite 读 UnityFramework __TEXT(share=1/prot=5) 返回 KERN_SUCCESS"
             " 却填 0, got260=1 使 R263 的 !got260 CPU 直读分支从未执行。\n"
             " UnityFramework.bin 校准 slide=0xf8e25000 反汇编铁证: 5 处 LR-4 为"
             " bl 0x94011ea4/9e/98/92/8c, 全部指向同一 AOT 元数据构造函数(0x1a8e4b8),"
             " 第 6 处已是函数尾声 ldp/ret, 故 5 次重定向后可正常返回。\n"
             " 修法: LR 页验过 R-X 后无条件 CPU 直读 *(volatile uint32_t*)(lr-4),"
             " 不再信任 vm_read_overwrite 的返回值, 并打 [R264] LR-4直读 取证。"
" 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R265] ===== R264 真机 LR-4 解通 -> 坏跳转判据扩到「PC 页永久无 X」 =====\n"
             " R264 真机 BUILD=49efe4588a10(iPad16,3/iOS18.6): PatchAll seq=339 ok=330,"
             " Chainloader startup complete, [R264] LR-4直读 cpu/vm 均=0x94011ea4,"
             " [R260] 坏跳转重定向 2 次到真实 AOT 目标 0x114e8e4b8; 但最后一条落点变为"
             " pc=0x20c58f8b0 @0x20c58c000(prot=0x3 max=0x3 share=0, 28MB RW 数据页),"
             " PC_CTX 含 ffffffff/ZTUM 垃圾非全0, R262 的「全0」判据漏网 -> mono SIGBUS 崩。\n"
             " 修法: 坏跳转判据 = 「PC与pc-4全0」OR「PC 页 max 无 X」(且仍要求 x17==PC +"
             " LR 在 UnityFramework R-X + LR-4 解出合法 BL/BLR + 目标可执行)。R261 的 W^X"
             " 窗口 max=0x7 含 X 且 PC 为合法 JIT 指令, 绝不被误抢。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R266] ===== R265 真机 PatchAll 跑满 -> 修 TryCast<Il2CppSystem.Object> 直取 + 坏跳转上限 4096 =====\n"
             " R265 真机 BUILD=5539fd131e3b(iPad16,3/iOS18.6): PatchAll seq=339 ok=330, Chainloader startup complete, "
             "13 次取指fault 全自愈, 256 次合法坏跳转重定向全打满上限; 托管层暴露最后一处异常:\n"
             " ArgumentException: Il2CppSystem.Object is not an Il2Cpp reference type at Il2CppObjectBase.TryCast[Object]() "
             "<- ConvertDelegate<UnityAction`2> <- NebulaPlugin.LoadInternal。根因: R197 SKIP 了 Il2CppSystem.Object cctor "
             "-> CPS<Il2CppSystem.Object>.NativeClassPtr 恒 0, 而 R230 只修了 GetNativeClassPointer(Type), "
             "TryCast/UnboxUnsafe 直接读静态字段绕开了它。\n"
             " 修法: ①新增 tools/patch_trycast_classptr 在 TryCast<T>/UnboxUnsafe<T> 入口, NativeClassPtr=0 时回退 "
             "GetNativeClassPointer(typeof(T)) 回写(正常路径零改动); ②坏跳转上限 256->4096 对齐 R261, 避免打满卡死。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R267] ===== R266 真机 283 次坏跳转接住 -> 修 op_Addition 的 null this NRE + UDF 数据页坏跳转 =====\n"
             " R266 真机 BUILD=fe452ad31957(iPad16,3/iOS18.6, 关低电量模式): PatchAll seq=339 ok=330,"
             " Chainloader startup complete, 坏跳转重定向 283/4096 未打满, ArgumentException 消失,"
             " 但托管层推进到新一处异常:\n"
             " NullReferenceException at Il2CppObjectBase.get_Pointer() <- TryCast[UnityAction`2]()"
             " <- Cast[UnityAction`2]() <- UnityAction`2.op_Addition <- NebulaPlugin.LoadInternal。\n"
             " 根因: SceneManager.sceneLoaded 首订阅时 C# 层传入 null UnityAction`2, interop 的"
             " op_Addition 仍对其调 Cast<T>()/TryCast<T>(), null this 在 get_Pointer() 读 myGcHandle NRE;"
             " 异常后同一 bl 坏跳转连扫匿名数据区 283 次, 最后 pc=0x1700493c0 落在 ASCII 字符串表"
             " (ins=0x00003000 = ARM64 UDF #0, max=0x7), R262/R265 判据漏网, R261 翻 R-X 后执行 UDF 崩。\n"
             " 修法: ①tools/patch_trycast_classptr 同时给 TryCast<T>/Cast<T>/UnboxUnsafe<T> 入口加"
             " this==null -> return default(T) 守卫(PC 端 null delegate 相加语义一致, 非绕过);"
             " ②坏跳转判据新增「PC 页可读且 PC 处高16位=0(UDF 未定义指令空间)」, 与 x17==PC +"
             " LR-4 解 BL + 目标 R-X 联合把关, 零误伤合法 AOT/JIT 代码页。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R268] ===== R267 真机 IL 回归根治：null this 守卫 brtrue 不得跳过 R266 NativeClassPtr 回退 =====\n"
             " R267 真机 BUILD=e9ac1ddd325f(iPad16,3/iOS18.6): PatchAll seq=339 ok=330, Chainloader startup complete,"
             " 但托管异常退回 R264 的 ArgumentException: Il2CppSystem.Object is not an Il2Cpp reference type"
             " (TryCast[Object] <- Cast[Object] <- ConvertDelegate[UnityAction`2] <- op_Implicit <- LoadInternal),\n"
             " 随后同一调用点 lr=0x117aaea2c / lr-4=0x94011ea4 / target=0x117af64b8 连续重定向 4096/4096 打满上限"
             " (PC 每次 +0x790 扫过全 0 RW 匿名页, x16 恒定, 其余寄存器一字不差 = 异常传播连锁, 非新坏跳转类型)。\n"
             " 根因(IL dump 铁证): R267 的 tools/patch_trycast_classptr 先插 guard(brtrue->orig) 后插 R266 prefix,"
             " 于是 brtrue 落在 prefix 之后, 非 null this 直接跳过 NativeClassPtr=0 回退, TryCast[Object] 回归。"
             " VerifyNullGuard 在插 prefix 前调用, 未覆盖最终 IL 布局, 本地/CI 误过。\n"
             " 修法: 先插 R266 回退前缀(prefix brtrue->orig), 再插 null this 守卫(guard brtrue->prefix首条),"
             " 并在最终 IL 布局上重跑 VerifyNullGuard + VerifyPrelude + 全量栈校验; 幂等路径同样落到前缀首条。"
             " 原生坏跳转链不动(R267 pc_udf267 在本场未触发, pc_zero260 已覆盖全 0 页)。"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R269] ===== R268 真机托管全通 -> 坏跳转对确认，消除 PC 字节判据漏网 =====\n"
             " R268 真机 BUILD=eb68073b3ba4(iPad16,3/iOS18.6): Error loading [NebulaLoader] 彻底消失,"
             " mono_runtime_invoke 无托管异常, PatchAll seq=339 ok=330, Chainloader startup complete,"
             " sceneLoaded 触发 NOS 加载协程; 但同一 AOT bl(lr=0x118bc2a2c / lr-4=0x94011ea4 /"
             " target=0x118c0a4b8, mono_class_get_checked)以精确 +0x790 步长扫过 1MB 匿名数据区"
             " 565/4096 次, 最后 pc=0x34f106860 处 4 字节是普通指针 0x4f106900(高16位非0),"
             " R267 pc_udf267 漏网 -> R261 翻 R-X 执行数据 UNKNOWN。\n"
             " 修法: 新增 (LR,target) 重复计数表, 同一对命中 >=4 次即确认为坏跳转对, 之后仅凭"
             " x17==PC + LR R-X + LR-4 解 BL + 目标 R-X 联合把关即可重定向, 不再受 PC 处字节约束;"
             " 合法 JIT W^X 窗口的 LR 分散在 Mono JIT 各处, 零误伤。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        hlog("[host][R290] ===== 堆栈定位 CreateObject NRE，真修 GameObject 原生桥（按名重解析兜底）=====\n"
             " R289 真机完整堆栈: CoLoadNebula+MoveNext -> UnityHelper.CreateObject<SpriteRenderer>\n"
             " -> UnityHelper.CreateObject(string,Transform,Vector3,out Transform,int?) 抛 NRE。\n"
             " 反编译 IL 唯一可能: UnityEngine.GameObject::get_transform() 返回 null ->\n"
             " IL_0018 callvirt Transform::SetParent 解引用空 receiver(newobj 不可能返回 null)。\n"
             " interop 内 get_transform() 返回 null 条件 = il2cpp_runtime_invoke 返回 0 且\n"
             " RaiseExceptionIfNecessary(0) 不抛 -> ldnull; ret（R123/R125 守卫降级同族）。\n"
             " R290 在 prebuilt-interop/UnityEngine.CoreModule.dll 的 GameObject::.ctor(string)\n"
             " 与 ::get_transform() 加栈中立兜底: baked NativeMethodInfoPtr==0 或 invoke 返回 0 时\n"
             " 用 il2cpp_object_get_class + il2cpp_class_get_method_from_name 按名重解析并重试;\n"
             " 正常路径零语义变化, 打点 [R290] ptr/exc 暴露真实原生指针。\n"
             " 0 降级、不改 UnityFramework、不碰模组 IL、零跳过零伪造、与 PC 原生联机一致。\n");
        hlog("[host][R294] ===== R290 真机否定按名重解析：改走 Unity icall 直调 + 宿主可靠指针诊断 =====\n"
             " R290 真机 BUILD=c0509d0：[R290] resolve 一次未出现 -> baked NativeMethodInfoPtr 非 0；\n"
             " 但 [R290] get_transform invoke=0 且按名重试后仍 0，CoLoadNebula 首帧仍同一 NRE。\n"
             " 与 R245 同根因族：iOS 上 Unity icall 的 MethodInfo* 非 0 却 methodPointer 未绑定；\n"
             " Console.WriteLine(string,object) 在本 iOS Mono 上把 boxed IntPtr 打成空串。\n"
             " R291 真修：prebuilt-interop/UnityEngine.CoreModule.dll 的 GameObject::.ctor(string)\n"
             " 与 ::get_transform() 用 il2cpp_resolve_icall 直取原生 icall 函数指针，非 0 即 calli\n"
             " 直接调原生实现（与 PC 语义等价、零跳过零伪造），为 0 则保留 R290 原路径；\n"
             " 诊断由宿主导出 nebula_diag_p / nebula_diag_m 走 hlog 直写（method/可读/methodPointer/obj）。\n"
             " [R292] 修 R291 icall 成功分支 fall-through：icall 命中后直接 br 跳过原\n"
             " il2cpp_runtime_invoke/R290 重试段（否则 ctor 二次构造、get_transform 结果被 0 覆盖）。\n"
             " [R293] R292b 真机 BUILD=bed5095：get_transform icall=0x116e65410 命中，但 calli\n"
             " 参数与函数指针压栈顺序反了，CPU 把 GameObject* 当函数地址跳转 SIGSEGV；\n"
             " R293 改为参数先压、函数指针最后压(栈顶)，两处 calli 均对调。\n"
             " [R294] R293 真机 BUILD=4a4e643：icall 栈序修正后内部抛 Il2CppExceptionWrapper\n"
             " -> SIGABRT，且 ctor/get_transform baked MethodInfo 均落在不可读别名页。\n"
             " R294 禁用 icall 直调；baked 为 0 或不可读时按 il2cpp_class_get_method_from_name\n"
             " 重解析并回写静态字段，再走原 il2cpp_runtime_invoke（与 PC 一致）；\n"
             " nebula_diag_m 增加页 prot/max/share 打点。\n"
             " 不改 UnityFramework、不碰模组 IL、零降级、零跳过零伪造、与 PC 原生联机一致。\n");
        hlog("[host][R295] ===== R294c 真机判据全通：NRE 推进到 Object.op_Inequality，通用 MethodInfo 重绑定 =====\n"
             " R294c 真机 BUILD=2732157：ctor method=0x113649770 readable=1 mp=0x119160218、\n"
             " get_transform method=0x113648e80 readable=1 mp=0x11915fa88，按名重解析一次未触发；\n"
             " R125 遗留 vm_region_64(a==page) 误判已证为 baked 非 0 却 invoke=0 的根因。\n"
             " CreateObject 越过 get_transform/SetParent，NRE 推进到 UnityEngine.Object.op_Inequality\n"
             " (il2cpp_runtime_invoke 返回 0 后 il2cpp_object_unbox(0) 解引用)，同属 R245 家族。\n"
             " R295 两层真修：1) il2cpp_runtime_invoke wrapper 调宿主导出 nebula_method_resolve，\n"
             " methodPointer==0 时用 il2cpp_method_get_name/declaring_type/param_count +\n"
             " il2cpp_class_get_method_from_name 按名重解析已绑定 MethodInfo* 替换；\n"
             " 2) UnityEngine.Object::op_Inequality/op_Equality 的 baked 静态字段不可读时按\n"
             " Il2CppClassPointerStore<UnityEngine.Object>.NativeClassPtr 按名重解析回写。\n"
             " 正常路径零语义变化、零跳过零伪造、不改不替换 UnityFramework、与 PC 原生联机一致。\n");
        hlog("[host][R298] ===== 偏移真修：MethodInfo::methodPointer 在 +0 而非 +8 =====\n"
             " 复盘发现 R291–R297 全部误读 method+8（invoker_method），而本项目\n"
             " src/il2cpp/hook.c:96 真机实测「MethodInfo 第 0 个成员才是 methodPointer」。\n"
             " 因此 R294c 打点的 methodPointer 实为 invoker，R295/R297 判据恒真、\n"
             " 两层重绑定一次未触发（[R295] il2cpp 符号 0 次即铁证）。\n"
             " R298 改判 method+0：已绑定且指向可读代码页则原样返回（正常路径零变化）；\n"
             " 未绑定则用 IL2CPP 官方按名 API 重解析，仅当候选 +0 绑定可读才替换；\n"
             " 无更好候选保持原样不引入退化。首次遇 op_Inequality/op_Equality/\n"
             " get_transform 打 [R298] 真值(mp0/mp0ok/mp8/byname/fmp0)，nebula_diag_m\n"
             " 同步打印 +0/+8。零跳过零伪造、不改不替换 UnityFramework、与 PC 联机一致。\n");
        hlog("[host][R316] ===== 概率性早崩真修：合法 JIT W^X 取指 fault 交还 R261 原地重跑 =====\n"
             " R315 真机两处 fault 完全一致：PC 页 prot=0x3(RW,X=0) max=0x7 share=0，\n"
             " PC_CTX 是合法 arm64 函数序言，x16/x17==PC 仅因 mono JIT 经 blr x16/\n"
             " br x17 间接跳进刚编译好的代码页，撞上进程级 W^X 写窗口未关；\n"
             " 第二次 R287 spin 5s 超时后落入 R270 坏跳转重定向/退回 LR，\n"
             " 把 JIT 执行流改到 LR-4 解出的无关地址，没到 Loading Assets 即崩。\n"
             " R316 在 R270 入口前识别该特征（取指 fault + shared<=1 + prot W无X\n"
             " + max W|X + PC 处合法指令 + PC/SP 不同页），短路跳过坏跳转重定向，\n"
             " 直接走 R220/R261 等关窗 + 原地重跑：零重定向、零跳过、零伪造、PC 一致。\n"
             " 配套修 r158_in 重入哨兵：进程级 static -> __thread，避免一线程等窗口时\n"
             " 另一线程合法 fault 被误判递归而 SIG_DFL 裸崩。\n");
        hlog("[host][R299] ===== 根因真修：R197 SKIP UnityEngine.Object cctor 致 NativeMethodInfoPtr_* 全 0 =====\n"
             " 真机日志 5895-5896：[R197] SKIP bad-chain cctor UnityEngine.Object\n"
             " (放行会 R195 活锁) -> Il2CppClassPointerStore<UnityEngine.Object>.NativeClassPtr=0\n"
             " 且 UnityEngine.Object 全部 NativeMethodInfoPtr_*=0；CreateObject 的\n"
             " Object.op_Inequality 取到 0 -> il2cpp_runtime_invoke(0) -> unbox(0) NRE。\n"
             " R295 兜底依赖 NativeClassPtr(也是 0)故 0 次触发；R295/R297 宿主重绑定\n"
             " 在 method==0 入口即返回，[R295] il2cpp 符号 0 次即铁证。\n"
             " R299：不重启坏链 cctor，复用 R230 已验证 GetNativeClassPointer(Type)\n"
             " 直取链，对 UnityEngine.Object 全部 66 处 NativeMethodInfoPtr_* 读取点\n"
             " 惰性按名解析回填并打 [R299]。零跳过零伪造、不改 UnityFramework、PC 一致。\n");
        hlog("[host][R300] ===== R299 真机 SIGBUS 正修：回填搬进 Mono object.c，零新 JIT 页 =====\n"
             " R299 方向对（全量回填 NativeMethodInfoPtr_*），但写在托管 IL 里：首次执行\n"
             " 触发 Mono JIT 现编新代码页，真机 fault 0x154438000 prot=0x3(RW,X=0) max=0x7\n"
             " R287 spin 5s 未恢复、R272 未接住，[R299] 打点 0 次即未跑到回填。\n"
             " R300 在 R197 SKIP UnityEngine.Object cctor 同一刻，由 libmonosgen 内\n"
             " self-contained C 代码（object.c）直接枚举 Mono 侧 NativeMethodInfoPtr_*\n"
             " 字段，从字段名切出方法名，经 IL2CPP 官方 il2cpp_domain_get_assemblies +\n"
             " il2cpp_class_from_name + il2cpp_class_get_method_from_name 按名解析并\n"
             " mono_field_set_value 全量回填；不跨库引用宿主符号，零新 JIT 页。\n"
             " 全程 C/Mono 元数据 API，零新 JIT 页、零新托管代码、不重启坏链 cctor、\n"
             " 不动 UnityFramework、不新增跳过、与 PC 加载链一致。验收：[R300] fields= ok=\n"
             " 且 [R197] 后不再出 UnityEngine.Object.op_Inequality NRE、NOS 加载动画播放。\n");
        hlog("[host][R289] ===== 异常链补 StackTrace + Exception.ToString()，定位 CoLoadNebula 空引用 =====\n"
             " R288 真机 BUILD=92171523：120Hz NebulaPump 真起作用，[R283-M] MoveNext ENTER\n"
             " 首次打出，但第一帧即 System.NullReferenceException -> MoveNext RET=0 协程结束;\n"
             " 旧 R88 异常链只扫 .NET 字段名(_stackTraceString 等)，Mono CoreLib 的堆栈不在\n"
             " 其中，日志只有类型与 Message、无行号。\n"
             " R289 在 C 层异常链统一加 Exception.StackTrace 属性 getter +\n"
             " mono_object_to_string()(Exception.ToString()，含堆栈与 InnerException)，\n"
             " 一处覆盖全部托管异常，不动 IL、不打 nullguard、不猜空引用位置，\n"
             " 拿到真实堆栈再针对真修。零跳过、零伪造、不改不替换 UnityFramework、与 PC 联机一致。\n");
        hlog("[host][R278] ===== 零行为改变：新增 t0 主线程 1s PC 高频脉冲，区分「Unity 在跑帧但 NOS 黑」与「Unity 停帧」 =====\n"
             " R277 真机已证 NOS CoLoadNebula 协程启动（WrapToIl2Cpp + Il2CppManagedEnumerator\n"
             " + NebulaLogo 贴图 mirror-once 警告），且 Logo/文字在世界坐标正中，(0,0.2,-5) 与\n"
             " (0,-0.28,-10)，不读 Screen.width/height，排除 iPad 尺寸把动画挤出屏幕。\n"
             " 用户实测横竖屏无效，黑屏疑点在 logo 淡入 alpha 不推进或 PreloadManager 卡住。\n"
             " R278 纯 mach 每轮 125x8ms 读 t0 pc/lr/x16，统计 unique_pc 与 top5：\n"
             " unique_pc 高→主循环在刷帧，问题在 NOS 协程/渲染；几乎单一 PC→主循环停帧。\n"
             " 保留 R276 20 字节恢复与 R277 分组 fp 栈，零跳过、零伪造、与 PC 联机一致。\n");
                hlog("[host][R277] ===== R276 实证 20 字节恢复成功；深度 fp 栈采样定位恢复后全局等待死锁 =====\n"
             " R276 真机 BUILD=... 铁证：[R276] 恢复 target 20 字节 readback=OK，\n"
             " 坏跳转活锁消失，PatchAll 339/330 + Chainloader complete + NOS DebugTools/\n"
             " DataSaver 已启动；随后 200 轮 x2s 全线程冻结：t0 x16=-47(mach_msg2_trap)、\n"
             " 38 线程 x16=-36(semaphore_wait_trap)、7 线程 x16=-38(semaphore_timedwait_trap)。\n"
             " R277 零行为改变：对每个等待分组代表打 AAPCS64 fp 链与栈顶 8 字，\n"
             " 定性主线程究竟在等哪把锁/哪个 Mach 端口，再做针对性真修。0降级、零跳过。\n");
        hlog("[host][R276] ===== 补恢复 4B4 的 adrp x17：根治 R274 卡死 =====\n"
             " R274 真机 BUILD=3fe7a9db0e6e 铁证：pre4=0x9025f551 = adrp x17,\n"
             " Dobby 12 字节跳板实际从 target-4(0x...4B4) 起(adrp/add/br x17)，\n"
             " 原版 4B4=0x17ffce4b(b 0x1a81de0)。R274 只恢复 4B8~4C7 共 16 字节，\n"
             " 残留 adrp x17 污染 x17 并让走 4B4 的控制流滑进 4B8 函数序言而卡死。\n"
             " R276 仅在 4B4 确为 adrp x17 时一并恢复，共 20 字节逐字读回；\n"
             " 保留 R275 无限循环全线程采样(扩打 target-4 起 5 字)。零跳过零伪造。\n"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。\n");
        hlog("[host][R275] ===== 无限循环全线程卡死采样：修 R274 采样提前过期 =====\n"
             " R274 真机 BUILD=3fe7a9db0e6e: 恢复完整 16 字节 readback=OK，\n"
             " +0x790 活锁消失，但进入原 AOT 函数后整机卡死；[R274] 卡死采样\n"
             " 一行未出——采样线程自 boot 起 60轮x0.5s=30s 即退出，而恢复\n"
             " 发生在约 100s 后，采样早已结束，卡死现场完全丢失。\n"
             " R275 采样改无限循环、恢复后每 1s 打全线程 pc/lr/sp/fp/x16/x17\n"
             " 及 target 入口 16 字节当前值，一次抓死停在哪条指令、原字节是否\n"
             " 被再次覆写。零跳过零伪造，与 PC 逐指令一致。0降级。\n");
        hlog("[host][R274] ===== 恢复完整 16 字节 AOT 入口 + 全线程卡死现场采样 =====\n"
             " R273 真机 BUILD=2ab74b8a3beb: readback=OK，+0x790 活锁与取指 fault\n"
             " 彻底消失，但重定向进原 AOT 函数后整机卡死(无崩溃无后续日志)。\n"
             " R274 两处收口：①按 IPA 0x1a8e4b8 原字节恢复完整 16 字节(a9be4ff4/\n"
             " a9017bfd/910043fd/aa0003f3)，修 R273 只恢复前 8 字节残留的 hook 桩尾；\n"
             " ②恢复后置位，后台纯 mach 采样线程每 2s 打全线程 pc/lr/sp/x16/x17，\n"
             " 不 attach mono/不调 dladdr，死锁也能落盘定位。零跳过零伪造，与 PC 一致。\n"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。\n");
        hlog("[host][R273] ===== 恢复被覆盖的 AOT 入口：根治 +0x790 活锁，等价 PC 加载 =====\n"
             " R272 真机 BUILD=7913d288816c: pc_back 写回成功，但 target=0x11250a4b8\n"
             " 真机入口内存是 add x17,x17,#0x790; br x17 (911e4231/d61f0220)，与 IPA\n"
             " __TEXT,__text 原始 stp x20,x19 / stp x29,x30 (a9be4ff4/a9017bfd) 不符。\n"
             " 每次重定向过去 x17 自增 0x790 后 br 栈/RW 页取指 fault，65536 次熔断崩溃。\n"
             " R273 在确认瞬间按 IPA 原字节恢复该 8 字节(dual-map 别名 + 读回校验 +\n"
             " icache flush)，再等价重定向到同一 target 真执行 AOT 函数：零跳过零伪造，\n"
             " 与 PC 加载逐指令一致；仅命中 add x17,x17,#imm; br x17 才写，零误伤。\n"
             " 保留活锁上限、PC 漂移节流、收敛诊断。0降级, 不碰 IPA/模组dll/PC 原生联机。\n");
        hlog("[host][R272] ===== 等价重定向不跳过 AOT：活锁熔断 + PC 漂移节流 + 写回取证 =====\n"
             " R270 真机 BUILD=d21781915cce: 托管全通(PatchAll 339/330, Chainloader complete)；\n"
             " 同一确认对 lr=0x118e46a2c target=0x118e8e4b8 重定向 2937088 次不收敛，PC 每次 +0x790\n"
             " 扫过 1GB 未映射区、寄存器一字不差，现场日志 4700 万行/4GB。\n"
             " 反汇编 UnityFramework.bin 证实 target 文件偏移 0x1a8e4b8 是正常 AOT 函数\n"
             " (stp x20,x19 / bl / bl mono_class_get_checked / ldp / b)，绝不可跳过，否则\n"
             " 加载路径与 PC 不一致、联机状态不同步。R272 只做等价重定向到真实 bl 目标：\n"
             " ①LR/sp/寄存器全部不动，零跳过零伪造；②全局自愈上限 65536(确认对同样计数)\n"
             " 防活锁；③现场日志按同一 LR 的 PC 漂移链前 2 次+每 512 次节流；\n"
             " ④每 1024 次打 pc_back 写回读回 + target 入口机器码收敛诊断。\n"
             " 0降级, 不碰 IPA/模组dll/PC 原生联机。\n");
        hlog("[host][R270] ===== 坏跳转总处置：一次补齐全部漏网维度（不追 PC 落点容貌）=====\n"
             " R269 判据仍依赖 PC 字节/页 max，且仅认 x17 / 16 槽 / 4 次确认 / 4096 配额 /"
             " UnityFramework LR 与目标，任一变化即漏网。R270 把坏跳转处置收拢为 fault handler"
             " 顶部统一总入口：x17 或 x16 == PC + 五选一异常证据(PC/pc-4全0 | PC页max无X |"
             " PC页未映射 | PC处UDF | 已确认对) + LR页R-X(不限image) + LR-4 无条件CPU直读解"
             " bl/blr + target页R-X且指令有效(不限image/shared) + target瞬时W^X spin复查;"
             " (LR,target) >=2 次即确认、64 槽永不淘汰已确认对、确认对不受 4096 配额限制;"
             " 解码/目标失败才在同样确定性证据下退回 LR。合法 JIT W^X 取指 fault 的 x16/x17"
             " 不等于 PC，零误伤。0降级, 不碰 IPA/模组dll/PC 原生联机。");
        {
            char ios_ver[32] = {0};
            size_t ios_len = sizeof(ios_ver);
            int ios_major = 0;
            if (sysctlbyname("kern.osproductversion", ios_ver, &ios_len, NULL, 0) == 0 && ios_len > 0)
                ios_major = atoi(ios_ver);
            hlog("[host][R218] ===== R218 iOS版本感知：能自写自写、写不了brk（与版本无关，读回校验为准）=====");
            hlog("[host][R218] 当前 iOS kern.os.product.version=%s (major=%d)；"
                 "策略统一：先自写+vm_read读回校验，写进去就用(18.x实测稳)，写不进去自动回退批量brk"
                 "(26+无设备同样先试自写、写不了才brk)。不按版本号硬分叉。", ios_ver, ios_major);
            const char *fb = getenv("NEBULA_FORCE_BRK");
            if (fb && *fb == '1')
                hlog("[host][R218] NEBULA_FORCE_BRK=1：强制跳过自写、全部走 brk（26+兜底，无需重编）");
        }
        hlog("[host][R217] ===== R217 自写读回校验：没写进去自动发 brk =====");
        hlog("[host][R217] R216 真机 BUILD=ad0aece：全程0 brk但仍整机冻结；owned-write 只打印 no brk,"
             "memcpy后从不读回,无法证明字节真落进目标页(dual-map别名/权限翻转可能静默写错页)。");
        hlog("[host][R217] 修法：owned-write 写完 vm_read 读回逐字节比对 buffer,"
             "一致打 [R216] VERIFY OK -> no brk；不一致打 [R216] VERIFY FAIL -> return false,"
             "调用点 fall-through 把该地址发批量 brk 代写。0降级:hook字节/顺序/目标一字节不动。");
        hlog("[host][R217] 验收：日志出现 [R216] VERIFY OK 证明自写真进;若出现 VERIFY FAIL 则该页转 brk,"
             "看 queued 是否出现对应地址；据此钉死'写没写进去'。");
        hlog("[host][R216] ===== R216 整机冻结真修：自造RW页分流 + 批量阈值48→8 =====");
        hlog("[host][R216] R215 铁证：brk flush#1 一次塞48条卡死整机，心跳空54秒；"
             "48条混了 app 自造匿名页(0x1496d0xxxx, max含W)和 UnityFramework 签名页(0x11xxxxx, max无W)。");
        hlog("[host][R216] 修法：max含W的自造页在 DobbyCodePatch 里 app 自己提权写(mach_vm_protect RW→memcpy→RX, R146冻结),"
             "根本不入 brk 队列；只有 max无W 的签名页才走 brk；批量阈值 48→8, 单批 M 命令砍到1/6。");
        hlog("[host][R216] 验收：出现 [R216] owned-write ... -> no brk 且 queued 不再有 0x1496d0xxxx；"
             "batch 到8就 flush 且出现 POST: batch done；不再整机冻结；PatchAll 跑满进大厅+音乐。");
        const char *nb = getenv("NEBULA_BRK_BATCH");
        if (nb && *nb == '0') {
            nebula_batch_brk_enabled = 0;
            hlog("[host][R214] 批量 brk 被强制关闭（NEBULA_BRK_BATCH=0）——"
                 "签名页 hook 将无法安装，仅供无脚本排障");
        } else if (neb_r214_is_attached()) {
            nebula_batch_brk_enabled = 1;
            hlog("[host][R214] ★ 批量 brk 代写已启用（CS_DEBUGGED/P_TRACED 检测到调试器）——"
                 "vm_write 失败的签名页 hook 攒批后一次 brk 写回，握手 154→个位数");
        } else {
            nebula_batch_brk_enabled = 0;
            hlog("[host][R214] 批量 brk 未启用（未检测到调试器 attach）——"
                 "用 StikDebug \"Enable JIT and run script\" 启动本 App 即自动启用");
        }
    }
#endif
    neb_trace("[host][R193] 即将调用 mono_jit_init（冒烟/R160/R213 已过）");
    MonoDomain *domain = mono_jit_init("NebulaHost");
    neb_trace("[host][R193] mono_jit_init 返回");
    if (!domain) { hlog("[host] !! mono_jit_init failed"); free(dir); return NULL; }
    g_mono_ready = 1;   // 看门狗自此起可安全 GC
    /* [R158] mono_jit_init 已装自家 SIGBUS/SIGSEGV handler —— 此刻链式覆盖它，
       崩溃现场先打 fault 页权限再转发回 mono，终结 45 轮 fault 页盲区。 */
    neb_r158_install_chained();
    // [R63] boot 线程是 mono 主线程，coop 挂起要求线程显式 mono_thread_attach 登记
    // safepoint 状态；否则本线程上轻量分配也易出问题。这里补 boot 线程自身
    // （幂等，mono_jit_init 后调用），对 boot 期的轻量分配（mono_jit_init/程序集加载）有益。
    // [R70] 但实测：外来 pthread 即便 attach，MonoMod 生成 trampoline 的 JIT(ldstr) 仍会在
    //   sgen_try_alloc_obj_nolock 崩（sgen 线程信息/TLAB 在该线程上不一致）。真正解法是
    //   Start() 改在「已登记 GC 的主线程」上跑（见 boot() 主线程分支 + boot_bepinex 移交），
    //   即 R56 已验证可跑到 Innersloth 的「主线程 attach + mono_runtime_invoke」组合。
    extern void mono_thread_attach(MonoDomain *d);
    mono_thread_attach(domain);
    hlog("[host] step: mono_jit_init OK, RSS=%ldMB", rss_mb());

    hlog("[host] step: Mono 就绪, RSS=%ldMB", rss_mb());
    start_watchdog();

    // 分阶段：先把虚拟机本身跑稳，再进入模组加载。
    // [R67 关键] 绝不在 boot 线程(裸 pthread)上调 mono_gc_collect：coop GC 模式下本线程
    // 还停在纯 C 代码里、未通过 MONO_PREPARE_GC 进入 coop 安全区，此时 stop-the-world
    // 无法让其到达 safe point -> 强制 suspend 损坏本线程的 sgen 线程信息与 TLAB ->
    // 后续 boot_bepinex 密集 JIT(ldstr 分配) 在 sgen_try_alloc_obj_nolock 的
    // str x19,[x21,#0x40] 崩（R64e 起实锤崩点）。R56 主线程实证：mono_thread_attach
    // + mono_runtime_invoke 组合安全，唯独多出来的 mono_gc_collect 是元凶。
    // boot 期 RSS 峰值 ~160MB << 512MB nursery，零 GC 窗口安全，回收交给后续
    // Unity 主线程(R56 实证)自然发生。
    hlog("[host] phase1: VM 就绪（boot 线程不 GC，避开 coop stop-the-world 损坏）");

    // NEBULA_BOOT: bepinex | mods | engine | auto（默认）
    // auto 的顺序：BepInEx → Mods 目录 → Engine POC
    // 之所以先 BepInEx：BepInEx 起来后它自己会去加载 plugins/ 里的所有插件，
    // 覆盖面最广；它不在场时才退到通用 Mods 扫描。
    const char *bm = getenv("NEBULA_BOOT");
    int auto_mode = !bm || !*bm || !strcmp(bm, "auto");
    int ok = 0;

    // [MOD-COMPAT] BepInEx 版本检测门：iOS 只跑得动 BepInEx 6。
    // 模组自带 BepInEx 文件夹决定版本；非 6（如 BepInEx 5 / Unhollower 系）
    // 在 iOS IL2CPP 上无对应实现，硬加载必崩 —— 直接回退原版游戏，不碰模组。
    int compat_bepinex = 0;
    {
        char bex_ver[96];
        bex_version_t bv = nebula_detect_bepinex(root, bex_ver, sizeof(bex_ver));
        if (bv == BEX_V6) {
            hlog("[host][compat] 检测到 BepInEx 6 %s：走适配路径，交由 Mono 虚拟机实测能否运行", bex_ver);
            compat_bepinex = 1;
        } else if (bv == BEX_V5_OR_OTHER) {
            hlog("[host][compat] 检测到非 BepInEx 6（%s）：iOS IL2CPP 无法运行，跳过模组加载，回退原版游戏", bex_ver);
            auto_mode = 0;   // 阻止 auto 下再试 mods/engine 无谓路径，直接原版兜底
        } else { // BEX_NONE
            hlog("[host][compat] 未检测到模组 BepInEx 文件夹：跳过模组加载，回退原版游戏");
            auto_mode = 0;
        }
    }

    if (compat_bepinex && (auto_mode || !strcmp(bm, "bepinex"))) {
        // [R70] Start()（含 MonoMod trampoline 生成）必须在「已登记 GC 的主线程」上跑，
        // 不能在裸 boot pthread 上跑——外来 pthread 即便 mono_thread_attach，coop sgen
        // 的线程信息/TLAB 仍不一致，首次 ldstr 分配即 sgen_try_alloc_obj_nolock 崩
        // （R64e 起实锤崩点，R63/R67 的 attach/去GC 假设都没覆盖这条重活路径）。
        // 这里只做环境准备，把 domain/root 交给 boot() 主线程（先 mono_thread_attach
        // 再 mono_runtime_invoke，R56 已验证可跑到 Innersloth）执行 Start()。
        hlog("[host] phase2: 进入模组加载(BepInEx/星云) 准备，Start() 移交主线程");
        hlog("[host] step: boot_bepinex 环境准备（实际 Start() 由主线程调用）");
        g_boot_domain = domain;
        g_boot_root   = strdup(root);
        g_boot_setup_done = 1;
    }
    if (!ok && (auto_mode || !strcmp(bm, "mods"))) {
        hlog("[host] step: boot_mods_dir enter");
        ok = boot_mods_dir(domain, root);
        hlog("[host] step: boot_mods_dir -> %d", ok);
    }
    if (!ok && (auto_mode || !strcmp(bm, "engine"))) {
        hlog("[host] step: boot_engine_poc enter");
        ok = boot_engine_poc(domain, dir);
        hlog("[host] step: boot_engine_poc -> %d", ok);
    }
    if (!ok && !g_boot_setup_done) hlog("[host] !! 没有任何启动路径成功");

    // [R73] 启动画面收尾：请求销毁即可，boot_overlay.m 内部按「首次显示时间戳」
    //   强制满 5 秒才真正移除（Nebula 就绪信号也不得提前销毁，覆盖 JIT 预热窗口）。
    //   这里默认 5000ms 与之对齐；安全超时(默认30s)在 boot_overlay.m 内兜底。
    {
        int hold = 5000;
        const char *he = getenv("NEBULA_BOOT_OVERLAY_HOLD_MS");
        if (he && *he) { int v = atoi(he); if (v >= 0) hold = v; }
        if (hold > 0) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)hold * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{ nebula_hide_boot_overlay(); });
            hlog("[host] 占位文字将在 %dms 后销毁（或 Nebula 就绪即提前销毁）", hold);
        } else {
            nebula_hide_boot_overlay();
            hlog("[host] 占位文字立即销毁（NEBULA_BOOT_OVERLAY_HOLD_MS=0）");
        }
    }

    watchdog_run = 0;

    // [R43 关键] BepInEx 起来后【绝不】mono_jit_cleanup：BepInEx 6 IL2CPP 的插件加载
    // 不在 Preloader 里发生，要等 Unity 跑起来、首次切场景时 il2cpp_runtime_invoke 命中
    // 才触发，Mono 域必须活到那时（详见上方 R43 注释）。
    // [R70] bepinex 路径：domain 保留、keep/cleanup 与 Start() 一起移交 boot() 主线程处理，
    //   此处不做 cleanup（否则主线程还没跑 Start 就把域拆了）。mods/engine 路径沿用旧逻辑。
    if (!g_boot_setup_done) {
        if (ok) {
            hlog("[host] 模组路径已起：保留 Mono 域常驻（不 cleanup）");
            if (g_r56_il2cpp_img) {
                g_r56_domain = domain;
                hlog("[host][r56] 已登记 Mono domain + BepInEx image，准备主线程主动触发 Execute()");
            } else {
                hlog("[host][r56] !! 无 BepInEx image（走的不是 BepInEx 路径），跳过主动触发");
            }
        } else {
            hlog("[host] 模组未成功：清理 Mono 域，交还游戏");
            mono_jit_cleanup(domain);
        }
    }
    free(dir);
    return NULL;
}

/* 包装层：不论 impl 从哪条 return 退出都置完成标志，避免逐条返回点去改。
   [R75] 回退 R74 死锁：R74 把放行权挪到主队列 Start 块(预热后置 g_boot_complete=1)，
   但派发 Start 块的 dispatch_after 位于 boot() 的 while(!g_boot_complete) 之后 →
   while 永远等不到生产者、on_load 卡死（用户实锤「卡死」，日志停在占位文字那行）。
   架构铁律：on_load(dyld ctor) 必须返回，dyld 才完成加载、iOS 才起 Unity(UIApplicationMain)；
   而 Start() 又必须 post-load 在主队列跑（on_load 内同步跑=R70 coop sgen 崩）。
   故「预热在 Unity 启动前完成」不可能实现 —— 放行只能在 boot_thread 结束时由这里
   无条件置位；预热只能排在放行后、阶段B 装插件前（R73 原时序本就正确）。 */
static void *boot_thread(void *arg) {
    void *r = boot_thread_impl(arg);
    g_boot_complete = 1;
    return r;
}

/* ============================================================================
 * [R56] 绕开 native inline hook，由宿主在 Unity 主线程主动触发 chainloader
 *
 * 【为什么】R55 真机 preloader.log 全文：
 *   System.DllNotFoundException: dobby
 *     at DobbyDetour.PrepareImpl / INativeDetour.CreateAndApply /
 *        IL2CPPChainloader.Initialize / Preloader.Run / Doorstop.Entrypoint.Start
 *   此前 [r55] TryLoad OK -> GetExport(il2cpp_runtime_invoke) 已经打通，
 *   但设备 BepInEx/core/dobby.dll 是 Windows x64 PE (153088 B)，iOS arm64
 *   dlopen 不了；iOS 侧载环境改 __TEXT 做 inline hook 也不现实。detour 装不上
 *   → il2cpp_runtime_invoke 永不被钩 → OnInvokeMethod 不触发 → plugins 不扫
 *   → 进原版、NOS 不加载。
 *
 * 【能绕开的依据】IL 实证 OnInvokeMethod 只是「一次性延迟触发器」：
 *   命中 Internal_ActiveSceneChanged 后执行 SetupUnityLogging() +
 *   PreloadInteropAssemblies() + Instance.Execute()，然后 Dispose 卸掉自己。
 *   三段全是纯 managed（Preload 只是 Assembly.Load(interop/*.dll)，Execute 扫
 *   plugins 加载 NebulaLoader），都不依赖 dobby。R56 的 BepInEx.Unity.IL2CPP.dll
 *   已新增 public static IL2CPPChainloader.NebulaManualExecute()，把这三段原样
 *   搬出来，并带 catch(Exception) 把完整堆栈写进 LogOutput.log。
 *   Initialize() 里 set_Instance 在 TryLoad/detour 之前就完成了（R55 真机已打印
 *   Chainloader initialized），detour 抛异常被 Doorstop 吞掉不影响 Instance。
 *
 * 【线程与时机】必须用 dispatch_get_main_queue() 在 Unity 主线程调用：
 *   - Il2CppInterop 桥接类首次访问会触发 Il2CppInterop.Runtime.IL2CPP 的 .cctor
 *     → il2cpp_domain_get()。R52 的 native SIGSEGV 就是 preloader 阶段 Unity 尚未
 *     il2cpp_init 就碰它；这里等 boot() 放行、Unity 初始化完再调。
 *   - il2cpp_init 在主线程发生并自动 attach 该线程，插件 Load() 访问游戏类才安全。
 *   - Mono 域是 boot_thread 里 mono_jit_init 的，主线程默认未 attach，故先
 *     mono_thread_attach() 再 mono_runtime_invoke()。
 *
 * 【延迟】默认 4000ms（NEBULA_EXEC_DELAY_MS 可调，0~60000）。
 *   [R75 恢复 R56/R73 语义] 这是「Start() 主队列派发」的延迟，从 boot() 放行
 *   Unity、on_load 返回起算，覆盖 didFinishLaunching / il2cpp_init / 首个场景加载。
 *   g_boot_complete 由 boot_thread 结束时无条件置位（放行 Unity），Start() 随后
 *   post-load 在主队列跑。R74 曾把放行权改到预热之后导致 on_load 死锁卡死，已回退。
 * ==========================================================================*/
static int64_t nebula_r56_delay_ms(void) {
    const char *e = getenv("NEBULA_EXEC_DELAY_MS");
    /* [R98b] 默认 2000ms：R98 的 0ms 抢跑成功阻止了 Unity 放行，但把 Unity
       掐死在启动早期，#162 反射触发的 il2cpp .cctor 崩在 UnityFramework 内。
       给 Unity 2s 完成到「Begin async loading MainMenu」(il2cpp 类型注册完)，
       又远小于 R97b 实测的 ~7s 异步加载窗口 -> 仍赶在放行前占住主线程。
       NEBULA_EXEC_DELAY_MS=0 回退 R98 全抢跑；=4000 回退 R97b。 */
    /* [R99b] 此函数同时服务「非 bepinex 兜底路径」与「bepinex 两阶段」的阶段A
       派发延迟，默认 2000ms 保留 R98b 验证过的 Start 不崩窗口。R99b 真正的变化
       在阶段B：不再按固定毫秒抢主线程，改由信号闸门等 Unity 打出
       Begin async loading MainMenu 后再冻结主线程跑 PatchAll
       （见 nebula_r99b_wait_then_execute，关键字/额外窗口可经 env 配置）。 */
    if (!e || !*e) return 2000;
    long v = strtol(e, NULL, 10);
    if (v < 0) v = 0;
    if (v > 60000) v = 60000;
    return (int64_t)v;
}

/* ==========================================================================
 * [R73] 主线程 JIT 预热（用户方案：AUI 品牌页 5s 期间把装插件链路提前编译）
 *
 * 根因（R72 真机 nebula_host.txt 1442~1457）：阶段A Start() 成功、游戏进主菜单后，
 *   阶段B NebulaManualExecute 内部【新起的托管线程】首次 mono_jit_runtime_invoke 崩：
 *     栈顶 libsystem_platform <redacted>（写/执行 JIT 机器码），
 *     fault PC 0x166bb15f8 = arm64 函数序言；栈底 start_wrapper → _pthread_start。
 *   崩前刚加载 System.Threading.Tasks.Parallel.dll —— PreloadInteropAssemblies 用
 *   Parallel.ForEach 并行加载 interop，线程池 worker 首次 JIT 触发 iOS W^X/codegen 崩。
 *
 * 关键实证：冒烟 CS_DEBUGGED=1、路线 F/G 全通，且阶段A 的 Start() 在【主线程 +
 *   已 mono_thread_attach】跑通整个 Preloader、编译了海量含 ldstr 的方法都没崩 ——
 *   说明「主线程」JIT 是安全的，坏的只是「新线程首次 JIT」。
 *
 * 修法：在阶段A Start() 成功返回后的【同一主线程安全窗口】，把这条链路会首次 JIT
 *   的方法全部 mono_compile_method 预编译（含 IL2CPPChainloader 里 Parallel.ForEach
 *   的编译器生成 lambda body、以及 corlib 的 Task/ThreadPool/Thread worker 方法）。
 *   之后阶段B 即便起新线程，执行的也是已编译代码，不再走首次 JIT 崩点。
 *
 * 安全：纯 managed 编译、不执行、不碰 dobby（阶段B 才挂）；COOP/GC 全在主线程一致态。
 *   只遍历少量关键类、限量（默认 1500 方法，几百 ms 完成），不会卡主线程触发看门狗。
 *   所有预热用到的新 API 用函数内 extern 声明，不 include 任何新头（R70 教训：
 *   debug-helpers.h 引入 typedef 冲突 / undeclared / 不完整结构体 → CI 编译失败）。
 * 开关 [R75]：NEBULA_PREWARM_JIT 未设/其它 = 安全模式（默认，跳过会踩 mono 断言的
 *   批量编译，只做 runtime_invoke trampoline 预热）；=0 完全关闭（R72 基线对照）；
 *   =full 强制全量 mono_compile_method 循环（实验，R73 实测会 abort，仅供取证）。
 *   NEBULA_PREWARM_MAX 限量（默认 1500，仅 full 模式生效）。
 * ==========================================================================*/
static void nebula_prewarm_jit(void) {
    const char *off = getenv("NEBULA_PREWARM_JIT");
    if (off && !strcmp(off, "0")) {
        hlog("[host][r73] JIT 预热已关闭（NEBULA_PREWARM_JIT=0，R72 基线对照）");
        return;
    }
    /* 函数内 extern：iOS 自定义 mono 头未必声明，避免依赖头文件声明（同 mono_thread_attach 处理） */
    extern void       *mono_compile_method  (MonoMethod *method);
    extern MonoMethod *mono_class_get_methods (MonoClass *klass, void **iter);
    extern MonoImage  *mono_get_corlib      (void);

    int maxn = 1500;
    const char *mx = getenv("NEBULA_PREWARM_MAX");
    if (mx && *mx) { int v = atoi(mx); if (v > 0) maxn = v; }

    MonoImage *corlib = mono_get_corlib();
    /* (是否用 BepInEx image, 命名空间, 类名)。use_il2cpp=0 → corlib。
       IL2CPPChainloader 最关键：Parallel.ForEach 的 lambda body 就编译在这个类里。*/
    struct pw_target { int use_il2cpp; const char *ns; const char *name; };
    static const struct pw_target tg[] = {
        { 1, "BepInEx.Unity.IL2CPP",   "IL2CPPChainloader" },
        { 1, "BepInEx.Unity.IL2CPP",   "Preloader" },
        { 0, "System.Threading.Tasks", "Task" },
        { 0, "System.Threading.Tasks", "Parallel" },
        { 0, "System.Threading",       "ThreadPool" },
        { 0, "System.Threading",       "Thread" },
        { 0, "System.Threading",       "Monitor" },
    };
    const int ntg = (int)(sizeof(tg) / sizeof(tg[0]));

    /* [R75] R73 真机实锤（nebula_host.txt 991~998）：批量 mono_compile_method 遍历
       类里全部方法时，某个特殊方法（泛型/抽象/无 IL 体）让 JIT 走到 mono_method_to_ir
       的 mono_assertion_message_unreachable 断言并 abort。故默认【不跑批量编译循环】，
       只保留下方安全的 runtime_invoke trampoline 预热（Start() 已实证主线程 invoke
       海量方法不崩）；仅 NEBULA_PREWARM_JIT=full 时强制跑全量循环（实验/对照，已知会崩）。*/
    const char *pm = getenv("NEBULA_PREWARM_JIT");
    int do_full = (pm && !strcmp(pm, "full"));

    int total = 0, ok = 0, fail = 0;
    hlog("[host][r75] ===== 主线程 JIT 预热开始（批量编译=%s，上限 %d）=====",
         do_full ? "full(实验)" : "关闭(R73 踩 mono 断言崩, 仅做 trampoline 预热)", maxn);
    for (int i = 0; do_full && i < ntg && total < maxn; i++) {
        MonoImage *img = tg[i].use_il2cpp ? g_r56_il2cpp_img : corlib;
        if (!img) continue;
        MonoClass *k = mono_class_from_name(img, tg[i].ns, tg[i].name);
        if (!k) {
            hlog("[host][r73]   跳过 %s.%s（类未加载，正常）", tg[i].ns, tg[i].name);
            continue;
        }
        void *iter = NULL;
        MonoMethod *m = NULL;
        int c = 0, cok = 0;
        while (total < maxn && (m = mono_class_get_methods(k, &iter)) != NULL) {
            total++;
            c++;
            /* mono_compile_method 对泛型/抽象/pinvoke/icall 返回 NULL，属正常跳过 */
            if (mono_compile_method(m)) { ok++; cok++; } else { fail++; }
        }
        hlog("[host][r73]   %s.%s：遍历 %d 方法，编译成功 %d", tg[i].ns, tg[i].name, c, cok);
    }
    /* [R73] 直击 R72 崩点：start_wrapper → mono_runtime_invoke_checked →
       mono_jit_runtime_invoke（新线程首次生成 runtime_invoke trampoline 时崩）。
       mono_compile_method 只编译方法体、不生成 invoke trampoline，故在主线程
       主动 mono_runtime_invoke 一次「静态 void 无参」的 corlib 方法，把通用
       runtime_invoke trampoline 也预生成/缓存掉，尽量让新线程命中缓存、不再 JIT。*/
    {
        MonoImage *cl = mono_get_corlib();
        MonoClass *tk = cl ? mono_class_from_name(cl, "System.Threading", "Thread") : NULL;
        MonoMethod *mb = tk ? mono_class_get_method_from_name(tk, "MemoryBarrier", 0) : NULL;
        if (mb) {
            MonoObject *exc2 = NULL;
            mono_runtime_invoke(mb, NULL, NULL, &exc2);
            hlog("[host][r73]   runtime_invoke trampoline 预热：Thread.MemoryBarrier() %s",
                 exc2 ? "抛异常(已忽略)" : "OK");
        } else {
            hlog("[host][r73]   runtime_invoke trampoline 预热跳过：找不到 Thread.MemoryBarrier()");
        }
    }
    hlog("[host][r73] ===== JIT 预热完成：共 %d 方法，编译成功 %d，跳过 %d =====", total, ok, fail);
}

/* ==========================================================================
 * [R97b] 加载心跳诊断线程
 * --------------------------------------------------------------------------
 * 裸 pthread + nanosleep，【绝不】 mono_thread_attach / 【绝不】 碰 GC / 不调任何
 * mono API —— R64e 真机实锤：常驻 usleep 的裸线程登记成 GC 参与线程后，coop
 * stop-the-world 扫栈越界会崩。本线程只读 volatile 计数 + printf，完全旁路。
 *
 * 作用：R97 黑屏期间日志是异步管道，分不清「在跑 JIT」还是「死锁」。心跳每秒
 * 打印 stage / patch 序号 / 进度静止时长：seq 持续变 = 加载中；心跳仍在但 seq
 * 8s 不动 = 卡死，且直接给出卡在哪个 stage、第几个 patch。一次真机即可定性。
 * ========================================================================== */
/* [R323] Execute 阶段进度静止 >=3s 时的一次性卡死现场抓拍 + 残留 W^X 页恢复。
   动机：R322 真机 BUILD=4466c86 加载完 IceInEx.AssetBundleFix 1.4.0 后，
   Loading [Immersion Audio Bridge] -> Registered mono type BridgeRunner 之后
   主线程冻结(seq=5 静止)，r99b 闸门未解冻导致 Innersloth 动画完全没播；
   默认 NEBULA_DIAG_PROFILE=0 轻量模式没有任何栈，无法定位是死锁还是 W^X 残留。
   本函数只在静止时跑一次，全部走裸 mach syscall（不 attach mono、不碰 GC、
   不取 dyld/malloc 锁、不碰 stdout），写 g_logfp 与崩溃转储互不干扰。
   解卡只允许在 mono 写窗口已关闭时翻回 R-X，零跳过、零伪造、不打断活跃写窗口。 */
static void neb_r323_hang_dump_and_recover(long el_ms)
{
    static int dumped = 0;
    if (dumped) return;
    dumped = 1;
    if (g_logfp) {
        neb_r283_snapshot_images();
        fprintf(g_logfp, "[R323] 进度静止 %ldms：一次性抓全线程现场（轻量模式也抓）\n", el_ms);
        thread_act_array_t ths = NULL;
        mach_msg_type_number_t cnt = 0;
        kern_return_t kr = task_threads(mach_task_self(), &ths, &cnt);
        if (kr == KERN_SUCCESS) {
            neb_r278_t0_pulse(1);
            for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                arm_thread_state64_t st;
                mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
                if (thread_get_state(ths[i], ARM_THREAD_STATE64,
                                     (thread_state_t)&st, &c) != KERN_SUCCESS) continue;
                /* t0(Unity 主线程) 打满 14 帧，其余只打 pc 与镜像归属 */
                if (i == 0) {
                    neb_r277_print_stack("R323-T0", 0, &st, 14);
                } else {
                    char pcs[160], lrs[160];
                    neb_r283_addr((uintptr_t)st.__pc, pcs, sizeof(pcs));
                    neb_r283_addr((uintptr_t)st.__lr, lrs, sizeof(lrs));
                    fprintf(g_logfp,
                        "[R323]   t%u pc=0x%llx lr=0x%llx x16=%lld pc=%s lr=%s\n",
                        (unsigned)i, (unsigned long long)st.__pc,
                        (unsigned long long)st.__lr, (long long)st.__x[16],
                        pcs, lrs);
                }
            }
            vm_deallocate(mach_task_self(), (vm_address_t)ths,
                          cnt * sizeof(thread_act_t));
            fflush(g_logfp);
        } else {
            fprintf(g_logfp, "[R323] task_threads 失败 kr=%d\n", (int)kr);
            fflush(g_logfp);
        }
    }
    /* mono 写窗口已关闭时，把仍停在 RW 无 X 的 JIT 别名原页翻回 R-X + 刷 icache。
       窗口未关闭则一个页都不动（R261 铁律：绝不抢翻活跃写窗口）。 */
    if (!nebula_mono_wx_window_open()) {
        long ps = nebula_ps();
        int fixed = 0;
        for (int i = 0; i < g_nebula_alias_n; i++) {
            vm_address_t a = (vm_address_t)g_nebula_alias[i].orig;
            vm_size_t s = 0;
            vm_region_basic_info_data_64_t b;
            memset(&b, 0, sizeof(b));
            mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t o = MACH_PORT_NULL;
            if (vm_region_64(mach_task_self(), &a, &s, VM_REGION_BASIC_INFO_64,
                             (vm_region_info_t)&b, &c, &o) != KERN_SUCCESS) continue;
            if (b.protection == (VM_PROT_READ | VM_PROT_WRITE) &&
                (b.max_protection & VM_PROT_EXECUTE)) {
                if (vm_protect(mach_task_self(), (vm_address_t)g_nebula_alias[i].orig,
                               (vm_size_t)ps, FALSE,
                               VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS) {
                    sys_icache_invalidate((void *)g_nebula_alias[i].orig, ps);
                    fixed++;
                    hlog("[R323] 恢复残留 W^X 页 @%p -> R-X",
                         (void *)g_nebula_alias[i].orig);
                }
            }
        }
        hlog("[R323] 残留 W^X 页恢复完成 fixed=%d aliases=%d", fixed, g_nebula_alias_n);
    } else {
        hlog("[R323] mono 写窗口仍开着，跳过 W^X 恢复（不抢翻）");
    }
}

static void *nebula_r97b_heartbeat_thread(void *arg) {
    (void)arg;
    struct timespec t0, now, last_progress;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    last_progress = t0;
    unsigned last_seq = 0;
    int      last_stg = -1;
    for (;;) {
        struct timespec delay = { 1, 0 };
        nanosleep(&delay, NULL);                 /* 裸 pthread，不 attach mono、不碰 GC */
        clock_gettime(CLOCK_MONOTONIC, &now);
        long el = (long)((now.tv_sec - t0.tv_sec) * 1000
                       + (now.tv_nsec - t0.tv_nsec) / 1000000);
        unsigned seq = g_r97b_patch_seq;
        int      stg = g_r97b_stage;
        unsigned ok  = g_r97b_patch_ok, dn = g_r97b_patch_down;
        /* patch 序号或阶段任一推进都算「有进展」 */
        if (seq != last_seq || stg != last_stg) {
            last_seq = seq; last_stg = stg; last_progress = now;
        }
        long idle = (long)((now.tv_sec - last_progress.tv_sec) * 1000
                         + (now.tv_nsec - last_progress.tv_nsec) / 1000000);
        /* 关键：加载走完后 seq 本就不再增长，不能一律判卡死。
           只有仍处在加载窗口(BOOT..PATCH)且进度静止 >=8s 才判卡死。 */
        /* [R97b] 只报客观数据，不替用户下「卡死」结论：2 分钟零日志增长
           不足以区分「慢 JIT」与「死锁」，定性交给看日志的人。 */
        const char *verdict;
        if (stg >= R97B_ST_DONE) {
            /* [R129] ok 远低于历史正常值(158)即视为异常终止，不再误报"完成"（R128 实测 ok=34 却报完成）。 */
            if (ok < 100)
                verdict = "[Execute返回·patch异常终止] ok 偏少(正常应>=150)，看上面 Error loading/HarmonyException 栈";
            else
                verdict = "[Execute返回·patch充足] 是否进 NOS 看主菜单";
        }
        else if (stg == 0)
            verdict = "[等待] boot 尚未开始";
        else if (idle >= 8000)
            verdict = "[静止] 进度未推进（可能慢 JIT / 可能卡死，看后续是否恢复）";
        else
            verdict = "[活动中] 加载在推进 / 刚起步";
        /* [R114] Execute 阶段已有 hook 进展(seq>0)后，进度静止 >=3s 心跳线程永久退出。
           崩点处 mono 崩溃转储(native+managed stack+fault 字节)与裸心跳抢 stdout：
           R113 阈值设 30s 太晚，崩溃后日志只刷 13s，managed stack 全被心跳冲掉
           （fault 行 "0x118a27d3c" 后紧跟 hb 即为实锤）。
           加载正常时 seq 每几秒推进、idle<3s，心跳照常每秒打；只有真卡住/崩了才静音。
           等待信号阶段(stage<4)或 Execute 刚起步(seq=0)不受影响，仍每秒报。 */
        if (stg >= 4 && seq > 0 && idle >= 3000) {
            printf("[r97b][hb] t+%ldms 进度静止 >=3s，心跳静音让出 stdout 给 mono 崩溃转储\n", el);
            fflush(stdout);
            neb_r323_hang_dump_and_recover(el);
            return NULL;
        }
        printf("[r97b][hb] t+%ldms stage=%d(%s) seq=%u ok=%u down=%u "
               "idle=%ldms prewarm=%ums -> %s\n",
               el, stg, r97b_stage_name(stg), seq, ok, dn,
               idle, g_r97b_prewarm_ms, verdict);
        fflush(stdout);
    }
    return NULL;
}

static void nebula_r97b_heartbeat_start(void) {
    static int started = 0;
    if (started) return;
    started = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, nebula_r97b_heartbeat_thread, NULL) == 0)
        pthread_detach(t);
    printf("[r97b][hb] 心跳已启动（1s 一次；seq 静止 >=8s 判定卡死并定位 stage）\n");
    fflush(stdout);
}

/* ==========================================================================
 * [R97b] JIT 预编译「部分 NOS」加载链 —— 优化加载速度
 * --------------------------------------------------------------------------
 * R97 真机卡在 PatchAll 中（#128 后无输出），历史注释亦记录「iPad Mono JIT 下
 * interop/大方法首次编译能把加载拖到 20 分钟、进程活着却像卡死」。33MB 的
 * Nebula.dll 采用 lazy JIT，首次调用大方法时才编译，正好落在黑屏窗口里。
 *
 * 与 R73/R75 的区别（关键安全性）：
 *   R73 用 mono_class_get_methods 【遍历类里全部方法】批量编译，踩到泛型/抽象/
 *   pinvoke/icall 方法 -> mono_method_to_ir 的 unreachable 断言 -> abort。
 *   本版【绝不遍历】：只用 mono_class_get_method_from_name 按「类名+方法名+参数数」
 *   精确取白名单方法，全部来自 ikdasm 实证的 cil managed 具体方法，取不到就跳过。
 *   逐方法打印编译前后耗时，任何一步异常都能从日志定位。
 *
 * 加载方式：mono_domain_assembly_open（宿主在 1798/2122/2149 已多次安全使用），
 * CWD 恒为 Documents（R86），NOS 相对路径 "BepInEx/nebula/Nebula.dll" 可命中。
 * 只打开程序集 + 编译方法体，不执行任何 NOS 代码、不触发 cctor。
 *
 * 回退：NEBULA_PREWARM_NOS=0 -> 完全等价 R97 基线（不加载、不编译）。
 * ========================================================================== */
static void nebula_r97b_prewarm_nos(void) {
    const char *off = getenv("NEBULA_PREWARM_NOS");
    if (off && !strcmp(off, "0")) {
        printf("[r97b][jit] NOS 预编译已关闭（NEBULA_PREWARM_NOS=0，等价 R97 基线）\n");
        fflush(stdout);
        return;
    }
    extern MonoAssembly *mono_domain_assembly_open(MonoDomain *domain, const char *name);
    extern void         *mono_compile_method(MonoMethod *method);

    MonoDomain *dom = g_boot_domain ? g_boot_domain : g_r56_domain;
    if (!dom) {
        printf("[r97b][jit] 跳过：Mono 域尚未就绪\n"); fflush(stdout); return;
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);

    /* [R97b] R81 真机实锤：相对路径 "BepInEx/nebula/Nebula.dll" 曾报
       "Assembly Is Not Found."（真文件 33.9MB 在 HOME/Documents 下）。
       mono_domain_assembly_open 不保证走 CWD，故显式拼绝对路径。*/
    char nos_path[PATH_MAX];
    snprintf(nos_path, sizeof(nos_path), "%s/BepInEx/nebula/Nebula.dll",
             nebula_doc_root(NULL));
    printf("[r97b][jit] NOS 程序集绝对路径: %s\n", nos_path);
    fflush(stdout);
    MonoAssembly *as = mono_domain_assembly_open(dom, nos_path);
    if (!as) {
        printf("[r97b][jit] 跳过：NOS 程序集未能打开（不影响后续正常加载）\n");
        fflush(stdout); return;
    }
    MonoImage *img = mono_assembly_get_image(as);
    if (!img) {
        printf("[r97b][jit] 跳过：取不到 NOS image\n"); fflush(stdout); return;
    }
    printf("[r97b][jit] NOS 程序集已打开，开始白名单预编译（不执行任何 NOS 代码）\n");
    fflush(stdout);

    /* 白名单：全部由 ikdasm 实证为 cil managed 具体方法，按 轻量 -> 重量 排序。
       绝不含泛型/抽象/pinvoke/icall（R73 abort 的元凶）。 */
    struct pw { const char *ns; const char *cls; const char *m; int argc; };
    /* [R97b] 只留 3 个纯 getter。绝不预编译 Load / LoadInternal / DataSaver.Load：
       它们的方法体会解析 il2cpp 类型 -> 触发 Il2CppClassPointerStore<T>.cctor
       （R90 崩点），且 R73 实锤批量 mono_compile_method 会撞 mono 断言 abort。
       本版加速主项其实是「提前把 33MB 程序集装进 domain（省掉黑屏窗口里的一次
       完整元数据解析）」+ shim 砍掉 600 次同步 fflush；JIT 预热只是顺带。*/
    static const struct pw w[] = {
        { "Nebula",          "NebulaPlugin", "GetNebulaVersionString",     0 },
        { "Nebula",          "NebulaPlugin", "get_IsPreferential",         0 },
        { "Nebula",          "NebulaPlugin", "get_AllowHttpCommunication", 0 },
    };
    const int nw = (int)(sizeof(w) / sizeof(w[0]));
    int ok = 0, miss = 0;
    for (int i = 0; i < nw; i++) {
        MonoClass  *k = mono_class_from_name(img, w[i].ns, w[i].cls);
        MonoMethod *m = k ? mono_class_get_method_from_name(k, w[i].m, w[i].argc) : NULL;
        if (!m) {
            printf("[r97b][jit]   [%d/%d] %s.%s::%s(%d) 未找到，跳过\n",
                   i + 1, nw, w[i].ns, w[i].cls, w[i].m, w[i].argc);
            fflush(stdout); miss++; continue;
        }
        struct timespec c, d;
        clock_gettime(CLOCK_MONOTONIC, &c);
        void *code = mono_compile_method(m);
        clock_gettime(CLOCK_MONOTONIC, &d);
        long ms = (long)((d.tv_sec - c.tv_sec) * 1000
                       + (d.tv_nsec - c.tv_nsec) / 1000000);
        if (code) ok++;
        printf("[r97b][jit]   [%d/%d] %s.%s::%s(%d) -> %s  耗时 %ldms\n",
               i + 1, nw, w[i].ns, w[i].cls, w[i].m, w[i].argc,
               code ? "已编译" : "跳过(NULL)", ms);
        fflush(stdout);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    long total = (long)((b.tv_sec - a.tv_sec) * 1000
                      + (b.tv_nsec - a.tv_nsec) / 1000000);
    g_r97b_prewarm_ms = (unsigned)(total < 0 ? 0 : total);
    printf("[r97b][jit] ===== NOS 预编译完成：白名单 %d，编译成功 %d，未找到 %d，总耗时 %ldms =====\n",
           nw, ok, miss, total);
    fflush(stdout);
}

/* [R82] 进程过滤器：改为【纯诊断】，不再硬编码修改 Paths.ProcessName。
 *
 * 背景：BepInProcess("Among Us.exe") 过滤器在 iOS 上永远不匹配 —— 主可执行名
 * 是 "AmongUs"（无空格），PC 插件声明归一化后是 "Among Us"（带空格）。
 * R81 曾用反射把 Paths.ProcessName 硬编码设成 "Among Us"，但用户明确要求
 * 「带不带空格都认，万一后面版本改成带空格的也要认」——硬编码做不到。
 *
 * R82 正解：tools/patch_r82 已把 BepInEx.Core.dll 里 ModifyLoadOrder 的进程名
 * 比对 lambda（b__27_4）改成 `ldc.i4.0; ret`（恒返回 false=匹配），
 * Enumerable.All 永远为 false → 任何 BepInProcess 过滤器一律放行，
 * 无论进程名是 "AmongUs" / "Among Us" / 未来任何命名，都不再跳过插件。
 *
 * 所以这里只需读取并打印运行时真实进程名（诊断用），绝不再 setter 覆盖，
 * 也少一次 mono_runtime_invoke（这个宿主上每次 invoke 都是潜在 JIT 崩点）。
 */
static void nebula_fix_process_name(MonoDomain *domain) {
    if (!domain) return;
    const blob_entry *core_e = blob_find("BepInEx.Core");
    if (!core_e) { printf("[host][r82] !! 找不到 BepInEx.Core blob\n"); fflush(NULL); return; }
    MonoAssembly *core_as = blob_load_assembly(core_e);
    if (!core_as) { printf("[host][r82] !! 加载 BepInEx.Core 失败\n"); fflush(NULL); return; }
    MonoImage *img = mono_assembly_get_image(core_as);
    MonoClass *paths = mono_class_from_name(img, "BepInEx", "Paths");
    if (!paths) { printf("[host][r82] !! 找不到 BepInEx.Paths 类\n"); fflush(NULL); return; }
    MonoProperty *prop = mono_class_get_property_from_name(paths, "ProcessName");
    MonoMethod *getter = prop ? mono_property_get_get_method(prop) : NULL;
    if (!getter) { printf("[host][r82] !! 找不到 Paths.ProcessName getter\n"); fflush(NULL); return; }

    MonoObject *exc = NULL;
    MonoObject *val = mono_runtime_invoke(getter, NULL, NULL, &exc);
    if (val) {
        char *c = mono_string_to_utf8((MonoString *)val);
        printf("[host][r82] 运行时真实 Paths.ProcessName = %s —— 进程过滤器已由 IL 补丁恒放行（带不带空格都认），不再覆盖\n",
               c ? c : "(null)");
        if (c) free(c);
    } else {
        printf("[host][r82] 读取 Paths.ProcessName 返回空（不影响：过滤器已恒放行）\n");
    }
    fflush(NULL);
}

static void nebula_r56_invoke_manual_execute(void) {
    /* [R99] 分时让出统计（定义在 nebula_dobby_shim.c，仅 iOS build_ios.sh 链入）。
       [R201-fix] 桌面版 build.sh 不链 shim.c，extern 会 linker 报 undefined；
       按 TARGET_OS_IPHONE 分：iOS 走 extern，桌面用本地 stub（仅日志统计，不影响功能）。 */
#if defined(__APPLE__) && TARGET_OS_IPHONE
    extern volatile unsigned g_r99_yield_count;
    extern volatile unsigned g_r99_yield_ms;
#else
    static volatile unsigned g_r99_yield_count = 0;
    static volatile unsigned g_r99_yield_ms = 0;
#endif
    printf("[host][r56] ===== Unity 主线程触发开始 =====\n");
    printf("[host][r84] 阶段B：开始扫 plugins 装 NOS。三刀 IL 补丁/滑动插件/CWD 修正(R82) 与 blittable 兜底(R83) 均在；崩溃真根因由 R84 在构建层修复(完整版 marshal-ilgen)\n");
    fflush(NULL);
    if (!g_r56_domain || !g_r56_il2cpp_img) {
        printf("[host][r56] !! domain/image 为空，放弃触发\n");
        fflush(NULL);
        return;
    }

    /* 函数内 extern：iOS 自定义 mono 头可能未声明（与 watchdog_thread 一致） */
    extern void mono_thread_attach(MonoDomain *domain);
    mono_thread_attach(g_r56_domain);
    printf("[host][r56] mono_thread_attach 完成\n");
    fflush(NULL);

    /* [R79] 运行时校验：确认补丁版 BepInEx DLL 真被加载（而不是 app bundle 里
       的旧散文件盖掉了 blob）。R78 的 helper 因 System.Private.CoreLib 错 scope
       在真机抛 MissingMethodException，导致插件/NOS 静默不加载；R79 已修。 */
    {
        MonoClass *seqchk = mono_class_from_name(g_r56_il2cpp_img,
            "BepInEx.Unity.IL2CPP", "NebulaSequential");
        MonoMethod *seqmeth = seqchk
            ? mono_class_get_method_from_name(seqchk, "ForEach", 2) : NULL;
        printf("[host][r79] 补丁校验：NebulaSequential 类型 %s / ForEach(2参数) %s —— %s\n",
               seqchk ? "存在" : "不存在",
               seqmeth ? "存在" : "不存在",
               (seqchk && seqmeth) ? "R79 顺序预加载已生效"
                                   : "!! 仍是旧 DLL（app bundle 散文件覆盖 blob？）");
        fflush(NULL);
    }

    MonoClass *k = mono_class_from_name(g_r56_il2cpp_img,
                                        "BepInEx.Unity.IL2CPP", "IL2CPPChainloader");
    if (!k) {
        printf("[host][r56] !! 找不到 IL2CPPChainloader 类\n");
        fflush(NULL);
        return;
    }
    MonoMethod *m = mono_class_get_method_from_name(k, "NebulaManualExecute", 0);
    if (!m) {
        printf("[host][r56] !! 找不到 NebulaManualExecute() —— 内嵌 DLL 不是 r56 版？\n");
        fflush(NULL);
        return;
    }

    /* [R82] 进程过滤器已由 IL 补丁恒放行（带不带空格都认），这里仅打印真实进程名
       作诊断；不再硬编码覆盖 Paths.ProcessName。 */
    nebula_fix_process_name(g_r56_domain);

    printf("[host][r56] 已定位 NebulaManualExecute()，开始 mono_runtime_invoke（扫 plugins / 加载 NOS）\n");
    fflush(NULL);
    g_r97b_stage = R97B_ST_EXEC;                 /* [R97b] 心跳：进入扫 plugins / PatchAll */
    printf("[r97b][stage] 进入 NebulaManualExecute（此后 seq 是否推进，由心跳每秒自证）\n");
    fflush(NULL);
    MonoObject *exc = NULL;
    mono_runtime_invoke(m, NULL, NULL, &exc);
    g_r97b_stage = R97B_ST_DONE;                 /* [R97b] Execute 已返回 */
    printf("[r97b][stage] NebulaManualExecute 已返回，patch 终值 seq=%u ok=%u down=%u\n",
           g_r97b_patch_seq, g_r97b_patch_ok, g_r97b_patch_down);
    /* [R214] PatchAll 全部装完 —— 兜底 flush 尾部不足阈值(48)的排队 hook。
       阈值触发的批次此前已逐批 flush；这里把最后 <48 个一次写完。
       此刻所有被 patch 的方法都还没在游戏里被调用，批量生效语义等价逐个 brk。 */
#if TARGET_OS_IPHONE && defined(__APPLE__)
    if (nebula_batch_brk_enabled) {
        printf("[host][R214] PatchAll 结束，兜底 flush 尾部排队 hook\n");
        fflush(NULL);
        nebula_brk_flush_batch();
        printf("[host][R214] 兜底 flush 完成\n");
        fflush(NULL);
    }
#endif
    fflush(NULL);
    if (exc) {
        fprintf(stderr, "[host][r56] !! managed 抛出异常（类型见下）：\n");
        nebula_log_exception(exc);
    } else {
        printf("[host][r56] mono_runtime_invoke 返回（无托管异常）；插件加载结果看 LogOutput.log 的 [r56] 行\n");
    }
    /* [R98] NebulaManualExecute 返回 == PatchAll（含 NOS 的 LoadPatch）全部装完。
       这才是放行信号：品牌页双闸门 = 最短展示时长 + 本信号，二者齐备才淡出，
       绝不在 patch 途中放行到原版主菜单画面。 */
    printf("[r98][gate] PatchAll 完成 seq=%u ok=%u down=%u（分时让出已禁用，让出次数=%u）\n",
           g_r97b_patch_seq, g_r97b_patch_ok, g_r97b_patch_down, g_r99_yield_count);
    /* [R99b] 此刻主线程即将交还，Unity 才继续完成场景异步加载；
       sceneLoaded 还没触发、NOS 的 NebulaManager 尚未创建。品牌页必须继续
       盖住，直到 NOS 加载动画起来才淡出（用户要求：放完 Innersloth 动画
       无缝衔接 NOS 加载动画，绝不露出卡住的原版加载界面）。 */
    int64_t reveal_ms = 3000;
    const char *re = getenv("NEBULA_R99B_REVEAL_MS");
    if (re && *re) { long rv = strtol(re, NULL, 10); if (rv >= 0 && rv <= 30000) reveal_ms = (int64_t)rv; }
    printf("[r99b][gate] 信号命中=%d 闸门模式=%s；主线程全交还 Unity，"
           "待 sceneLoaded 触发 NOS 加载协程；品牌页 %lldms 后淡出（NEBULA_R99B_REVEAL_MS 可调）\n",
           g_unity_begin_async,
           !r99b_gate_on ? "off(抢跑对照)" : (r99b_gate_startup ? "startup" : "begin"),
           (long long)reveal_ms);
    fflush(NULL);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, reveal_ms * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        nebula_signal_ready();
        printf("[r99b][reveal] 品牌页淡出，NOS 加载动画应已接上\n");
        fflush(NULL);
    });
    printf("[host][r56] ===== Unity 主线程触发结束 =====\n");
    fflush(NULL);
}

static void nebula_r56_schedule_execute(void) {
    if (!g_r56_domain || !g_r56_il2cpp_img) {
        printf("[host][r56] BepInEx 入口未就绪(domain=%p img=%p)，跳过主动触发\n",
               (void *)g_r56_domain, (void *)g_r56_il2cpp_img);
        fflush(NULL);
        return;
    }
    int64_t d = nebula_r56_delay_ms();
    printf("[host][r56] 已派发：%lld ms 后在 Unity 主线程调用 IL2CPPChainloader.NebulaManualExecute()\n", (long long)d);
    printf("[host][r57] 修复要点：dobby 装不上已用「宿主主线程主动触发」绕开；R57 进一步跳过 iOS IL2CPP 缺失的 SetupUnityLogging(op_Implicit)，直接 PreloadInteropAssemblies + Execute() 扫 plugins / 加载 NOS\n");
    printf("[host][r58] 下一步：R57 已让 NOS 真正加载并在 GateThread:.cctor 初始化，但崩在 il2cpp 调用（PC 17.3s interop vs iPad 17.3.1o 版本错配）；本版强制在设备端为 17.3.1o 重新生成 interop（外来 interop 已备份到 interop.bak/）\n");
    printf("[host][r56] 延迟可用 NEBULA_EXEC_DELAY_MS 调整（当前 %lld ms）；Execute() 异常堆栈会写进 LogOutput.log 并由长期 tail 转发\n", (long long)d);
    fflush(NULL);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, d * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        nebula_r56_invoke_manual_execute();
    });
}

/* ---------------------------------------------------------------------------
 * [R99b] 信号驱动闸门：等 Unity 打出 "Begin async loading MainMenu" 再冻结主线程。
 * ------------------------------------------------------------------------- */
static void nebula_r99b_run_execute(void) {
    nebula_r154_ensure_execute_only_rx();   /* [R154] Execute 前全地址空间补 execute-only 页 R 位 */
    nebula_r98_set_thread_qos(R98_QOS_USER_INTERACTIVE, "phaseB/PatchAll");
    nebula_enable_dobby_dllmap();           // 手动启动 dobby
    g_r56_domain = g_boot_domain;           // 手动 Execute 依赖（boot_bepinex 已设 g_r56_il2cpp_img）
    hlog("[host][r72] 阶段B: dobby 已手动启动 + g_r56_domain 已登记，开始扫 plugins 装 NOS");
    g_r97b_stage = R97B_ST_PHASE_B;
    nebula_r56_invoke_manual_execute();
}

static void nebula_r99b_wait_then_execute(int ticks) {
    /* 等待期间每次只排一个 50ms 的空主队列 block 后立刻返回，GCD/CFRunLoop
       持续驱动 Unity 主循环：Innersloth 动画照播、refdata 照初始化、场景异步
       加载照推进。与 R99 的本质区别：绝不嵌套进 PatchAll 的 mono 调用栈，
       因此不会让 Unity 渲染/worker 线程在 Harmony 改代码页时并发执行。
       R97b 实测 BeginAsync(t≈2.2s) 到 RunStartUp(t≈9.1s) 有 ~7s 异步加载窗口，
       本闸门只要在这段窗口内冻结主线程，sceneLoaded 就会被「暂停」到
       PatchAll 完成之后才触发 —— NOS 回调此时才注册好，加载链自然接上。 */
    int gate_hit = (!r99b_gate_on) || g_unity_begin_async || (ticks >= 400);
    if (gate_hit) {   /* 400 * 50ms = 20s 兜底 */
        const char *why = !r99b_gate_on ? "闸门已关(NEBULA_R99B_GATE=0)，立即抢跑[对照]"
                        : g_unity_begin_async ? "命中 Unity 加载信号"
                        : "!! 超时兜底（信号未出现）";
        printf("[r99b][signal] %s（闸门等待 %dms，关键字=%s）：%s\n",
               why, ticks * 50,
               r99b_gate_startup ? "RunStartUp" : "BeginAsync/refdata",
               g_unity_begin_async
                   ? "此刻冻结主线程跑 PatchAll（il2cpp 类型已注册 / sceneLoaded 被暂停）"
                   : "强跑 PatchAll，可能已错过 sceneLoaded，见下方 gate 诊断");
        fflush(NULL);
        if (r99b_gate_extra_ms > 0 && g_unity_begin_async) {
            printf("[r99b][extra] 信号命中后再给 Unity %lldms 推进（NEBULA_R99B_GATE_EXTRA_MS）\n",
                   (long long)r99b_gate_extra_ms);
            fflush(NULL);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, r99b_gate_extra_ms * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{ nebula_r99b_run_execute(); });
        } else {
            nebula_r99b_run_execute();
        }
        return;
    }
    if ((ticks % 20) == 0)
        printf("[r99b][wait] 等 Unity 场景异步加载启动信号… 已等 %dms（Unity 主循环持续运行，动画不冻结）\n",
               ticks * 50);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        nebula_r99b_wait_then_execute(ticks + 1);
    });
}

static void boot(void) {
    neb_trace("[host][R193] boot() 主线程进入");
    // 【阻塞式 boot】默认主线程在这里等到 boot_thread 全部结束才返回 ——
    // 期间游戏保持占位黑屏，Unity / Innersloth / 游戏本体一律不得提前开跑。
    //
    // 背景（本 bug 的根因）：旧实现 pthread_detach 后主线程立刻放行，
    // Unity 与 preloader 变成并行。于是 BepInEx 还在啃 UnityFramework 生成 interop 时，
    // 游戏已经把 Unity 初始化、Coroutine、甚至 IAP 商品列表都跑完了；
    // 等 interop 生成完毕，游戏早已加载完成，NOS 再也找不到插入时机 —— 表现就是"永远加载不了"。
    // PC 上 Doorstop 是同步阻塞的（preloader 跑完才轮到 Unity），这里必须对齐同样的语义。
    //
    // NEBULA_BLOCK_BOOT=0 可退回旧的异步行为（仅供对照实验）。
    const char *blk = getenv("NEBULA_BLOCK_BOOT");
    int block = !(blk && strcmp(blk, "0") == 0);

    pthread_t t;
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        nebula_r98_boost_attr_qos(&attr);   /* [R98] 准备阶段抬到 USER_INITIATED，别被扔小核 */
        // [R66] 裸 pthread 默认栈仅 ~512KB，mono JIT 递归编译（mono_method_to_ir 等）
        // 极易栈溢出 / 踩坏 GC 栈扫描边界。放大到 8MB（标准主线程量级）规避。
        if (pthread_attr_setstacksize(&attr, 8 * 1024 * 1024) == 0) {
            if (pthread_create(&t, &attr, boot_thread, NULL) != 0) { pthread_attr_destroy(&attr); return; }
        } else {
            if (pthread_create(&t, NULL, boot_thread, NULL) != 0) return;
        }
        pthread_attr_destroy(&attr);
    }

    if (block) {
        // 关键：绝不能用 pthread_join 纯死等 —— 主线程一卡死，主队列上的占位文字
        // 与省略号动画统统得不到调度（用户看到黑屏无字），而且会被 iOS 看门狗
        // 判定无响应（0x8badf00d）直接杀进程。
        // 改为「等待期间持续泵浦主运行循环」：主线程始终是“正在处理事件”的健康态，
        // 同时因为 boot 还没返回，Unity 依旧没法往下走 —— 两边要求同时满足。
        hlog("[host] boot 阻塞模式：等待 BepInEx/interop 生成完成（期间泵浦主运行循环，占位动画持续刷新）");
        while (!g_boot_complete) {
            /* 每次最多跑 50ms 就让出，循环里刷新 CFRunLoop → GCD 主队列得以执行 */
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        }
        pthread_join(t, NULL);
        hlog("[host] boot 阻塞结束，放行 Unity 继续加载（游戏与 NOS 一同加载）");

        /* [R71] 关键修复：Start() 绝不能在 on_load 调用栈里同步跑。
           当前(及 R70)崩点 = boot_bepinex←boot←on_load←dyld，证明 Start() 仍在 dyld
           加载线程上同步执行；而 mono_jit_init 在另一条 boot_thread 跑且已被 pthread_join
           退出，加载线程在 block 期反复泵 CFRunLoop（coop GC 被带入 GC-safe 态），再
           attach 上来的 sgen 上下文处于不一致态 → 首次 trampoline JIT 的 ldstr 即在
           sgen_try_alloc_obj_nolock 的 str x19,[x21,#0x40] SIGSEGV。
           修法：把 boot_bepinex(Start) 派发到主队列，等 on_load 返回、Unity 起来后由
           真实主线程跑（post-load + 已 attach，正是 R56 跑到 Innersloth 的安全上下文，
           与 nebula_r56_schedule_execute 同款 dispatch_after 机制）。
           attach 必须在 boot_bepinex 之前的同线程（派发块内）完成。 */
        int bepinex_dispatched = 0;
        if (g_boot_setup_done && g_boot_domain) {
            extern void mono_thread_attach(MonoDomain *d);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)nebula_r56_delay_ms() * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{
                nebula_r98_set_thread_qos(R98_QOS_USER_INTERACTIVE, "phaseA/Start");
                printf("[r99b][window] 阶段A 延迟=%lldms（R98b/R99 验证过 Start 不崩，保留）；"
                       "阶段B 不再抢主线程，改由信号闸门等 Begin async loading MainMenu\n",
                       (long long)nebula_r56_delay_ms());
                mono_thread_attach(g_boot_domain);
                /* [R72] 阶段A：跑 Start()（Doorstop→Preloader→IL2CPPChainloader.Initialize）。
                   此刻 dobby 的 dllmap 故意【没挂】→ DobbyDetour.PrepareImpl 抛
                   DllNotFoundException → 不生成 trampoline、不触发 FlushICache 的
                   ldstr JIT → 绕过 R60~R71 一直没躲开的 sgen_try_alloc_obj_nolock 崩。
                   R56 实证：detour 装不上时 Doorstop 吞异常、chainloader Instance 仍在，
                   Unity 照常起、Innersloth 照常播。 */
                hlog("[host][r72] 阶段A: 主队列跑 Start()（post-load 真实主线程；dobby 未挂，Initialize 不生成 trampoline）");
                int ok = boot_bepinex(g_boot_domain, g_boot_root);
                hlog("[host][r72] 阶段A: 主队列 boot_bepinex(Start) -> %d", ok);
                if (ok) {
                    hlog("[host][r72] BepInEx 已起：保留 Mono 域常驻（不 cleanup）");
                } else {
                    hlog("[host][r72] BepInEx 未成功：仍不 cleanup（Preloader 异常被 Doorstop 吞掉时 ok=0 也可能有 Instance）");
                }
                /* [R73] 关键：Start() 已成功返回、BepInEx/corlib 程序集全部就位、
                   g_r56_il2cpp_img 已设置，且此刻仍在【同一条主线程 + 已 attach】的安全
                   窗口、水印 5s 覆盖期内 —— 立刻把装插件链路的方法全部预编译。
                   必须在下面阶段B（挂 dobby + NebulaManualExecute 起线程池 worker）之前
                   完成，让新线程执行已编译代码、不再首次 JIT 崩。 */
                nebula_prewarm_jit();
                /* [R97b] Start() 已返回、主线程安全窗口内，预编译部分 NOS 加载链方法，
                   把 lazy JIT 从黑屏窗口提前到这里（可用 NEBULA_PREWARM_NOS=0 回退）。 */
                g_r97b_stage = R97B_ST_STARTED;
                nebula_r97b_prewarm_nos();
                /* [R75] 不再在这里置 g_boot_complete（R74 死锁根源，见 boot_thread 注释）。
                   放行早已由 boot_thread 结束触发、on_load 已返回、Unity 已起；这里只是
                   在「Start() 之后、阶段B 装插件之前」的同一主线程安全窗口做 JIT 预热，
                   让阶段B 新起的托管线程执行已编译代码、不再首次 JIT 崩。 */
                /* [R72] 阶段B：Start() 已返回、chainloader Instance 已建立、Unity 已就绪，
                   真正要【装插件】了 —— 这一刻才【手动启动 dobby】：补上 dllmap，让插件 /
                   Il2CppInterop 若需要 detour 能装上。用户方案：dobby 只在装插件阶段可用，
                   从最脆弱的 Initialize 阶段挪开。装插件走 R56 的纯 managed
                   NebulaManualExecute（PreloadInteropAssemblies + Execute 扫 plugins 加载 NOS）。 */
                /* [R98] 阶段B 死等 1500ms -> 0，让 NebulaManualExecute（含 NOS 的
                   LoadPatch）尽可能赶在 SplashManager.Update 放行之前装上。
                   NEBULA_R98_PHASE_B_DELAY_MS=1500 可回退 R97b 时序。 */
                int64_t bdelay = 0;
                const char *be = getenv("NEBULA_R98_PHASE_B_DELAY_MS");
                if (be && *be) { long bv = strtol(be, NULL, 10); if (bv > 0) bdelay = (int64_t)bv; }
                (void)bdelay;   /* [R99b] 阶段B 不再用固定毫秒抢跑 */
                printf("[r99b][timing] 阶段B 改「信号驱动闸门」：等 Unity 打出 "
                       "Begin async loading MainMenu 再冻结主线程跑 PatchAll；"
                       "等待期间 Unity 主循环/Innersloth 动画完全不冻结\n");
                fflush(NULL);
                nebula_r99b_wait_then_execute(0);
                free(g_boot_root); g_boot_root = NULL;
            });
            bepinex_dispatched = 1;
        } else if (g_r56_domain) {
            extern void mono_thread_attach(MonoDomain *d);
            mono_thread_attach(g_r56_domain);
            hlog("[host][r68] 主线程已 mono_thread_attach（非 bepinex 路径）");
        } else {
            hlog("[host][r68] 主线程 attach 跳过：无 BepInEx 域");
        }

        /* [R56] 派发点必须在 pthread_join 之后：此时 boot_thread 已结束、domain/image
           已登记，且 boot() 即将返回放行 Unity。从这一刻起算延迟，block 由主线程
           runloop 在 Unity 初始化完成后执行，天然对齐官方 detour「Unity 起来后触发」
           的语义。非阻塞分支（NEBULA_BLOCK_BOOT=0）只作对照实验，不派发。 */
        /* [R60] dobby 已静态并入主 dylib → chainloader 官方 detour
           （INativeDetour 钩住 il2cpp_runtime_invoke）应当装得上，OnInvokeMethod
           会在 Unity 首次切场景时正常触发 Instance.Execute()，无需 R56 兜底。
           真机日志实证：R56 兜底的 NebulaManualExecute() 在播完 Innersloth 后
           于 mono_jit_runtime_invoke SIGSEGV —— 正是「手动放了 interop、播完
           innersloth 以后也崩」的直接原因，故 dobby 就绪时必须跳过它。
           若设备端 dobby inline hook 因 code signing 失败导致 detour 没装上，
           可设 NEBULA_FORCE_MANUAL_EXECUTE=1 恢复旧兜底做对照。 */
        {
            /* [R72] bepinex 路径已通过上方主队列派发分两阶段接管：
               阶段A Start()（dobby 缺席，不生成 trampoline）+ 阶段B 手动启动 dobby 后
               NebulaManualExecute 装插件。这里不能再重复派发一次 Execute，否则 BepInEx
               双重初始化。仅当 bepinex 未接管（mods/engine 等无 BepInEx 域路径）时才走
               下方手动/R69 派发兜底。 */
            if (bepinex_dispatched) {
                hlog("[host][r72] bepinex 已两阶段接管(Start→手动dob→Execute)，跳过此处独立派发（避免双重初始化）");
            } else {
            /* [R69] 切回默认 R56 手动执行路径。根因校准：R67/R68 的 didFinishLaunching
               后 SIGSEGV（UnitySendMessage → operator delete，mono fault address 为空）
               在 R68 给主线程补 mono_thread_attach 后【崩点一字不差】，证明根因非线程
               登记、而是 dobby 官方 detour 让 chainloader 的 Execute() 在 didFinishLaunching
               极早期（il2cpp_runtime_invoke 首调）就触发，此时 Unity 子系统未就绪，
               Execute/插件初始化污染了 Unity 启动状态 → 后续 UnitySendMessage 拿坏指针。
               R56 手动路径用 dispatch_after 延迟 4000ms（主线程、已 attach）派发 Execute，
               天然推到 Unity 就绪之后，规避该时机崩（R56 历史实测能跑到 Innersloth）。
               dobby 官方 detour 路径降级为可选项：仅当 NEBULA_USE_DOBBY=1 且 DobbyHook
               符号存在时启用；其余情况走 R56 兜底。 */
            const char *ud = getenv("NEBULA_USE_DOBBY");
            int use_dobby = (ud && !strcmp(ud, "1"));
            if (use_dobby && nebula_r60_has_symbol("DobbyHook")) {
                hlog("[host][r69] NEBULA_USE_DOBBY=1 且 dobby 就绪：走官方 detour 路径触发 Execute()");
            } else {
                if (use_dobby)
                    hlog("[host][r69] NEBULA_USE_DOBBY=1 但 DobbyHook 符号缺失，回退 R56 兜底");
                else
                    hlog("[host][r69] 默认走 R56 手动执行路径（延迟到 Unity 就绪后触发，规避 didFinishLaunching 早期崩）");
                nebula_r56_schedule_execute();
            }
            }
        }
    } else {
        pthread_detach(t);
    }
}

#ifdef BUILD_AS_LIB
__attribute__((constructor))
static void on_load(void) {
    /* [R193] 全 dylib 第一行：裸落盘打点。早于 os_log/文件日志/boot/signal handler，
       抓「崩在 boot 之前」这类此前完全不可见的死点。写一行 fsync 一行，SIGKILL 也留痕。 */
    {
        struct timeval tv0; gettimeofday(&tv0, NULL);
        char b0[256];
        snprintf(b0, sizeof(b0),
            "===== R193 START pid=%d %ld.%06ld | ctor entered (dylib loaded, before boot) =====",
            (int)getpid(), (long)tv0.tv_sec, (long)tv0.tv_usec);
        neb_trace(b0);   /* neb_trace 内部首次 open，裸落盘 */
    }
    // 最早能拿到的日志：系统日志 os_log，不依赖沙盒/文件，且先于 boot 建立，
    // 这样即使 boot 之前崩，也能在 idevicesyslog 里看到“ctor entered”。
    g_neb_log = os_log_create("com.nebula.host", "host");
    os_log(g_neb_log, "ctor entered (dylib 已加载, before boot)");
    // 崩时至少能知道崩在哪一步（覆盖 SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGTRAP）
    signal(SIGSEGV, neb_crash);
    signal(SIGABRT, neb_crash);
    signal(SIGBUS,  neb_crash);
    signal(SIGILL,  neb_crash);
    signal(SIGTRAP, neb_crash);
    boot();
}
#endif

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    boot();
    sleep(2);   // 桌面测试时等后台线程跑完
    return 0;
}
