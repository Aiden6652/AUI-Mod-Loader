# Ice star

> **当前版本：R290（2027-01-01，开发中，无发布候选）**
> 在 iOS 上注入单个 dylib，为 AOT IL2CPP 游戏加载 BepInEx 6 托管链与 HarmonyX 模组。
> 不改 IPA、不改模组 DLL、不改 PC 原生联机。

[English](README.en.md) · [한국어](README.ko.md)

## 定位

Ice star 是非越狱 iOS 上的 BepInEx/IL2CPP 模组加载宿主。游戏本体是 **AOT IL2CPP**，不是 Mono；宿主自带的 arm64 MonoVM 只负责给模组 IL 提供 JIT，游戏代码始终由 Unity 的 AOT 原生代码执行。模组代码一行不改，目标是与 PC 行为一致。

与姊妹项目 [iceInEx](https://github.com/Aiden6652/iceInEx) 的关系：iceInEx 是按官方 BepInEx 6 全链做的 iOS 原生移植；它验收通过后，其加载链会替换进 Ice star。在此之前，Ice star 继续维护并推进当前这套加载链。

本项目只做本地客户端技术研究，与游戏厂商及模组作者没有官方关系，不修改官方服务器。

## 真机进展

真机环境：iPad16,3 / iOS 18.6 / M4，已开启 JIT。

| 版本 | 关键结果 |
|---|---|
| R260 | AOT 反汇编定案：坏跳转来自同一条 `bl` 被劫持，改为从 `LR-4` 解 `bl imm26` 把 PC 修正到真实目标、`LR` 不动 |
| R261 | 首次进入模组 `LoadInternal`，`PatchAll seq=339 ok=330`；收敛 W^X 取指 fault |
| R262 | 收紧判据为「PC 与 `pc-4` 均可读且全 0」，不再误抢合法 AOT 序言；支持 `blr Xn` |
| R263 / R264 | 发现链式信号处理中 `vm_read_overwrite` 读 UnityFramework `__TEXT` 返回成功却填 0，改为无条件 CPU 直读 `*(volatile uint32_t *)(lr-4)` |
| R265 | 坏跳转判据扩到「PC 页永久无 X」；真机 `PatchAll seq=339 ok=330`、`Chainloader startup complete`、13 次取指 fault 全自愈、256 次坏跳转重定向成功但打满 256 上限 |
| R266 | 坏跳转上限 256 → 4096；新增 Cecil 补丁工具，给 `Il2CppObjectBase.TryCast<T>` / `UnboxUnsafe<T>` 在 `NativeClassPtr == 0` 时回退 `GetNativeClassPointer(typeof(T))` 并回写 |
| R267 | 真机 283 次坏跳转重定向未打满上限；修 `UnityAction`2.op_Addition` 的 null `this` NRE（`TryCast` / `Cast` / `UnboxUnsafe` 加 `this==null → default(T)` 守卫）；坏跳转判据新增 PC 落 UDF 数据页 |
| R268 | 修 R267 IL 回归：null `this` 守卫的 `brtrue` 跳过 R266 `NativeClassPtr` 回退前缀导致 `TryCast[Object]` `ArgumentException` 重现；改为先插前缀再插守卫且 `brtrue` 落前缀首条，最终 IL 布局上重跑栈校验 |
| R269 | R268 真机托管层全通（`Error loading [NebulaLoader]` 消失）；新增 `(LR,target)` 坏跳转对重复确认，同一 AOT `bl` 命中 4 次后不再依赖 PC 处字节内容，修 565 次后 PC 落指针数据页的漏网 |
| R270 | 坏跳转收拢为 fault handler 顶部统一总处置：兼容 `x16/x17 == PC`、五选一 PC 异常证据（全 0 / `max` 无 X / 页未映射 / UDF / 已确认对）、LR 与目标不限 image、target 瞬时 W^X spin 复查；`(LR,target)` 命中 ≥2 次即确认、64 槽、确认对不受 4096 配额限制，一次堵死后续落点容貌变化 |
| R290 | R289 真机完整堆栈定死 `CoLoadNebula` 首帧 NRE 在 `UnityHelper.CreateObject` → `Transform.SetParent`：反编译 IL 证明唯一可能是 `GameObject::get_transform()` 返回 null（interop `il2cpp_runtime_invoke` 返回 0、`RaiseExceptionIfNecessary(0)` 不抛）。R290 在 `UnityEngine.CoreModule.dll` 的 `GameObject::.ctor(string)` / `::get_transform()` 加栈中立按名重解析兜底与 `[R290]` 指针打点，正常路径零改变；零跳过零伪造、不改不替换 UnityFramework、与 PC 联机一致 |
| R291 | 引入 `il2cpp_resolve_icall` 直调与宿主 `nebula_diag_p/m` 诊断；CI 全绿，但自查发现 icall 成功分支 fall-through 到原 `il2cpp_runtime_invoke`（ctor 二次构造、get_transform 结果被 0 覆盖），由 R294 修正 |
| R292 | 修 R291 icall 成功分支 fall-through；真机 `BUILD=bed5095` 证 `get_transform icall=0x116e65410` 命中，但 `calli` 参数与函数指针压栈顺序反了导致 SIGSEGV，由 R294 修正 |
| R293 | 修 `calli` 参数与函数指针压栈顺序；真机 `BUILD=4a4e643` 证 icall 真正执行但内部抛 `Il2CppExceptionWrapper` → SIGABRT，由 R294 改用按名重解析原 `runtime_invoke` 路径 |
| R294 | R290 真机（BUILD=c0509d0）证 baked NativeMethodInfoPtr 非 0 但 il2cpp_runtime_invoke 返回 0、按名重解析重试仍 0（与 R245 同根因族：iOS icall methodPointer 未绑定）；R294 在 `UnityEngine.CoreModule.dll` 的 `GameObject::.ctor(string)` / `::get_transform()` 用 `il2cpp_resolve_icall` 直取原生 icall 函数指针并 `calli` 直调，宿主导出 `nebula_diag_p/m` 走 hlog 替代空串打点；零跳过零伪造、不改 UnityFramework、与 PC 原生联机一致 icall 命中后直接跳过原 invoke/R290 重试段，杜绝 ctor 二次构造与结果被 0 覆盖；R292b 真机（BUILD=bed5095）证 get_transform icall 命中但 calli 栈序反，R294 对调参数与函数指针压栈顺序（CLI calli 要求函数指针在栈顶）；禁用 icall 直调，在 `ldsfld NativeMethodInfoPtr_*` 后检测可读性，baked 为 0 或不可读时按 `il2cpp_class_get_method_from_name` 重解析并回写静态字段，再走原 `il2cpp_runtime_invoke`；宿主打点补页 prot/max/share |
| R294b/c | R294 修 Mach 字段 `sharing→shared` 解 CI 编译失败；R294c 进一步修 R125 遗留 `vm_region_64` 判据（`a != page` 会把落在 region 中间的合法 MethodInfo 误判为不可读，直接解释 baked 非 0 却 invoke=0、按名重试仍 0），改 `vm_read_overwrite` 实测 16 字节可读性并修正页属性查询；CI `53140907728` / `53140907856` 全绿，零跳过零伪造、不改 UnityFramework、与 PC 原生联机一致 |
| R295 | R294c 真机(`BUILD=2732157`)证 R125 判据误判已修、baked MethodInfo `readable=1 methodPointer!=0`，`CreateObject` NRE 推进到 `UnityEngine.Object.op_Inequality`（同类 R245 家族）；R295 新增宿主导出 `nebula_method_resolve` 在 `il2cpp_runtime_invoke` 入口对 `methodPointer==0` 用 IL2CPP 官方按名 API 通用重绑定，并对 `Object::op_Inequality/op_Equality` 加按 `Il2CppClassPointerStore<UnityEngine.Object>.NativeClassPtr` 重解析兜底；正常路径零改变、零跳过零伪造、不改 UnityFramework、与 PC 原生联机一致 |
| R296 | 补丁链去屎山（纯结构重构、零行为变化）：移除 `patch_r291` 中 R291–R293 已禁用的 icall 直调死分支（约 120 行不可达 IL、无用 `nebula_diag_p` / `CallSite`），四处按名重解析合并为 `EmitBynameRebind`；`build_ios.sh` 抽 `run_patch` 统一 19 处补丁执行样板；40 个补丁调用项目与参数逐项等价、四方法 IL 栈校验通过、打点字符串不变、幂等通过；零跳过零伪造、不改 UnityFramework、与 PC 原生联机一致 |
| R289 | R288 真机(`BUILD=92171523`)120Hz `NebulaPump` 真起作用，`MoveNext ENTER` 首次打出但第一帧即抛 `NullReferenceException` → `MoveNext RET=0` 协程结束，`NebulaLog.txt` 仍 37 字节；旧 R88 异常链只扫 .NET 字段名，Mono CoreLib 堆栈缺失。R290 在 C 层异常链统一加 `Exception.StackTrace` 属性 getter + `mono_object_to_string()`(`Exception.ToString()` 含堆栈与 `InnerException`)，不动 IL、不猜 nullguard，拿到真实堆栈再真修；零跳过零伪造、不改不替换 UnityFramework、与 PC 联机一致 |\n| R288 | R287 真机(`BUILD=6d13829`)已证 JIT W^X 活锁根治(`合法 JIT W^X 窗口已恢复 166 次`、`活锁熔断 4 次`、心跳 `ticks=4300`、UnityDL 120Hz、无异常)，但 `MoveNext` 仍 0 次、`NebulaLog.txt` 仅 37 字节 → iOS 上 Unity 对 ClassInjector 注入类型的协程桥失效。R288 在 `Il2CppManagedEnumerator` 增静态 `NebulaPump()`: `.ctor` 登记实例、逐帧调用原版 `MoveNext`(保留全部 `[R283-M]` 打点)、队列快照+结束出队，Unity 一旦原生接管即自退；宿主主线程 120Hz vsync 经 `mono_runtime_invoke` 驱动，等价 Unity 每帧调度、零跳过零伪造、不改不替换 UnityFramework、与 PC 联机一致 |\n| R287 | R286 真机(`BUILD=11baf77`)证伪 displayLink 停滞：`ts` 每 5s 稳定 +5s、`paused=0 stall=0/3`、官方 `createDisplayLink` 一次未触发；`IME ctor ENTER` 已出但 `MoveNext` 仍 0 次，真因是 R285 判据误伤 Mono JIT 私有 256KB 块的瞬时 W^X 窗口(`prot=0x3 max=0x7 share=0`)，等价重定向落在 `ldr x16,#imm; br x16` 跳板上跳回同一 RW 页，形成 `hits=1024/2048` 活锁卡死协程调度。R287 改为当前无 X 但 `max` 含 X 时先 spin 等 PC 页恢复 R-X(≤5s)后原样原地重跑，确认对重定向 ≥8 次即活锁熔断；零跳过零伪造、不改不替换 UnityFramework、与 PC 联机一致 |\n| R286 | R285 真机(`BUILD=23c8626`)确认 `[R272]` 坏跳转重定向命中 2 次(`prot=0x3 max=0x3`)、SIGBUS 消失、心跳稳定 `ticks=1500`、`[R283-M] WrapToIl2Cpp ENTER` + `IME ctor ENTER` 首次打出，但 `MoveNext` 仍 0 次、t0 仍 120/125 停 `mach_msg2_trap` → 协程已构造而 Unity 未推进原生帧。心跳每 5s 只读 `[UnityAppController _displayLink].timestamp/paused`，连续 3 轮时间戳停滞才调官方 `-[UnityAppController createDisplayLink]` 恢复原生帧驱动（最多 2 次）；不改不替换 UnityFramework、不写 ivar、不投生命周期通知、零跳过零伪造、与 PC 联机一致 |\n| R285 | R284 真机(`BUILD=26c3f4c9`)确认 `[R283-M] WrapToIl2Cpp ENTER` 首次真实打出，`LoadPatch.Prefix` 已到 `StartCoroutine` 参数包装，但 `IME ctor`/`MoveNext` 0 次、心跳停 `ticks=50`，末段 SIGBUS：`prot=0x3(RW,X=0) max=0x7(含X)`、`x17==PC=0x14d01a5e0`、`lr=0x11843e108`。真修 R270 坏跳转总入口 `pc_noexec270` 只查 `max_protection` 的漏网：改判当前 `protection` 或 `max` 任一无 X，等价重定向到 `LR-4` 解出的原 AOT 目标；护栏不变、零跳过零伪造、合法 JIT W^X 零误伤、不改不替换 UnityFramework、与 PC 联机一致 |
| R284 | R283 真机(BUILD=bbde872)抓到诊断插桩自身引入的非法 IL：`WrapToIl2Cpp` 入口 `InvalidProgramException: IL_000a: pop`——`Console.WriteLine(string)` 返回 void，`ldstr+call` 已净栈 0，多插的 `pop` 弹空栈（R127 同族错误），导致 `CoLoadNebula` 协程根本没启动、黑屏且 `NebulaLog.txt` 仅 37 字节文件头。删掉 3 处多余 `pop` 并加写回前 IL 栈深校验器；同时修正 `[R283-IMG]` 符号化取「最近基址」，`mach_msg2_trap` 从误报 `StoreKit+0x235dcce4` 校正为 `libsystem_kernel.dylib+0xce4`。0 行为改变、不改不替换 UnityFramework、零跳过零伪造、与 PC 联机一致 |
| R283 | R282 真机已证 `pause:false` 真调、`_displayLink paused=0`、vsync 120Hz 到主线程，但 t0 仍 107/125 次停在 `mach_msg2_trap`，`NebulaLog.txt` 只有 37 字节文件头。撤掉 R280/R281/R282 无效的反复 `pause:`/`applicationDidBecomeActive:`/KVC 恢复，只留只读心跳；在 `BepInEx.Unity.IL2CPP.dll` 插 `[R283-M]` `WrapToIl2Cpp`/`Il2CppManagedEnumerator::MoveNext` 栈中立诊断打点，宿主启动时快照 dyld 镜像表把 fp 链 LR 换算成 `<镜像>+0x<偏移>`，一次定死 Unity 是否驱动加载协程与卡点归属；0 行为改变、不改不替换 UnityFramework、零跳过零伪造、与 PC 联机一致 |
| R282 | R281 实证 `dlopen UnityFramework` 成功但 `dlsym(UnityPause)=NULL`（C 符号被隐藏，case=2 未真调），本地 UnityFramework.bin 实证存在官方 ObjC 方法 `-[UnityFramework pause:(bool)]`；R282 只向运行时已有 `+[UnityFramework getInstance]` 单例发 `pause:false`（内部 `UnityPause(0)`），并 KVC 检视/重挂 `appController._displayLink`；不改不替换 UnityFramework、不用自写 26 以上 BRK、零跳过零伪造、与 PC 联机一致，11 inch iPad 尺寸假设已排除 |
| R281 | R280 真机证实 vsync 120Hz 正常到主线程（`dl_delta=600/5s`、`kCFRunLoopDefaultMode`，case=1 零命中），但 `UnityPause(0)` 调用行 0 次 → `dlsym(RTLD_DEFAULT)` 取不到 UnityFramework 符号，case=2 实际未真修；同时确认 Innersloth 动画在加载链接管前由原版 `SplashManager` 播放，`LoadPatch.Prefix return false` 接管后在 `CoLoadNebula` 首帧创建 `NebulaLogo`、靠 `Time.deltaTime` 淡入，主循环停帧即纯黑（非尺寸）。R281 改为 `dlopen` 已加载 `UnityFramework` 再 `dlsym` 取 `UnityPause`/`UnitySetFrameRate`，并 KVC 直检/恢复 `UnityAppController._displayLink` + 直调 `applicationDidBecomeActive:`；零跳过零伪造、与 PC 联机一致 |
| R280 | R278 实证 Unity 主线程 318 轮停帧后，R279 引入主队列 100ms 心跳与 CADisplayLink vsync 探针；R280 直接加条件自动修：**if vsync 连续 2 轮未到主线程（case=1）** → 重建 CADisplayLink(Common+Default)、`idleTimerDisabled=YES`、`setNeedsLayout`、唤醒主 runloop；**else vsync 已到主线程（case=2）** → `UnityPause(0)`、`UnitySetFrameRate(-1,-1)`、投递 `UIApplicationDidBecomeActiveNotification` 让 UnityAppController 重挂 display link（前 30s 每 5s，之后退避每 30s）。全部官方原生 API，零跳过零伪造、与 PC 联机一致，品牌页实体与署名不动 |
| R278 | 排除「iPad 屏幕尺寸把 NOS 加载动画挤出可视区」：加载 Logos 位于世界坐标 (0,0.2,-5)/(0,-0.28,-10)，不读 Screen.width/height；R277 日志已证 CoLoadNebula 协程启动（WrapToIl2Cpp + Il2CppManagedEnumerator + NebulaLogo 贴图 mirror-once 警告），黑屏疑点在 logo alpha 淡入不推进或 PreloadManager 卡住。R278 零行为改变，纯 mach 每轮 125×8ms 读 t0 PC/LR/x16 统计 unique_pc 与 top5，区分 Unity 在跑帧与停帧；零跳过零伪造、与 PC 联机一致 |
| R277 | R276 真机实证 20 字节 AOT 原指令恢复成功（`readback=OK`、`words` 200 轮恒定、+0x790 活锁根治，`PatchAll 339/330` + `Chainloader startup complete` + NOS `DebugTools/DataSaver` 已启动），但随后全线程冻结在 Mach trap 等待（t0 `-47=mach_msg2_trap`、38 线程 `-36=semaphore_wait_trap`、7 线程 `-38=semaphore_timedwait_trap`）；R277 零行为改变，仅按 `(pc,lr,x16)` 分组给代表线程打 AAPCS64 fp 链与栈顶字，纯 mach 安全落盘，定位主线程等待的锁/端口后再真修；零跳过零伪造、与 PC 联机一致 |
| R276 | 补恢复 4B4 的 `adrp x17` 根治 R274 卡死：R274 真机 `pre4=0x9025f551=adrp x17` 实锤 Dobby 12 字节跳板从 `target-4`（`0x...4B4`）起（`adrp/add/br x17`），原版 `4B4=0x17ffce4b`（`b 0x1a81de0`）；R274 只恢复 `4B8~4C7` 漏掉 `4B4`，残留 `adrp x17` 污染 x17 并让走 `4B4` 的控制流滑进 `4B8` 函数序言而卡死。R276 仅在 `4B4` 确为 `adrp x17` 时一并恢复，共 20 字节逐字读回，保留 R275 无限循环全线程采样；零跳过零伪造，与 PC 加载链及联机一致 |
| R275 | 无限循环全线程卡死采样：R274 真机恢复完整 16 字节 `readback=OK`、活锁与取指 fault 全消，但进入原 AOT 函数后整机卡死，且 `[R274] 卡死采样` 一行未出——采样线程自 boot 起 60 轮×0.5s=30s 即退出，而恢复发生在约 100s 后；R275 改无限循环、恢复后每 1s 打全线程 `pc/lr/sp/fp/x16/x17` 及 target 入口 16 字节当前值，一次抓死停在哪条指令、原字节是否被再次覆写。零跳过零伪造，与 PC 加载链及联机一致；保留 65536 上限、漂移节流与收敛诊断 |
| R274 | 恢复完整 16 字节 AOT 入口 + 全线程卡死采样：R273 恢复前 8 字节 `readback=OK` 后活锁与取指 fault 彻底消失，但整机卡死无后续日志；R274 按 IPA `0x1a8e4b8` 原字节恢复完整 16 字节（`a9be4ff4 / a9017bfd / 910043fd / aa0003f3`，逐条读回校验），修残留 inline hook 桩尾；恢复后置位，后台纯 mach 采样线程每 2s 打全线程 `pc/lr/sp/x16/x17`（不 attach mono、不调 dladdr，死锁也能落盘定位）；零跳过零伪造，与 PC 加载链及联机一致；保留 65536 上限、漂移节流与收敛诊断 |

**诊断结论**：日志中的取指 fault 与坏跳转都是可自愈的运行时异常，没有 jetsam、没有 `SIGKILL`，**不是 OOM**。当前仍未达到发布标准，CI 产物仅供调试。

## 运作方式

- **嵌入 MonoVM**：dylib 自带从源码交叉编译的 arm64 Mono，只跑模组 IL，不接管游戏 AOT 代码
- **IL2CPP 桥接**：运行时解析 `libil2cpp` / UnityFramework 符号，获取类指针、方法指针与元数据
- **Hook**：Dobby inline hook；`R60/R61/R96b` 把 `DobbyPrepare` / `DobbyCommit` / `DobbyDestroy` 通过 shim 并入主 dylib，避免上游 `DobbyDestroy` 写回签名代码页
- **W^X 与自写**：整页匿名化 + 线程冻结 + `MAP_JIT` 翻转，配合 `vm_protect` / `sys_icache_invalidate`，在 iOS 的 W^X 限制内完成代码页改写
- **坏跳转重定向**：`SIGSEGV` / `SIGBUS` 链式处理器按 `x16/x17 == PC`、栈/PC 页全 0、PC 页 `max` 无 X、PC 处 ARM64 UDF 指令、`(LR,target)` 重复确认、CPU 直读 `LR-4` 解 `bl`/`blr` 等特征识别 AOT 坏跳转，把 PC 修正到真实目标，上限 4096
- **Cecil IL 补丁**：构建期对 `Il2CppInterop.Runtime.dll` 打幂等 IL 补丁，修 `NativeClassPtr` 为 0 的代理类解析与 null `this` 的 `Cast`/`TryCast` 调用

## 联机

加载器只负责执行 PC 同款模组，不额外实现网络层。模组版本与插件一致时，联机能力来自模组本身。

## 目录结构

```
src/mono_host/      Mono 嵌入宿主、W^X 页翻转、坏跳转重定向、Dobby shim
src/mono_host/bepinex-core/   BepInEx / HarmonyX / Il2CppInterop 托管程序集
src/mono_host/prebuilt-interop/  预生成 IL2CPP interop 程序集
tools/              注入、重签、Cecil IL 补丁工具
scripts/            Mono iOS 交叉编译与打包脚本
.github/workflows/  build-ios.yml（真机 dylib）、build.yml（桌面冒烟）
docs/               架构、排障、状态与快速上手
```

## 构建

CI 的 **iOS 交叉编译 (arm64)** 工作流产出 `libnebula_standard.dylib`（artifact：`nebula-il2cpp-host-ios`）。

本地构建需要 macOS + Xcode iPhoneOS SDK：

```bash
bash scripts/build_mono_ios.sh
bash src/mono_host/build_ios.sh "$HOME/mono-installs"
```

`build_ios.sh` 会强制校验 `mono_jit_init`、`DobbyHook`、`DobbyPrepare`、`DobbyDestroy`、`_SystemNative_IsATty`、`kernel32` no-op stub 等符号，缺任何一个都拒绝产出，并且要求产物目录只有一个 `.dylib`。

## 注入与签名

```bash
./tools/inject.sh <脱壳IPA>
```

签名必须带 `com.apple.private.skip-library-validation`，否则 iOS 不加载注入的 dylib（游戏能开、模组完全没效果）。启动时需要附加调试器开启 JIT（见 [快速上手](QUICKSTART.md)）。

## 文档

- [快速上手](QUICKSTART.md)
- [架构设计](docs/ARCHITECTURE.md)
- [日志与排障](docs/TROUBLESHOOTING.md)
- [真机状态与验收](docs/STATUS.md)

## 第三方组件

宿主 dylib 编译进以下开源组件，各自遵守其许可证：

- Mono 运行时：MIT
- Dobby（inline hook）：Apache-2.0

模组侧的 BepInEx、HarmonyX、Il2CppInterop 不由本仓库分发，许可证见各自上游。

## 许可证

GPL-3.0-only，见 [LICENSE](LICENSE)。
