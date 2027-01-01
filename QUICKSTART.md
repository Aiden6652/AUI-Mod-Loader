# 快速上手

> 适用于已开启 JIT 的非越狱 iOS 设备（iPad / iPhone），以及一台用于注入重签的 macOS 或 Windows 电脑。
> 当前仍为开发版，产物仅供调试，不是发布候选。

[English](QUICKSTART.en.md) · [한국어](QUICKSTART.ko.md)

## 1. 拿宿主 dylib

从本仓库 GitHub Actions 的 **iOS 交叉编译 (arm64)** 工作流下载 artifact `nebula-il2cpp-host-ios`，解压得到 `libnebula_standard.dylib`。

也可以本地编译（需 macOS + Xcode iPhoneOS SDK）：

```bash
bash scripts/build_mono_ios.sh
bash src/mono_host/build_ios.sh "$HOME/mono-installs"
```

## 2. 准备脱壳 IPA

需要目标游戏的**脱壳（已解密）IPA**，并且未做二次加密。把 `libnebula_standard.dylib` 和 BepInEx 目录（`BepInEx/core/`、`BepInEx/plugins/` 等）准备好。

## 3. 注入并重签

```bash
./tools/inject.sh <脱壳IPA>
```

签名 entitlement 必须包含：

- `com.apple.private.skip-library-validation`：否则 iOS 拒绝加载注入的 dylib，表现为游戏能开但模组无效果
- `get-task-allow`：允许调试器附加以开启 JIT

用 SideStore / Sideloadly / LiveContainer 等侧载安装。

## 4. 开启 JIT 并启动

启动时附加调试器以让系统置 `CS_DEBUGGED`，iOS 随之允许 JIT（可用已配好的 StikDebug 脚本 `scripts/StikDebug-Nebula.js` 或等价调试器附加方式）。

## 5. 看日志

宿主日志走 syslog 与设备 `Documents/` 下的日志文件。真机验收时重点看这些标记：

| 标记 | 含义 |
|---|---|
| `[host][R277]` | 当前宿主版本 banner |
| `[R294] 心跳` / `[R283-M]` / `[R283-IMG]` | 只读 vsync 心跳；`[R283-M] WrapToIl2Cpp ENTER`、`IME ctor ENTER`、`MoveNext ENTER/RET=1/0` 判断加载协程是否被 Unity 驱动；`[R283-IMG]` 镜像基址表与 fp 链 `<镜像>+0x<偏移>` 定位停帧归属 |
| `[R294] ... method/byname/icall` | 宿主 hlog 打点：`readable` / `methodPointer` / `pageProt,pageMax,share` 定死 baked MethodInfo 可读性与按名重解析结果；BUILD=2732157 为 R294c |
| `[R295] il2cpp 符号` / `[R295] rebind` / `[R295] op_Inequality baked` | 通用 MethodInfo 重绑定与静态运算符兜底打点；BUILD=e8d09e6 为 R295 |
| `[R294/R295] GameObject/Object 按名重解析兜底` | R296 清理后 CI 日志文案（原 `[R294] GameObject icall 直调` 已不准，整条 icall 分支已移除） |
| `[R278] t0 pulse` | 每轮 125×8ms 读 Unity 主线程 PC，统计 unique_pc 与 top5，区分在跑帧与停帧 |
| `[R277] 分组` | 按 `(pc,lr,x16)` 对等待线程分组，给代表线程打 AAPCS64 fp 链与栈顶 8 字，定位主线程等待的锁/端口 |
| `PatchAll seq=... ok=...` | BepInEx 补丁进度（R265 真机为 `seq=339 ok=330`） |
| `Chainloader startup complete` | BepInEx 链加载器完成 |
| `[R261] 取指fault` | W^X 取指异常，由页翻转自愈 |
| `[R270] 坏跳转重定向` / `[R264] LR-4直读` | AOT 坏跳转重定向到真实目标 |
| `[R274] 恢复 target 完整 16 字节 AOT 原指令` | 按 IPA 原字节恢复入口 16 字节，`readback=OK` 后真执行原 AOT 函数 |
| `[R276] 恢复 target 完整 20 字节 AOT 原指令` | 含 `target-4` 的 `adrp x17 → b 0x1a81de0`，`readback=OK` 后原函数完整执行 |
| `[R276] 卡死采样 alive` | 恢复后无限循环每 1s 打全线程 `pc/lr/sp/fp/x16/x17` 与 target-4 起 5 字，定位卡死指令 |
| `[R268]` Cecil 补丁日志 | `TryCast` / `Cast` / `UnboxUnsafe` 的 null `this` 守卫 + `NativeClassPtr` 回退生效 |

出现取指 fault 与坏跳转日志本身不代表崩溃，详细判读见 [日志与排障](docs/TROUBLESHOOTING.md)。

## 常见坑

- **游戏能开、模组没反应**：签名缺 `com.apple.private.skip-library-validation`
- **没能开 JIT**：调试器未附加，或 `get-task-allow` 缺失
- **没找到 BepInEx 目录**：确认 `Documents/BepInEx` 或 IPA 内对应路径已放入 core / plugins
- **不是 OOM**：没有 jetsam / `SIGKILL` 时，取指 fault 与坏跳转属于可自愈异常，不要按内存不足处理

更详细的机制见 [架构设计](docs/ARCHITECTURE.md)。
