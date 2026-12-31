# 真机状态与验收

[English](STATUS.en.md) · [한국어](STATUS.ko.md)

> 最近更新：2026-12-31 / R270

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
| R270 | 坏跳转总处置一次补齐全部漏网维度（不追 PC 落点容貌）：x16/x17、未映射页、UDF、全0、max 无 X、已确认对六类入口；LR/目标不限 image，64 槽 ≥2 次确认，确认对不受 4096 配额限制，target W^X 瞬时窗口 spin 复查，待复测 |

## 当前结论

- BepInEx 链加载器已在真机跑通到 `Chainloader startup complete`。
- 取指 fault 与坏跳转均可自愈；日志中没有 jetsam / `SIGKILL`，**不是 OOM**。
- 仍未达到发布候选：R270 需要真机复测确认坏跳转总处置不再漏网、游戏进入大厅。

## 下一步

1. R270 真机复测：确认 `[host][R270]` banner、`[R270] 坏跳转对确认`、无 `Error loading [NebulaLoader]`、`PatchAll seq=339 ok=330` 之后能继续进入游戏主流程并进大厅。
2. 若仍有未覆盖的坏跳转特征，按 `[R270] 坏跳转退回LR` 与 `PC_CTX` / `LR-4` 现场追加判据。
3. 与 [iceInEx](https://github.com/Aiden6652/iceInEx) 的官方 BepInEx 6 全链 iOS 移植互相印证；iceInEx 真机验收通过后，把它的加载链换进 Ice star。
