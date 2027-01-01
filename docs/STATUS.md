# 真机状态与验收

[English](STATUS.en.md) · [한국어](STATUS.ko.md)

> 最近更新：2027-01-01 / R290

## 测试环境

| 项 | 值 |
|---|---|
| 设备 | iPad16,3（M4） |
| 系统 | iOS 18.6 |
| JIT | 已开启（调试器附加） |
| 游戏 | AOT IL2CPP，未修改原版 IPA 内容（仅注入宿主 dylib） |
| 模组 | 原版 BepInEx 6 / HarmonyX 模组 DLL，未改动 |

## 验收时间线

| 版本 | 真机结果 |
|---|---|
| R260 | `Error loading` 消失；`PatchAll seq=339 ok=330`；首次定位 `bl` 被劫持，改为 PC 修正到 `bl` 真实目标 |
| R261 | `PatchAll seq=339 ok=330`；19 次取指 fault 全自愈；收敛 W^X 取指 fault 漏网 |
| R262 | `PatchAll seq=336 ok=328`；10 次取指 fault 全自愈；修掉误抢合法 AOT 序言的问题 |
| R263 | LR-4 五连读回 0，定位 `vm_read_overwrite` 在链式处理器中读 `__TEXT` 填 0 |
| R264 | `PatchAll seq=339 ok=330`、`Chainloader startup complete`；CPU 直读 `LR-4` 解出 `0x94011ea4`，2 次坏跳转重定向到真实 AOT 目标 |
| R265 | `PatchAll seq=339 ok=330`、`Chainloader startup complete`、13 次取指 fault 全自愈、256 次坏跳转重定向成功但打满上限；扩展判据覆盖 PC 页永久无 X |
| R266 | 上限提到 4096，新增 `TryCast` / `UnboxUnsafe` 的 `NativeClassPtr` 回退补丁；真机 256 上限不再打满，抛出新的 `TryCast[Object]` 异常 |
| R267 | R266 真机关低电量模式复测：`PatchAll seq=339 ok=330`、`Chainloader startup complete`、283/4096 次坏跳转重定向、`ArgumentException` 消失；暴露 `UnityAction`2.op_Addition` 的 null `this` NRE 与 PC 落 UDF 数据页崩溃 |
| R268 | R267 真机复测暴露 Cecil IL 回归：`brtrue -> orig` 跳过 R266 前缀，`TryCast[Object]` `ArgumentException` 重现并触发 4096/4096 坏跳转连锁；已修注入顺序与最终 IL 栈校验 |
| R269 | R268 真机 `BUILD=eb68073b3ba4`：`Error loading [NebulaLoader]` 彻底消失、`mono_runtime_invoke` 无托管异常、`PatchAll seq=339 ok=330`、`Chainloader startup complete`、`sceneLoaded` 触发 NOS 加载协程；同一 AOT `bl` 以 +0x790 步长扫过 1MB 匿名数据区 565/4096 次后 PC 落指针数据页漏网 UNKNOWN，已加 `(LR,target)` 重复确认，待复测 |
| R290 | 堆栈定死 `CreateObject` NRE 源自 `GameObject::get_transform()` 返回 null；`UnityEngine.CoreModule.dll` 加按名重解析兜底 + 指针打点（正常路径零改变） |
| R291 | 引入 icall 直调 + 宿主打点；自查发现 icall 成功分支 fall-through，由 R294 修正 |
| R292 | 修 fall-through；真机证 get_transform icall 命中但 calli 栈序反导致 SIGSEGV，由 R294 修正 |
| R293 | 修 calli 栈序；真机证 icall 内部抛 Il2CppExceptionWrapper → SIGABRT，由 R294 改按名重解析 |
| R294 | 真机证 baked 指针非 0 但 invoke=0、按名重试仍 0；改用 il2cpp_resolve_icall + calli 直调 Unity 原生 icall，宿主 hlog 诊断替代空串打点；icall 命中即跳过原 invoke/R290 重试段（防二次构造与结果覆盖）；R292b 真机证 icall 命中但 calli 栈序反，R294 对调；禁用 icall 直调，baked 不可读时按名重解析回写再走原 runtime_invoke，打点补页属性 |
| R294b/c | 修 Mach 字段 `sharing→shared`；修 R125 `vm_region_64` 判据误判，改 `vm_read_overwrite` 实测 MethodInfo 可读性；CI 全绿，待真机验收 |
| R295 | 通用 MethodInfo 按名重绑定（`nebula_method_resolve`）+ `Object::op_Inequality/op_Equality` 兜底，覆盖 R245 家族 methodPointer 未绑定；CI 轮询中 |
| R296 | 补丁链重构：删 icall 死分支 + 合并 `EmitBynameRebind` + 抽 `run_patch`；40 调用等价、IL/幂等通过，待 CI 与真机验收 |
| R289 | 异常链补 `Exception.StackTrace` + `Exception.ToString()`，定位 NOS 加载协程第一帧 `NullReferenceException` 真实堆栈（0 行为改变） |\n| R288 | Unity 未驱动注入类型协程时启用主线程 120Hz 等价逐帧泵 `NebulaPump()`（Unity 接管自退、零跳过零伪造） |\n| R287 | R285 误伤合法 JIT W^X 窗口导致 hits=1024/2048 活锁卡死 MoveNext；改为先等 PC 页恢复 R-X 原地重跑 + 8 次活锁熔断（零跳过零伪造） |\n| R286 | R285 崩溃已修、`IME ctor` 首次出现但 `MoveNext` 0 次；心跳只读 `_displayLink.timestamp`，连续 3 轮停滞才调官方 `createDisplayLink` 恢复原生帧驱动（不改不替换 UnityFramework） |\n| R285 | 坏跳转总入口 `pc_noexec270` 改判当前 `protection`（修 R284 `prot=0x3 max=0x7` 漏网导致 SIGBUS 崩），等价重定向到原 AOT 目标、零跳过零伪造 |
| R284 | 修 R283 诊断插桩非法 IL（`Console.WriteLine` 后多余 `pop` 弹空栈→`WrapToIl2Cpp` 抛 `InvalidProgramException`），加 IL 栈深校验；镜像符号化改选最近基址（0 行为改变） |
| R283 | 撤掉已证无效的反复 Unity 恢复通知，只留只读心跳；托管侧插 `[R283-M]` 协程驱动打点，宿主快照 dyld 镜像表符号化 t0 fp 链，定位黑屏根因（0 行为改变） |
| R282 | 改用官方 `-[UnityFramework pause:false]` 真解 UnityPause，KVC 恢复 appController._displayLink；不改不替换 UnityFramework、不用自写 BRK，待真机验证 NOS 加载动画 |
| R281 | R280 实证 UnityPause dlsym 全 NULL、case=2 未真修；改 dlopen UnityFramework 取符号并 KVC 恢复 UnityAppController._displayLink，待真机验证 NOS 加载动画出现 |
| R280 | R279 心跳/vsync 探针升级为 if 分支自动修：case=1 重建 vsync 驱动、case=2 恢复 Unity 帧回调；全官方原生 API，零行为降级，待真机验证黑屏恢复 |
| R278 | 排除 iPad 尺寸导致 NOS 加载动画出屏；R278 纯 mach t0 PC 高频脉冲（125×8ms）区分 Unity 在跑帧与停帧，零行为改变，待真机判定黑屏根因 |
| R277 | R276 真机 20 字节恢复 `readback=OK`、坏跳转活锁根治、`PatchAll 339/330` + NOS `DebugTools` 已启动，但全线程冻结在 Mach trap 等待；新增按 `(pc,lr,x16)` 分组的纯 mach fp 栈深度采样，零行为改变，待真机定位等待锁/端口 |
| R276 | 按 R274 真机 `pre4=0x9025f551=adrp x17` 实锤补恢复 `4B4` 的 `0x17ffce4b`（`b 0x1a81de0`），共 20 字节逐字读回，修 R274 漏恢复 hook 桩首条导致的卡死；保留无限循环全线程采样；零跳过零伪造、与 PC 联机一致；待真机复测 |
| R275 | 修 R274 卡死采样线程 60 轮×0.5s=30s 提前过期：改无限循环、恢复后每 1s 打全线程 `pc/lr/sp/fp/x16/x17` 与 target 入口当前 16 字节，定位原 AOT 函数内停住的具体指令及原字节是否被再覆写；零跳过零伪造、与 PC 联机一致；待真机复测 |
| R274 | 按 IPA `0x1a8e4b8` 原字节恢复完整 16 字节 AOT 入口（逐条读回校验），修 R273 只恢复前 8 字节残留的 hook 桩尾；恢复后置位，后台纯 mach 线程每 2s 打全线程 `pc/lr/sp/x16/x17` 定位卡死；零跳过零伪造、与 PC 联机一致；保留 65536 上限、漂移节流与收敛诊断，待真机复测 |

## 当前结论

- BepInEx 链加载器已在真机跑通到 `Chainloader startup complete`。
- 取指 fault 与坏跳转均可自愈；日志中没有 jetsam / `SIGKILL`，**不是 OOM**。
- 仍未达到发布候选：R274 真机 `pre4=0x9025f551`（`adrp x17`）证明 12 字节 hook 桩从 `4B4` 起，R274 漏恢复 `4B4`；R276 已补齐 20 字节恢复并保留无限循环全线程采样，R276 真机 20 字节恢复成功、活锁根治，R277 分组 fp 栈采样定位恢复后全局等待死锁，待真机复测。

## 下一步

1. R277 真机复测：确认 `[R277] 分组` 行与 t0 主线程 `fp#` 调用路径，据此判定主线程在等哪把锁/哪个 Mach 端口；若仍卡死发完整 `nebula_host.txt` 与 `nebula_trace.txt`。
2. 若仍有未覆盖的坏跳转特征，按 `[R270] 坏跳转退回LR` 与 `PC_CTX` / `LR-4` 现场追加判据。
3. 与 [iceInEx](https://github.com/Aiden6652/iceInEx) 的官方 BepInEx 6 全链 iOS 移植互相印证；iceInEx 真机验收通过后，把它的加载链换进 Ice star。
