using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R305] R304 真机：AssetBundle 平台转换已生效，Build target=5 消失；但模组先卡在
//   NebulaPlugin.LoadInternal -> ConvertDelegate[UnityAction`2]
//   -> DelegateSupport.GenerateNativeToManagedTrampoline
//   -> Il2CppSystem.Reflection.MethodBase.GetParameters() 抛 Il2CppException。
// 反编译 Il2CppInterop v1.6.0 源码确认：
//   var nativeParameters = nativeMethod.GetParameters();
// 赋值之后整个方法从未读取 nativeParameters（纯死代码），却踩了 iOS 上
// il2cpp_runtime_invoke(RuntimeMethodInfo::GetParameters) 的坏链。
// 真修：把 ldarg.0 + callvirt GetParameters 两条指令整体替换为 ldnull，
// 保留后续 stloc，栈效果逐字等价；不改任何参数/返回值/分支语义，
// 零跳过、零伪造，不动 IPA / 模组 dll / PC 原生联机。
class PatchR305
{
    static int Main(string[] args)
    {
        if (args.Length < 1 || !File.Exists(args[0]))
        {
            Console.Error.WriteLine("[R305] 用法: patch_r305 <Il2CppInterop.Runtime.dll>");
            return 1;
        }
        string path = args[0];
        var asm = AssemblyDefinition.ReadAssembly(path, new ReaderParameters { ReadWrite = false, InMemory = true });
        var mod = asm.MainModule;

        var ds = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        if (ds == null) throw new Exception("[R305] 找不到 DelegateSupport");
        var m = ds.Methods.FirstOrDefault(x => x.Name == "GenerateNativeToManagedTrampoline" &&
                                               x.Parameters.Count == 3 &&
                                               x.Parameters[0].ParameterType.FullName == "Il2CppSystem.Reflection.MethodInfo");
        if (m == null) throw new Exception("[R305] 找不到 GenerateNativeToManagedTrampoline");

        int patched = 0;
        var il = m.Body.GetILProcessor();
        foreach (var ins in m.Body.Instructions.ToArray())
        {
            if (ins.OpCode != OpCodes.Callvirt || !(ins.Operand is MethodReference mr) ||
                mr.Name != "GetParameters" ||
                !mr.DeclaringType.FullName.StartsWith("Il2CppSystem.Reflection.")) continue;

            // 向前跳过可能的 nop 找加载 nativeMethod 的 ldarg.0
            Instruction ldarg = ins.Previous;
            while (ldarg != null && ldarg.OpCode == OpCodes.Nop) ldarg = ldarg.Previous;
            if (ldarg == null || ldarg.OpCode != OpCodes.Ldarg_0)
                throw new Exception("[R305] GetParameters 前不是 ldarg.0: " + (ldarg == null ? "null" : ldarg.ToString()));
            var next = ins.Next;
            bool isStloc = next != null && (next.OpCode == OpCodes.Stloc || next.OpCode == OpCodes.Stloc_S ||
                                            next.OpCode == OpCodes.Stloc_0 || next.OpCode == OpCodes.Stloc_1 ||
                                            next.OpCode == OpCodes.Stloc_2 || next.OpCode == OpCodes.Stloc_3);
            bool isPop = next != null && next.OpCode == OpCodes.Pop;
            if (!isStloc && !isPop)
                throw new Exception("[R305] GetParameters 后既不是 stloc 也不是 pop: " + (next == null ? "null" : next.ToString()));

            if (isPop)
            {
                // 基线 IL: ldarg.0; callvirt GetParameters; pop —— 返回值直接丢弃，整段删除（栈净 0）
                il.Remove(ldarg);
                il.Remove(ins);
                il.Remove(next);
                Console.WriteLine("[R305] + GenerateNativeToManagedTrampoline: 删除 ldarg.0 + callvirt GetParameters + pop（死代码）");
            }
            else
            {
                // stloc 变体：ldarg.0 + callvirt -> ldnull，栈效果等价
                il.Replace(ldarg, il.Create(OpCodes.Ldnull));
                il.Remove(ins);
                Console.WriteLine("[R305] + GenerateNativeToManagedTrampoline: ldarg.0 + callvirt GetParameters -> ldnull（死代码）");
            }
            patched++;
        }

        if (patched == 0)
        {
            bool stillHas = m.Body.Instructions.Any(i => i.OpCode == OpCodes.Callvirt &&
                i.Operand is MethodReference r && r.Name == "GetParameters" &&
                r.DeclaringType.FullName.StartsWith("Il2CppSystem.Reflection."));
            if (stillHas)
                throw new Exception("[R305] 仍存在 nativeMethod.GetParameters() 调用但未匹配预期 IL 形态");
            Console.WriteLine("[R305] 幂等跳过：已无 nativeMethod.GetParameters() 死调用");
            return 0;
        }

        var tmp = path + ".r305.tmp";
        asm.Write(tmp); asm.Dispose();
        File.Replace(tmp, path, null);
        Console.WriteLine($"[R305] √ 已移除 {patched} 处死反射调用，栈效果等价，汇总={patched}");
        return 0;
    }
}
