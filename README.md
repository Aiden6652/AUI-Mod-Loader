# iceInEx

> **Ice star `iceinex` 分支**：本分支把 Ice star 的加载链替换为 iceInEx 全链（BepInEx 6 源码级 iOS 原生移植）。`main` 分支保持原加载链不动。

> **BepInEx 6 完整加载链的 iOS (arm64) 全量源码级原生移植**
> 面向调试 JIT（StikDebug / debugserver 附加，`CS_DEBUGGED`），PC 模组（含 Il2CppInterop）零改动。
> 当前自愈链为 R261/R265 版本；CI 打包与真机验收进行中，尚无发布候选。

[English](README.en.md) · [한국어](README.ko.md)

## 定位

iceInEx 是按官方 BepInEx 6 仓库魔改出的 iOS 原生加载链，不是拿 Windows-only 源码拼适配层。整条链（BepInEx、HarmonyX、MonoMod.RuntimeDetour/Utils、Il2CppInterop、Dobby、Chainloader、自编译 MonoVM 宿主）全部以源码纳入本仓库并 `ProjectReference` 联编，零链上 NuGet 二进制依赖。iOS 路径映射、UnityFramework 加载、metadata 定位、代码页翻转、ARM64 detour 全在源码层实现，不靠环境变量喂给上游。

与 [Ice star](https://github.com/Aiden6652/Ice-star) 的关系：iceInEx 完工并真机正常加载后，其加载链会替换进 Ice star；在替换前 Ice star 继续维护自己那套加载链。

## 启动链

```
注入 libBepInEx6IOS.dylib（constructor 第一行裸落盘打点 → PT_TRACE_ME 清 CS_HARD）
  └─ 8MB boot 线程 + 主线程泵 CFRunLoop（PC Doorstop 同步阻塞语义）
  └─ 等待 CS_DEBUGGED / P_TRACED（默认 60s，BEPINEX6_JIT_WAIT_MS 可覆盖）
  └─ JIT 写路线冒烟 E/F/G/A/B/C/D（vm_region_64 真实保护位校验）
  └─ mach 异常端口（task + 全线程 thread 级） + stdio 管道捕获
  └─ MonoVM（自编译 dotnet/runtime v8.0.32 + iOS JIT/W^X 补丁，MAP_JIT，纯 IL BCL）
  └─ 链式崩溃取证 + JIT 页 SIGBUS 自愈 + R261/R265 坏跳转重定向
  └─ dllmap: libSystem.* shim / dobby / GameAssembly* → 本 dylib / UnityFramework
  └─ 主线程 mono_thread_attach + 加载 BepInEx/core/BepInEx.Unity.IL2CPP.dll
       └─ IOSDoorstop.Start()
            └─ EnvVars.SetIOS() + 原生定位 UnityFramework
            └─ UnityPreloaderRunner.PreloaderMain()
                 └─ Paths.cs / PlatformUtils.cs / Il2CppInteropManager.cs（iOS 原生分支）
                 └─ IL2CPPChainloader.Initialize() → Execute() → HarmonyX → plugins
```

## 源码级 iOS 改动（`upstream/BepInEx/`）

| 文件 | 改动 |
|---|---|
| `BepInEx.Core/IOS/IOSPlatform.cs` | 新增：`_NSGetExecutablePath` / `NSHomeDirectory` 定位 `.app`，可写 `Documents/BepInEx` 根 |
| `BepInEx.Core/Paths.cs` | `GameRootPath`→`Documents`，`BepInExRootPath`→`Documents/BepInEx`，`GameDataPath`→bundle/UnityFramework |
| `BepInEx.Preloader.Core/PlatformUtils.cs` | 嵌入式 Mono 在 iOS 上报 MacOSX，改用 iOS 独占文件系统标记识别；冻结保护 + 64 位 ARM 标记 |
| `BepInEx.Preloader.Core/EnvVars.cs` | `SetIOS()` 由托管入口直接填充，不经 Doorstop 环境变量 |
| `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/` | `IOSDoorstop` 原生入口、`IOSNative` UnityFramework 加载与 metadata 定位 |
| `DoorstopEntrypoint.cs` / `UnityPreloadRunner.cs` | iOS 日志目录、跳过 Windows Mutex/MessageBox/NotifySend；Cecil BCL 路径检查 |
| `IL2CPPChainloader.cs` / `Preloader.cs` / `Il2CppInteropManager.cs` | `GameAssembly` → `UnityFramework`；metadata 路径、关闭运行时 interop 生成与 xref |

## 代码页自写与坏跳转自愈

- **execute-only 代码页翻转（无 brk）**：`ios-host/dobby/` 纳入从同源 Dobby commit `b0176de` 重编的三个 `.o`：`InstructionRelocationARM64.cc.patched`、`InterceptRouting.cpp.patched`、`code-patch-tool-darwin.cc.patched`（`vm_read` 整页读源 + 签名页转匿名页 + 微秒级线程冻结 + 自写分流 + `vm_write` 读回校验）。`dobby_shim.c` 只做 BepInEx 6 两段式 `DobbyPrepare`/`DobbyCommit`/`DobbyDestroy` 薄封装，移除上游 `dobby.cpp.o` 以免写回签名页崩溃。
- **R261 W^X 取指 fault**：spin 8192 次等 Mono 活跃写窗口关闭，仅在窗口关闭且页无 X 时 `vm_protect` 翻回 R-X + `sys_icache_invalidate`，单页上限 4096。
- **R262/R264/R265 坏跳转重定向**：`x16/x17 == PC` 且「PC 与 `pc-4` 全 0」或「PC 页 `max` 永久无 X」时，验 LR 页 R-X 且归属 UnityFramework/iceInEx，**无条件 CPU 直读 `*(volatile uint32_t*)(lr-4)`**（链式处理器中 `vm_read_overwrite` 读 shared `__TEXT` 返回成功却填 0），解 `bl imm26` / `blr Xn`，把 PC 修正到真实目标、`LR` 不动。当前上限 256，下一步同步 4096。
- **纯托管侧**：`DetourNativeIOSPlatform.cs` 走 `BepInEx6IOS_*` 原生页翻转；`IOSUnityFramework.cs` 用 `[ModuleInitializer]` 注册 `DllImportResolver` 把 300+ `[DllImport("GameAssembly")]` 映射到 UnityFramework；`aapcs64_stub.S` + `Il2CppDetourMethodPatcher` 处理 `x8` sret 与 HFA 返回归一化。

## 仓库结构

| 路径 | 说明 |
|---|---|
| `upstream/BepInEx/` | BepInEx 6 上游源码副本 + iOS 原生分支 |
| `chain/HarmonyX/` | HarmonyX v2.10.2 源码 |
| `chain/MonoMod/` | MonoMod v22.07.31.01 源码（含 Common 共享源码 + iOS detour 平台） |
| `chain/Il2CppInterop/` | Il2CppInterop v1.6.0 源码（含 iOS DllImportResolver / dyld 定位） |
| `chain/Dobby/` | Dobby `b0176de` 同源源码（供 iOS 重编） |
| `ios-host/host.c` | iOS 原生 MonoVM 宿主 + JIT 路线探测 + 崩溃取证/SIGBUS 自愈 |
| `ios-host/code_page.c` | 全链共用的 execute-only 代码页原语（vm_read / 签名页转匿名页 / MAP_JIT / AAPCS64 stub 生成器） |
| `ios-host/aapcs64_stub.S` | AAPCS64 native→managed 桥接（x8 sret / HFA 返回归一化） |
| `ios-host/dobby_shim.c` | Dobby 两段式 API 桥接 |
| `ios-host/dobby/` | iOS arm64 `libdobby.a`、源码补丁、重编脚本 |
| `ios-host/mono/build_mono_ios.sh` | 从 dotnet/runtime v8.0.32 自编译 patched MonoVM |
| `ios-host/build-ios.sh` | 自编译 MonoVM、重编 Dobby、链接 dylib、组装 core 包 |
| `.github/workflows/build-ios.yml` | Actions：全链源码联编 + 自编译 MonoVM（带缓存）+ 交叉编译 iOS 宿主，产出 `iceInEx` |

## 构建

推送 `main` 即触发 Actions（**Build iceInEx**），下载 `iceInEx` artifact：

```
libBepInEx6IOS.dylib
BepInEx/core/*.dll        # .NET 8 纯 IL BCL + BepInEx 6 全链 + 依赖
BepInEx/config/BepInEx.cfg
native/libSystem.*.dylib  # fallback
```

## 部署

1. 脱壳目标 IPA，把 `libBepInEx6IOS.dylib` 注入 `*.app/`
2. 把 `BepInEx/core/` 拷进 `*.app/BepInEx/core/`（只读 bundle，宿主首次启动时同步到 `Documents/BepInEx/core`）
3. 重签名（`com.apple.private.skip-library-validation`、`dynamic-codesigning`）
4. 调试 JIT 附加后启动 App
5. 插件放 `$HOME/Documents/BepInEx/plugins/`，宿主日志在 `$HOME/Documents/BepInEx/iceInEx-host.log`

## 宿主环境变量（仅宿主自身）

| 变量 | 作用 |
|---|---|
| `BEPINEX6_JIT_WAIT_MS` | 等待调试器附加超时（默认 60000ms） |
| `BEPINEX6_IOS_UNITY_FRAMEWORK` | 手动指定 UnityFramework 路径（默认自动查找） |

## 文档

- [移植清单](PORTING.md)
- [快速上手](QUICKSTART.md)

## 第三方组件

- BepInEx 6 — LGPL-2.1-only
- .NET 8 MonoVM (`Microsoft.NETCore.App.Runtime.Mono.*`) — MIT
- Dobby (jmpews/Dobby, `b0176de`) + iOS execute-only 补丁
