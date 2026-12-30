# BepInEx 6 → iOS 全量源码级移植清单

[English](PORTING.en.md) · [한국어](PORTING.ko.md)

范围：**整条加载链**，不是单个 BepInEx。所有托管组件以源码纳入本仓库并 `ProjectReference` 联编，零链上 NuGet 二进制引用；iOS 差异全部在源码层实现，不用环境变量喂变量，无适配/兼容层。

## 组件与版本

| 组件 | 上游版本 | 位置 | 联编方式 |
|---|---|---|---|
| BepInEx 6 | 6.0.0 | `upstream/BepInEx` | 源码 |
| HarmonyX (0Harmony) | v2.10.2 | `chain/HarmonyX` | 源码 |
| MonoMod.Utils / RuntimeDetour / Common | v22.07.31.01 | `chain/MonoMod` | 源码 |
| Il2CppInterop (Common/Runtime/Generator/HarmonySupport) | v1.6.0 | `chain/Il2CppInterop` | 源码 |
| Dobby | b0176de | `chain/Dobby` + `ios-host/dobby` | iOS 源码重编 |
| MonoVM 宿主 | .NET 8 Mono ios-arm64 | `ios-host` | arm64 dylib |

## 源码级 iOS 改动

### 1. BepInEx (`upstream/BepInEx`)
- `BepInEx.Core/IOS/IOSPlatform.cs`（新增）：`_NSGetExecutablePath` / `NSHomeDirectory`、`.app` bundle 与 UnityFramework 定位、可写 `Documents/BepInEx` 根。
- `BepInEx.Core/Paths.cs`：iOS 根映射（`GameRootPath`/`BepInExRootPath`/`GameDataPath`/`ManagedPath`/`PluginPath`/`ConfigPath`/`CachePath`），从 libSystem 取路径，不用 `HOME` 变量。
- `BepInEx.Preloader.Core/PlatformUtils.cs`：嵌入式 Mono 在 iOS 上报 MacOSX，改为从 iOS 专属文件系统标记判定 `Platform.iOS | Bits64 | ARM`，并避开 macOS 专用 `sysctl` 分支。
- `BepInEx.Preloader.Core/EnvVars.cs`：`SetIOS` 原生填充 Doorstop 字段，`LoadVars` 在 iOS 不覆写。
- `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/IOSDoorstop.cs`、`IOSNative.cs`（新增）：iOS 入口、UnityFramework `dlopen` + `il2cpp_init` 校验、路径创建。
- `DoorstopEntrypoint.cs`：iOS 跳过 `Global\` Mutex、MessageBox、NotifySend，异常日志落 `Documents/BepInEx`。
- `UnityPreloadRunner.cs`：Cecil 平台程序集目录从 `Paths.ManagedPath` 派生。
- `Preloader.cs`、`IL2CPPChainloader.cs`、`Il2CppInteropManager.cs`：`GameAssembly` → UnityFramework；metadata 路径 `{GameDataPath}/Managed/Metadata/global-metadata.dat`；禁用运行时下载 base libraries 与 xref 扫描。
- 全部 `PackageReference` (HarmonyX / MonoMod) 改为 in-tree `ProjectReference`。

### 2. MonoMod / HarmonyX (`chain/MonoMod`, `chain/HarmonyX`)
- `MonoMod.Common/RuntimeDetour/Platforms/Native/DetourNativeIOSPlatform.cs`（新增）：实现 `IDetourNativePlatform`，AArch64 跳板写入走宿主 `BepInEx6IOS_*` 原生页翻转（`vm_read` + 签名页转匿名页 + 严格 W^X），`FlushICache` 走 `sys_icache_invalidate`，`MemAlloc` 走 `MAP_JIT`，彻底绕开 iOS 上失效的 `mprotect`/libc/Mono 平台后端和 ARM shellcode 刷缓存。
- `MonoMod.Common/RuntimeDetour/DetourHelper.cs`：`DetourHelper.Native` 在 iOS 上选择 `DetourNativeIOSPlatform`。
- HarmonyX 的 `NativeDetourMethodPatcher` 随 `NativeDetour` 自动走 iOS 后端，源码无兼容层补丁。
- HarmonyX `MonoMod.RuntimeDetour` 包引用改为 in-tree `ProjectReference`。

### 3. Il2CppInterop (`chain/Il2CppInterop`)
- `Il2CppInterop.Runtime/IOS/IOSUnityFramework.cs`（新增）：`[ModuleInitializer]` 注册 `NativeLibrary.SetDllImportResolver`，把 `IL2CPP.cs` 中 300+ 个 `[DllImport("GameAssembly")]` 在源码层映射到 UnityFramework；同时实现 dyld `__TEXT` 段解析以取得真实基址/大小。
- `Il2CppInterop.Runtime/IOS/Il2CppImageInfo.cs`（新增）：替换 `ProcessModule` 抽象；`InjectorHelpers.cs` / `MemoryUtils.cs` 不再依赖 `Process.GetCurrentProcess().Modules`（.NET 8 Mono iOS 不支持）和硬编码 `GameAssembly.dll` 模块名。
- `Il2CppInterop.Common/XrefScans/XrefScannerLowLevel.cs`：iOS ARM64 上禁用 x86-only Iced 解码/execute-only 页裸读；`InjectorHelpers.FindClassInit` 走 `il2cpp_*` 原生导出替代路径。
- `Il2CppInterop.HarmonySupport`：包引用改为 in-tree `HarmonyX`。

### 4. Dobby (`ios-host/dobby`, `chain/Dobby`)
- 已剥离全部 brk 路径（iOS 26 以下调试 JIT 不需要）：
  - `InstructionRelocationARM64.cc.patched`：重定位读源改 `vm_read`
  - `InterceptRouting.cpp.patched`：原序言保存改 `vm_read`
  - `code-patch-tool-darwin.cc.patched`：`vm_read` 读源页 + 签名页转匿名页 + 微秒级线程冻结 + 自写分流（无 brk）
- `rebuild_dobby_ios.sh` 从 `chain/Dobby` 同源 commit `b0176de` 重编三个 `.o` 并替换进 `libdobby.a`。
- `dobby_shim.c`：仅做 `DobbyPrepare/Commit/Destroy` 两阶段 API 桥接，不改权限。

### 5. 原生宿主 (`ios-host`)
- `host.c`：通用 iOS MonoVM 宿主，剥离游戏专属逻辑（内嵌 blob、游戏时序闸门、两阶段 Start、cctor DEFER、插件强推），完整保留通用 iOS MonoVM 运行期（见第 8 节）。
- `code_page.c`（新增）：供 MonoMod / Il2CppInterop / Dobby 共用的代码页原语（`BepInEx6IOS_ReadCode/WriteCode/MakeWritable/MakeExecutable/WriteTrampoline/AllocTrampoline/FlushICache`），与 Dobby 补丁同源策略。
- `build-ios.sh`：全链 DLL 打包入 `BepInEx/core`，编译宿主与 code_page，交叉编译 arm64 iPhoneOS dylib，校验关键导出符号。

### 6. 自编译 MonoVM (`ios-host/mono/build_mono_ios.sh`)
- 官方 `Microsoft.NETCore.App.Runtime.Mono.ios-arm64` 的 `libmonosgen-2.0.a` **不能在 iOS 启动**：`mono_arch_init` 调用 `mini_get_breakpoint_trampoline()`，而 `MONO_ARCH_HAVE_SDB_TRAMPOLINES` 未定义，直接 `g_assert_not_reached()`；且缺少 iOS W^X 写窗口翻转与 dllmap 支持。
- 从 `dotnet/runtime v8.0.32` 源码编译并纳入通用 iOS 补丁：
  - `mini-arm64.c` 跳过 sdb breakpoint trampoline
  - `config.h.in` 中和 `DISABLE_JIT` / `DISABLE_DLLMAP` / `HAVE_PTHREAD_JIT_WRITE_PROTECT_NP`
  - `mono-codeman.c` + `mono-mmap.c` 活跃写窗口翻转（每页 `mprotect` W^X，不用 iOS 不导出的 `pthread_jit_write_protect_np`）
  - `libpthread.tbd` pjwp 符号桩、内存屏障退化、元数据列宽损坏兜底
- CI 单独 job 编译并缓存产物（`actions/cache` key 含脚本 hash）。

### 7. AAPCS64 native→managed 桥接 (`ios-host/aapcs64_stub.S`, `Il2CppDetourMethodPatcher`)
- AAPCS64 用隐藏寄存器 `x8` 传 >16 字节返回缓冲区（不是 x64 SysV 的 `arg0`），HFA 通过 `v0-v3` 返回；托管 IL 签名无法表达 `x8`。
- `aapcs64_stub.S`：通用汇编桥保存/恢复 x0-x7、q0-q7、x8、x30、x19/x20，捕获 x8 到 TLS 并发布给托管 trampoline，按 `ret_class` 归一化 x8 / x0-x1 / v0-v3 返回。
- `code_page.c`：`BepInEx6IOS_CreateAapcs64Stub` 在 MAP_JIT 页生成每实例 stub（movz/movk x17=config、x16=bridge、br x16）。
- `Il2CppDetourMethodPatcher`：iOS ARM64 分支通过 `il2cpp_class_get_fields` 递归检测 HFA，生成 void 返回 trampoline 并用 `cpblk` 写 TLS sret，支持大结构体/小结构体/HFA/基本类型全部返回类别；异常时通过 `succeeded` 标志跳过写回。

### 8. 宿主运行期与崩溃取证 (`ios-host/host.c`)
- `NSHomeDirectory()` 替代 `getenv("HOME")` 与托管 `IOSPlatform.cs` 同源；`mono_thread_attach` 后的真实主线程才调用 `IOSDoorstop.Start()`，不在 dyld constructor 栈上初始化 Mono。
- `mono_jit_init` 前设置 `MONO_DEBUG=explicit-null-checks`、`MONO_GC_PARAMS=major=marksweep`。
- **裸落盘阶段打点**（constructor 第一行 `open/write/fsync`），SIGKILL 前也留最后一步；文件日志 `.prev` 轮转防重启冲掉崩溃现场；`stderr/stdout` 管道捕获 mono 断言遗言。
- **`PT_TRACE_ME`** 清 `CS_HARD`/`CS_KILL` 并置 `CS_DEBUGGED`（`CS_DEBUGGED` 只管不杀进程，签名页映射仍被 `CS_HARD` 拒绝），配套 `PT_SIGEXC` + `EXC_SOFTWARE` 异常端口防 traced 进程收信号挂死。
- **mach 异常端口**（task 级 + 每 0.5s 全线程补装 thread 级，防 debugserver 覆盖 task 端口），`EXC_BAD_ACCESS` 先于 BSD signal 打印 fault 地址/PC/寄存器/PC_CTX，回复 `KERN_FAILURE` 转发给 mono。
- **链式接管 SIGSEGV/SIGBUS/SIGABRT/SIGILL**：递归哨兵防 double-fault、同页节流、fault 页 prot/max/share 与 PC/LR 页取证；私有匿名 JIT 页的取指 fault 先等待 Mono 活跃写窗口关闭，必要时原地翻回 R-X + 刷 icache 自愈，其余转发 mono 原 handler。
- **R261/R265 全量自愈链**（真机验证实现，按本仓库命名/路径落地）：
  - R261 W^X 取指 fault：spin 8192（约 819ms）等 Mono 活跃写窗口关闭，窗口仍开绝不抢翻；仅窗口关且页无 X 才 `vm_protect` 翻 R-X + `sys_icache_invalidate`，单页上限 4096。
  - R262/R264/R265 坏跳转重定向：`x16/x17 == PC` 且「PC 与 pc-4 全 0」或「PC 页 max 永久无 X」时，验 LR 页 R-X 且归属 UnityFramework/BepInEx6IOS，**无条件 CPU 直读 `*(volatile uint32_t*)(lr-4)`**（`vm_read_overwrite` 在链式 fault handler 中读 shared `__TEXT` 会返回成功却填 0），同时解 `bl imm26` / `blr Xn`，把 PC 修正到真实可执行目标、LR 不动，让 AOT 函数真执行并正常返回。当前上限 256 次防循环，下一步同步到 4096。合法 W^X 窗口（max 含 X 且 PC 为合法 JIT 指令）绝不被误抢。
- **JIT 冒烟** E/F/G/A/B/C/D 六路线（内核 `vm_region_64` 真实保护位校验，识别 mprotect 假成功）；调试 JIT 等待 60s（可 `BEPINEX6_JIT_WAIT_MS` 覆盖）；8MB boot 线程栈 + 主线程 `CFRunLoopRunInMode` 泵浦，对齐 PC Doorstop 同步阻塞语义且避免看门狗。
- Unity 版本差异：`IOSNative.FindGlobalMetadata()` 多布局搜索 `global-metadata.dat`（不再由固定配置路径硬编码）。

## 待真机验证
1. `aapcs64_stub.S` 在目标 iOS + arm64e 下的 PAC / `blr` 行为，以及各 Unity 版本 HFA 返回类型覆盖。
2. 自编译 MonoVM 的活跃写窗口与宿主六路线 JIT 冒烟在具体 iOS 版本 + 调试器组合下的配合，必要时扩展页级 SIGBUS 自愈阈值。
3. 各 Unity 版本 `UnityFramework` 加载时机、`il2cpp_init` 导出名与 metadata 实际位置。
4. 真机完整加载 PC 模组（Harmony patch / Il2CppInterop 调用）回归验证。
5. 同步上限 4096 与 `NativeClassPtr == 0` 回退补丁，并做真机复测。
