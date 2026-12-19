# AUI Mod Loader

> ## 开发状态（2026-12）
>
> **无 brk 版本暂停开发。** 让应用自己写 UnityFramework 的签名代码页，在 iOS 18.6 / M4 上走不通（真机实测 `vm_write` 154 次全失败）。在不改 IPA、不改模组 DLL、保持 PC 联机一致的约束下，暂时没有别的路。哪天出现能做到 0 brk 的漏洞，再把这个分支捡起来。
>
> **brk 版本继续开发。** R214 把逐条 brk 换成批量代写，真机 4 批 163 个 hook 全部写入、全程未卡死；R215 修了 `Class_FromIl2CppType` 空指针。这条线还在推进，但还没有发布候选。
>
> 仓库和 CI 保持现状。技术细节和走过的死路，见仓库里的调研文档。

在 iOS 上直接跑 Among Us 的 PC 端 BepInEx 模组。无 brk 版本暂停，brk 版本继续开发，没有发布版。

前身是 Nebula-iOS-Port。对标的模组是星云舰（Nebula on the Ship，NOS），一个用 BepInEx 6 + HarmonyX 写的 Among Us 模组。

本项目只做本地客户端的技术研究，与 Innersloth、星云舰作者都没有官方关系，不改官方服务器。

[English](README.en.md) · [한국어](README.ko.md)

## 现在能做什么

- 编出注入用的 dylib，GitHub Actions 上能过
- 把 dylib 注入脱壳后的 IPA，签名、侧载
- 游戏启动时附加上调试器开 JIT，加载 Mono 运行时，把原版 `nebula.dll` 交给 BepInEx 执行

## 现在还做不到什么

真机的完整流程没跑通。到 BepInEx 打补丁那一步能过，但进主菜单之前会 native 崩，音乐相关的桥接还有空指针问题。

所以现在没有可用版本。仓库和 CI 里产出的 dylib 都是调试用的，不是发布候选。

## 怎么运作

不重写游戏逻辑。星云舰是 BepInEx/Harmony 模组，HarmonyX 靠运行时织补丁，而 iOS 默认不给 JIT。做法是往游戏里注入一个 dylib，在里面塞进 Mono 运行时，桥接游戏的 IL2CPP，让原版模组照常在 iOS 上执行。模组代码一行不改，目标是行为和 PC 一致。

- **Mono 嵌入**：dylib 自带 Mono 运行时，给模组提供 JIT
- **IL2CPP 桥接**：运行时查 `libil2cpp` 的符号，读写字段、取方法指针装 hook
- **Hook**：Dobby inline hook。可写的 JIT 页直接写，UnityFramework 签名代码页靠调试器代写（brk）。无 brk 版本暂停，brk 版本（批量代写）继续开发
- **JIT**：靠系统调试器附加到游戏进程。附加后系统给进程 `CS_DEBUGGED`，iOS 随之允许 JIT。这是系统提供给调试用的正规路径
- **APRR / TXM**：按目前的理解，这套做法没有绕过系统保护，只是把苹果为调试预留的口子放开来用

## 联机

早期做过一套 iPad 对 iPad 的自洽联机：协议自己定，动作广播，两端各算各的。这条路已经废除。

现在加载器跑的是 PC 同款模组，模组版本和插件一致就能和 PC 端互通联机。联机能力来自模组本身，加载器里不另做一套。

## 历史

- 前三天：用 C 重写星云舰（NOS），自己做玩法和网络层
- 第四天起：换成现在的 mono 嵌入加载，直接跑原版模组。早期的 C 代码已经从仓库删除，只留 mono 这一套

## 仓库结构

```
src/mono_host/      mono 嵌入宿主：加载 Mono、JIT 探测、启动过渡、GC 看门狗
scripts/            编译和打包脚本
tools/              注入、重签
.github/workflows/  build-ios.yml 编宿主 dylib，build.yml 做冒烟测试
```

## 编译

CI 上跑 `build-ios.yml` 编出 dylib，`build.yml` 做冒烟测试。

本地编译需要 macOS 和 Xcode 的 iPhoneOS SDK，跑 `scripts/build_mono_ios.sh`。

## 注入和签名

```
./tools/inject.sh <脱壳IPA>
```

签名要带 `com.apple.private.skip-library-validation`，否则 iOS 不加载注入的 dylib，表现是游戏能开、但模组完全没效果。

## 第三方组件

宿主 dylib 编译进了几个开源组件，分发时各自带各自的许可证：

- Mono 运行时：MIT
- Dobby（inline hook）：Apache-2.0

模组侧的 BepInEx、HarmonyX、Il2CppInterop 不由本仓库分发，许可证见各自上游。

## 许可证

GPL-3.0-only，见 [LICENSE](LICENSE)。
