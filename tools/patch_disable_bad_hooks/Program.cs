using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R207] 禁用两个在 iOS arm64 上 detour 错位的元数据 hook（真机 BUILD=640e909 崩溃根治）。
//
// 真机日志铁证（R206）：
//   BUILD=640e909, not registered=0（image 映射 OK），但崩栈：
//     DoorsSystemType.cctor -> GetIl2CppField -> il2cpp_class_get_field_from_name
//       -> Class_GetFieldDefaultValue_Hook.Hook <0x5b>/<0x187>
//       -> MetadataCache_GetTypeInfoFromTypeDefinitionIndex_Hook.Hook <0x53>/<0x9b>
//       -> wrapper_native_0x14ed9c070 -> SIGSEGV (fault 页 0x1cdcc000)
//   语义铁证：查字段名(il2cpp_class_get_field_from_name)绝不可能触发"取字段默认值"hook，
//   两个 hook 的 Original trampoline 都指向同一 native wrapper(0x14ed9c070 出现两次) =>
//   Dobby detour 在 iOS arm64 上 XREF/签名定位错位，装上了坏 trampoline 形成递归坏环。
//   R206 把 GetDefaultValueOverride 恒 false 让 hook 走 Original，反而把执行流送进这个坏环。
//
// 根因：这两个 hook 属 Il2CppInterop 的"注入 enum 类型"元数据增强，AU 游戏自带类不用；
//   且它们的 FindTargetMethod 在 iOS arm64 上靠 XREF/ICall 扫描(R136 已证 Iced x86 解码器
//   解不出 ARM64)定位到错地址 -> detour 写坏 native 函数入口 -> 任何原生元数据查询都跳进坏环。
//
// 修法（真治本·一处覆盖·跨 AU 版本/设备/iOS·不碰用户模组·PC 行为保持）：
//   patch InjectorHelpers.Setup，把这两个 hook 的 `callvirt Hook<T>::ApplyHook()` 改成 `pop`
//   （ldsfld 压 1 个 hook 实例 -> pop 消费 1，栈净零，与原 callvirt 消费 this 等价）。
//   不装 detour => 没有坏 trampoline => il2cpp 原生元数据查询直连正确实现。
//   PC/Win 不在构建链 patch，行为零变化。
//
// 幂等：若目标 callvirt 已全变 pop 则跳过。
// 原子写回：写 .r207tmp 再替换。
// 栈平衡：每处 ldsfld(压1) + pop(弹1) = 净零；无异常处理器影响。
class PatchDisableBadHooks
{
    // 这两个 hook 的静态字段名（InjectorHelpers 里）
    static readonly string[] TARGET_FIELDS = {
        "GetTypeInfoFromTypeDefinitionIndexHook",  // MetadataCache_GetTypeInfoFromTypeDefinitionIndex_Hook
        "GetFieldDefaultValueHook",                // Class_GetFieldDefaultValue_Hook
    };

    static AssemblyDefinition Load(string path) => AssemblyDefinition.ReadAssembly(path,
        new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                               AssemblyResolver = new DefaultAssemblyResolver() });

    static int Main(string[] argv)
    {
        if (argv.Length < 1) { Console.Error.WriteLine("usage: patch_disable_bad_hooks <Il2CppInterop.Runtime.dll>"); return 2; }
        string path = argv[0];
        if (!File.Exists(path)) { Console.Error.WriteLine("[r207] 文件不存在: " + path); return 2; }
        try
        {
            var asm = Load(path);
            var module = asm.MainModule;
            var t = module.GetTypes().FirstOrDefault(x => x.FullName == "Il2CppInterop.Runtime.Injection.InjectorHelpers");
            if (t == null) throw new Exception("找不到 InjectorHelpers");
            var setup = t.Methods.FirstOrDefault(x => x.Name == "Setup" && x.HasBody);
            if (setup == null) throw new Exception("找不到 InjectorHelpers.Setup 方法体");
            var ins = setup.Body.Instructions;

            // 找：ldsfld <目标字段> 紧跟 callvirt ApplyHook
            var toPatch = new System.Collections.Generic.List<Instruction>();
            for (int i = 0; i + 1 < ins.Count; i++)
            {
                var a = ins[i];
                if (a.OpCode != OpCodes.Ldsfld || !(a.Operand is FieldReference fr)) continue;
                if (!TARGET_FIELDS.Contains(fr.Name)) continue;
                var b = ins[i + 1];
                if (b.OpCode == OpCodes.Callvirt && b.Operand is MethodReference mr && mr.Name == "ApplyHook")
                    toPatch.Add(b);
            }

            if (toPatch.Count == 0)
            {
                Console.WriteLine("[r207] 目标 ApplyHook 已全部替换为 pop，跳过（幂等）");
                asm.Dispose();
                return 0;
            }

            // 锚点断言：必须恰好 2 处（两个 hook 各一处），避免版本漂移盲改
            if (toPatch.Count != 2)
                throw new Exception("期望 2 处目标 ApplyHook，实际 " + toPatch.Count + "，拒绝盲改");

            var il = setup.Body.GetILProcessor();
            foreach (var call in toPatch)
                il.Replace(call, Instruction.Create(OpCodes.Pop));   // 栈中立替换

            setup.Body.MaxStackSize = Math.Max(setup.Body.MaxStackSize, 8);

            string tmp = path + ".r207tmp";
            asm.Write(tmp);
            asm.Dispose();
            File.Copy(tmp, path, true);
            File.Delete(tmp);
            Console.WriteLine("[r207] 完成：Setup 中 2 个错位 hook 的 ApplyHook -> pop（不装坏 detour）");
            Console.WriteLine("[r207]   MetadataCache_GetTypeInfoFromTypeDefinitionIndex_Hook: DISABLED");
            Console.WriteLine("[r207]   Class_GetFieldDefaultValue_Hook: DISABLED");
            Console.WriteLine("[r207]   il2cpp 原生元数据查询直连，避开 iOS arm64 坏 trampoline 环");
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine("[r207] !! 补丁失败: " + e); return 1; }
    }
}
