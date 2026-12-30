# 快速上手

> 面向非越狱 iOS 设备（iPad / iPhone）+ 调试 JIT，以及注入重签用的 macOS 或 Windows 电脑。
> 当前自愈链为 R261/R265 版本，CI 打包与真机验收进行中，尚无发布候选。

[English](QUICKSTART.en.md) · [한국어](QUICKSTART.ko.md)

## 1. 拿产物

推送 `iceinex` 分支触发 **Ice star (iceinex chain)** 工作流，下载 `iceinex` artifact，解压得到：

```
libiceinex.dylib
iceinex/core/*.dll
iceinex/config/iceinex.cfg
native/libSystem.*.dylib
```

## 2. 准备脱壳 IPA

需要目标游戏的**脱壳（已解密）IPA**。把 `libiceinex.dylib` 注入 `*.app/`，并把 `iceinex/core/` 拷到 `*.app/iceinex/core/`（只读 bundle，宿主首次启动同步到 `Documents/iceinex/core`）。

## 3. 重签

签名必须包含：

- `com.apple.private.skip-library-validation`：否则 iOS 拒绝加载注入的 dylib
- `dynamic-codesigning`：允许调试 JIT 所需的代码签名映射

用 SideStore / Sideloadly / LiveContainer 侧载安装。

## 4. 开启 JIT 并启动

附加调试器（StikDebug / debugserver）让系统置 `CS_DEBUGGED` 后再启动 App。宿主默认等待 60 秒，可用 `BEPINEX6_JIT_WAIT_MS` 调整；`BEPINEX6_IOS_UNITY_FRAMEWORK` 可手动指定 UnityFramework 路径。

## 5. 放插件与看日志

- 插件放 `$HOME/Documents/iceinex/plugins/`，配置在 `$HOME/Documents/iceinex/config/`
- 宿主日志：`$HOME/Documents/iceinex/iceinex-host.log`（`.prev` 轮转保留上一次崩溃现场）
- 异常日志落 `Documents/BepInEx`

日志关键标记：

| 标记 | 含义 |
|---|---|
| `chained crash handlers installed` | R261 W^X 取指 fault + R265 坏跳转重定向已启用 |
| `[R261] 取指fault #N` | W^X 页无 X，已翻回 R-X 自愈 |
| `[R265] 坏跳转重定向 kind=...` | PC 已修正到真实 AOT 目标，`(n=%d/256)` 为当前计数 |
| `[iceinex] ReadCode FAILED` | `vm_read` 读 execute-only 页失败，需查页保护 |

## 常见坑

- **游戏能开、模组没效果**：签名缺 `com.apple.private.skip-library-validation`，或未附加调试器开 JIT
- **宿主卡在等待 JIT**：60 秒内没等到 `CS_DEBUGGED`，检查侧载方式与调试器附加时机
- **找不到 `global-metadata.dat`**：不同 Unity 版本布局不同，`IOSNative.FindGlobalMetadata()` 已做多布局搜索
- **不是 OOM**：没有 jetsam / `SIGKILL` 时，取指 fault 与坏跳转是可自愈异常，不要按内存不足处理

机制细节见 [移植清单](PORTING.md)。
