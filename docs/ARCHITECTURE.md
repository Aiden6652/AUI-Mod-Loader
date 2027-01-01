# 架构设计

[English](ARCHITECTURE.en.md) · [한국어](ARCHITECTURE.ko.md)

## 边界

- 游戏本体是 **AOT IL2CPP**，不是 Mono。宿主不做 AOT 重编译，也不替换 `GameAssembly` / `UnityFramework`。
- 自编译 arm64 MonoVM 只给模组 IL 提供 JIT，与游戏 IL2CPP 域通过运行时符号与 interop 程序集桥接。
- 不修改 IPA（除注入 dylib）、不修改模组 DLL、不修改 PC 原生联机。
- 无越狱：不绕过系统保护，只使用苹果为调试预留的 `CS_DEBUGGED` / `MAP_JIT` 路径。

## 启动与加载链

```
注入 libnebula_standard.dylib
  ├─ 宿主构造：符号解析、MonoVM 初始化、dllmap、P/Invoke shim
  ├─ W^X 页翻转与 Dobby shim 就绪
  ├─ 注册 SIGSEGV / SIGBUS 链式处理器（取指 fault + 坏跳转重定向）
  ├─ 加载 BepInEx 托管程序集（core / prebuilt-interop / Cecil 补丁产物）
  └─ 进入 BepInEx 链加载器 → PatchAll → Chainloader startup complete
```

## W^X 与代码页自写

iOS 对可执行页实施 W^X，UnityFramework 的 `__TEXT` 为签名 R-X 页。宿主通过以下组合完成代码页改写：

- **整页匿名化 + 线程冻结**：避免改写过程中其他线程取指；配合 `sys_icache_invalidate` 保证指令缓存一致。
- **`MAP_JIT` 翻转**：`.text` / `.data` 段在 `vm_protect`、`prot=0x3 max=0x7 share=0` 等状态间切换，使用窗口页降低并发竞态。
- **处理器兜底**：取指 fault 时按页属性判断是否需要翻回 RX，上限 4096 次；每次打印 `[R261] 取指fault` 便于定死漏网路径。

## 坏跳转总处置（R260 – R294）
真机中 AOT 代码会被间接劫持，跳到全 0 或垃圾数据页取指。判据逐步收敛为：

| 条件 | 说明 |
|---|---|
| `x16/x17 == PC` | 间接跳转寄存器等于 PC（R270 起 x16 与 x17 均认） |
| `pc_bad260` | PC 与 `pc-4` 均可读且全 0；读失败一律交给 R261 取指 fault，不误抢合法序言 |
| `pc_noexec265` | PC 所在页 `max_protection` 无 `VM_PROT_EXECUTE`，覆盖全 0 与含垃圾数据的非全 0 落点 |
| `pc_udf267` | PC 页可读且 `*(volatile uint32_t *)PC` 高 16 位为 0（ARM64 `UDF` 未定义指令空间），覆盖落在 ASCII/字符串数据页、但页 `max` 含 X 的坏跳转 |
| `r269_pair`（R270 扩至 64 槽） | 同一 `(LR, target)` 命中 ≥2 次即确认坏跳转对，已确认对永不淘汰；合法 JIT W^X 取指 fault 的 `x16/x17` 不等于 PC，不触发 |
| 恢复完整 16 字节 AOT 入口 + 等价重定向 + 卡死采样（R274） | 仅当同时命中 `bl=0x94011ea4` 与目标入口 `add x17,x17,#imm; br x17` 坏跳板时，按已反汇编核对的 IPA `0x1a8e4b8` 原 16 字节（`a9be4ff4 / a9017bfd / 910043fd / aa0003f3`）用 dual-map RW 别名写回并逐条读回校验 + icache flush，修 R273 只恢复前 8 字节残留的 hook 桩尾；随后只把 PC 改成 `LR-4` 解出的真实 `bl` 目标，LR/sp/寄存器全部不动、绝不退回 LR 跳过 AOT 调用，保证与 PC 加载链及联机状态逐指令一致；R276 补恢复 `target-4` 的 `adrp x17`（`0x9025f551` → 原版 `0x17ffce4b`），共 20 字节逐字读回，修 R274 漏恢复 `4B4` 导致的卡死；恢复后置位触发纯 mach 后台线程无限循环每 1s 打全线程 `pc/lr/sp/fp/x16/x17` 及 target-4 起当前 5 字（修 R274 采样 30s 提前过期；不 attach mono/不调 dladdr，死锁也能落盘）；保留全局 65536 上限、PC 漂移节流与收敛诊断 |
| `pc_unmapped270` / `target spin`（R270） | PC 页未映射也认定跳飞；LR 与目标不限 image/共享属性，仅要求 R-X 且目标指令非全 0/UDF；目标瞬时落在 W^X 窗口时 spin 512×100µs 复查，仅在解码或目标持久失败时退回 LR |
| 栈页全 0 / RW 数据页垃圾 | 辅助现场特征 |
| `LR` 在 UnityFramework R-X 页 | 保证可从 `LR-4` 取证 |
| CPU 直读 `LR-4` | 链式处理器中 `vm_read_overwrite` 读 `__TEXT(share=1/prot=5)` 会返回成功却填 0，必须 `*(volatile uint32_t *)(lr-4)` |
| 解 `bl imm26` / `blr Xn` | 把 `ucontext` 的 PC 修正到真实目标，`LR` 不动；不翻页、不改 hook、不碰 AOT 与模组 |

坏跳转重定向上限在 R266 由 256 提到 **4096**，与 R261 取指 fault 上限对齐，避免打满后卡死。

## Dobby shim

- `R60`：Dobby 静态链入主 dylib，否则 chainloader 报 `DllNotFoundException`。
- `R61`：BepInEx6 IL2CPP 的 `DobbyDetour` 用两段式 `DobbyPrepare` / `DobbyCommit`，由 `nebula_dobby_shim.c` 用 `DobbyHook` 包出。
- `R96b`：`DobbyDestroy` 必须是 shim 的 no-op 版，排除上游 `dobby.cpp.o`；否则 `UndoImpl` 调 `DobbyDestroy` → `DobbyCodePatch` 写回签名代码页触发 `SIGSEGV`。
- `R85`：`kernel32.dll` 经 dllmap 指到主 dylib 自身，`GetModuleHandle*` / `GetProcAddress` no-op stub 强制导出。
- `R64c`：`_SystemNative_IsATty` 强制导出，避免 CoreLib P/Invoke 落空。

以上符号在 `build_ios.sh` 中逐项校验，缺项直接拒绝产出。

## Cecil IL 补丁（R266 – R268）

`tools/patch_trycast_classptr` 在构建期对 `Il2CppInterop.Runtime.dll` 做幂等 IL 补丁：

- `Il2CppObjectBase.TryCast<T>()` 与 `UnboxUnsafe<T>()` 在 `Il2CppClassPointerStore<T>.NativeClassPtr == 0` 时，回退调用 `GetNativeClassPointer(typeof(T))` 并回写类指针。
- `TryCast<T>()` / `Cast<T>()` / `UnboxUnsafe<T>()` 入口统一加 `this == null → return default(T)` 守卫，修 `UnityAction`2.op_Addition` 对 null delegate 调用 `Cast` 触发的 NRE；与非 null 路径的 PC 端语义一致。
- **R268 注入顺序**：必须先插 R266 前缀、再插 null `this` 守卫且 `brtrue` 指向前缀首条；否则非 null `this` 会跳过 `NativeClassPtr` 回退（`brtrue -> orig`），R267 真机因此复现 `TryCast[Object]` `ArgumentException`。校验必须在最终 IL 布局上重跑。
- 正常路径通过 `brtrue` 直达原入口，零额外开销。
- 补丁带 IL 栈自检，构建期若 `dotnet` / `BEPINEX_CORE_DIR` / 工具缺失则拒绝产出。

## 已知限制

- 仍无发布候选；真机在 `Chainloader startup complete` 之后仍需继续验证完整启动流程。
- 仿真与桌面冒烟测试不能替代真机验收，AOT 坏跳转与 W^X 竞态只在真机出现。

## MethodInfo 可读性守卫（R125 → R294c）

`vm_region_64` 只返回「≥ 查询地址的第一个 region 起点」，故判据须验 `a <= page < a+sz` 而非 `a == page`，并以 `vm_read_overwrite` 实测 16 字节（含 `methodPointer@+8`）为准；R294c 前两者误判一度使 `il2cpp_runtime_invoke` 恒返回 0。
R295 在此守卫之上增加 `nebula_method_resolve`：`methodPointer==0` 时以 `il2cpp_method_get_name` / `il2cpp_method_get_declaring_type` / `il2cpp_method_get_param_count` + `il2cpp_class_get_method_from_name` 按名重绑定已绑定 `MethodInfo*`；正常路径原样返回。
R296 清理掉 R291–R293 已禁用的 `il2cpp_resolve_icall` 直调死分支，统合为 `EmitBynameRebind`；构建侧统一 `run_patch`，40 个补丁调用与参数完全等价。
