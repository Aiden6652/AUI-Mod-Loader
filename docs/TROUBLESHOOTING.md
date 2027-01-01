# 日志与排障

[English](TROUBLESHOOTING.en.md) · [한국어](TROUBLESHOOTING.ko.md)

## 先判是不是 OOM

**不要按内存不足处理。** 真机崩溃日志里若没有 jetsam 事件、没有 `SIGKILL`，取指 fault（`SIGSEGV` / `SIGBUS`）与坏跳转重定向都是宿主可自愈的运行时异常，属于取指与 W^X 竞态，不是内存耗尽。边侧载边刷视频也不构成 OOM 证据。

## 关键日志标记

| 标记 | 含义 | 处理 |
|---|---|---|
| `[host][R294]` | 宿主版本 banner | 确认测的是当前包 |
| `[R294] ... readable=0` | R294c 前判据误判，出现 `BUILD=2732157` 后以 `pageProt/pageMax/share` 实测为准；`byname` 出现且 `readable=1` 才是按名重解析生效 |
| `[R295] rebind 失败` | IL2CPP 按名导出不可用或类指针为 0；看 `[R295] il2cpp 符号` 四项是否非空 |
| `[R294] ... icall` 打点消失 | R296 已删除恒不执行的 icall 死分支；正常看 `[R294] ... byname/method` 与 `[R295] ... baked` |
| `[R288] 心跳` / `[R288] UnityDL` / `[R288] 解析 NebulaPump` / `[R288] NebulaPump calls` / `[R288-M] NebulaPump drove managed coroutine frames` | 只读 100ms 主队列心跳 + 120Hz vsync 探针，不再投递任何 Unity 恢复通知 |
| `[R278] t0 pulse` | `unique_pc` 高→Unity 在跑帧，问题在 NOS 协程/渲染；单一 PC→主循环停帧 |
| `PatchAll seq=339 ok=330` | BepInEx 补丁进度已跑满 | 正常 |
| `Chainloader startup complete` | BepInEx 链加载器完成 | 正常 |
| `[R261] 取指fault ... prot=0x3 max=0x7` | W^X 页无 X 导致取指异常 | 由页翻转自愈，数量少属正常 |
| `[R270] 坏跳转重定向 kind=bl-target` | PC 已修正到真实 AOT 目标 | 正常 |
| `[R274] 恢复 target 完整 16 字节 AOT 原指令` | 确认瞬间按 IPA 原字节恢复入口 16 字节，`readback=OK` 才算成功；随后 AOT 函数真执行、活锁消失 | 若 `readback=NG` 说明 dual-map 写回失败；若恢复后卡死且无日志，看 `[R276] 卡死采样 alive` 全线程现场与 target-4 起 5 字当前值；若 `adrp17=1` 且 `readback=OK` 仍卡，现场即定位下一条指令 |
| `[R262] 退回LR取证` | 未满足重定向条件，退回 LR | 需看 `lr-4` 与 PC 页属性 |
| `[R264] LR-4直读 cpu=... vm_kr=... vm=...` | CPU 直读 `LR-4` 解 BL | `cpu` 与 `vm` 不一致说明 `vm_read` 填 0，正是 R264 要修的现象 |
| `[R266]` Cecil 补丁日志 | `NativeClassPtr` 回退生效 | 正常 |
| `ArgumentException: Il2CppSystem.Object is not an Il2Cpp reference type` | 代理类 `NativeClassPtr == 0` | R266 的 `TryCast` / `UnboxUnsafe` 回退覆盖此问题 |
| `Error loading [NebulaLoader]` | 模组加载器启动失败 | 看前序 PatchAll 与坏跳转日志，不要只看这一行 |

## 常见症状

| 症状 | 原因 | 处理 |
|---|---|---|
| 游戏能开、模组完全没效果 | 签名缺 `com.apple.private.skip-library-validation` | 重签时补上 entitlement |
| `DllNotFoundException: dobby` | Dobby 未静态链入主 dylib | 用 `build_ios.sh` 重编，校验 `DobbyHook` 导出 |
| `EntryPointNotFoundException: DobbyPrepare` | `nebula_dobby_shim.c` 未链入 | 校验 `DobbyPrepare` / `DobbyCommit` 导出 |
| `UndoImpl` 写回代码页 `SIGSEGV` | 命中上游 `DobbyDestroy` 而非 shim no-op | 校验 `DobbyDestroy` 导出且无 `DobbyGetVersion` |
| `EntryPointNotFoundException: IsATty` | `_SystemNative_IsATty` 未导出 | `build_ios.sh` 强制导出并校验 |
| `GetModuleHandleW` 找不到 | `kernel32` no-op stub 未导出 | 校验 `R85` 全部符号 |
| 坏跳转打满上限后卡死 | 上限 256 不足 | 升级到 R266（上限 4096） |
| 合法 AOT 序言被误判为坏跳转 | 把 `vm_read` 失败当作全 0 | 升级到 R262 及以后（收紧为 PC 与 `pc-4` 均可读且全 0） |

## 提交日志时附上这些

1. 宿主日志全文（含 `[host][R266]` banner 与 `PatchAll` 行）
2. 崩溃前最后 50 行 `[R261]` / `[R260]` / `[R262]` / `[R264]` 记录
3. 设备型号与 iOS 版本（例如 `iPad16,3 / iOS 18.6`）
4. 包名/构建号（如 `BUILD=5539fd131e3b`）
5. 是否开启 JIT、侧载方式、IPA 是否二次加密

## 构建期自检

`src/mono_host/build_ios.sh` 会做以下强制校验，任一失败都不会产出 `.dylib`：

- `mono_jit_init` / `mono_domain_assembly_open` / `mono_runtime_invoke` / `mono_gc_collect`
- `DobbyHook` / `DobbyPrepare` / `DobbyDestroy`
- `_SystemNative_IsATty`
- `kernel32` no-op stub 全套符号
- `BEPINEX_CORE_DIR`、`dotnet` 与 Cecil 补丁工具齐备
- 产物目录仅有一个 `.dylib`
| `[R284-M]`（沿用 `[R283-M]` 标签） | `WrapToIl2Cpp ENTER` / `IME ctor ENTER` / `MoveNext ENTER` / `MoveNext RET=1/0`：有 ENTER 无 MoveNext = Unity 未驱动协程；有 RET=0/1 = 协程在跑，查 `PreloadManager` |
| `[R283-IMG]` | 启动期 dyld 镜像基址表，配合 `[R277] fp#... [R283] <镜像>+0x<偏移>` 定位 t0 停帧代码归属 |
