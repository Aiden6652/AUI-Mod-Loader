using System;
using System.IO;
using System.Linq;
using System.Reflection;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R317] 真机 R315：进游戏后点玩家/颜色标签交互极卡，日志反复抛：
//   System.TypeInitializationException: Nebula.Modules.Cosmetics.NebulaPlayerTab..cctor
//   ---> System.InvalidProgramException: Invalid IL code in (wrapper dynamic-method)
//        NebulaPlayerTab:Invoker_VoidThisVector2Byte&Byte&
//        (intptr, Il2CppMethodInfo*, intptr, intptr*, intptr*): IL_0035: calli 0x0000000d
//        at ClassInjector.CreateInvoker -> RegisterTypeInIl2Cpp[NebulaPlayerTab]
//   (下游连锁: ColorTabEnablePatch.Prefix -> TryGetComponent<NebulaPlayerTab> ->
//    MakeGenericMethod 抛 Il2CppException，每开一次标签都触发异常+打堆栈。)
//
// 根因(本地 Mono 实测复现铁证)：TrampolineHelpers.NativeType 对 byref 值类型
//   (Boolean& / Byte&) 返回 <T>& 本身，而 ClassInjector.CreateInvoker 的参数
//   压栈循环与 EmitCalli 签名都直接用该返回值，于是 DynamicMethod 里生成
//   `ldobj System.Byte&` + `calli(... Byte&, Byte&)`。ECMA-335 不允许 ldobj
//   的 typeTok 为 byref；桌面 Mono 报 "Cannot get TypeToken for a ByRef type"，
//   iOS 自编译 Mono JIT 校验器报 InvalidProgramException: IL_xxxx: calli。
//   后果：所有含 ref byte / ref bool 参数的注入类型（含 NebulaPlayerTab）注册失败。
//
// 真修(0降级·跨版本/设备·PC 语义等价)：只改 CreateInvoker 使用的两处 byref 类型
//   规范化 —— NativeType(T) 返回 IsByRef 时统一按 IntPtr 处理：
//   ① 参数压栈循环 (0139 后)：V_6.IsByRef -> V_6 = typeof(IntPtr)，
//      使 `V_6 != IntPtr` 为 false，跳过第二次 `ldobj <T>&`，只压 args[i] 的指针；
//   ② <CreateInvoker>b__25_0：IsByRef 时返回 typeof(IntPtr)，
//      使 EmitCalli 签名与压栈完全一致。
//   语义与官方完全相同（byref 在 native 调用约定下本就是传递指针），
//   但 IL 合法、Mono 校验器可接受；不动 TrampolineHelpers.NativeType 本体，
//   CreateTrampoline / DelegateSupport 等其它调用点一字不变。
//   幂等、零跳过、不改模组 dll / IPA / PC 原生联机。
class PatchR317
{
    static int Main(string[] args)
    {
        if (args.Length < 1 || !File.Exists(args[0]))
        {
            Console.Error.WriteLine("[R317] 用法: patch_r317 <Il2CppInterop.Runtime.dll>");
            return 1;
        }
        string path = args[0];
        var asm = AssemblyDefinition.ReadAssembly(path, new ReaderParameters { ReadWrite = false, InMemory = true });
        var mod = asm.MainModule;

        var ci = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.Injection.ClassInjector");
        if (ci == null) throw new Exception("[R317] 找不到 ClassInjector");
        var createInvoker = ci.Methods.FirstOrDefault(m => m.Name == "CreateInvoker" && m.Parameters.Count == 1);
        if (createInvoker == null) throw new Exception("[R317] 找不到 CreateInvoker(MethodInfo)");
        var lambdaClass = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.Injection.ClassInjector/<>c");
        if (lambdaClass == null) throw new Exception("[R317] 找不到 ClassInjector/<>c");
        var lambda = lambdaClass.Methods.FirstOrDefault(m => m.Name == "<CreateInvoker>b__25_0");
        if (lambda == null) throw new Exception("[R317] 找不到 <CreateInvoker>b__25_0");

        var getIsByRef = mod.ImportReference(typeof(Type).GetMethod("get_IsByRef"));
        var getTypeFromHandle = mod.ImportReference(typeof(Type).GetMethod("GetTypeFromHandle"));
        var intPtrRef = mod.ImportReference(typeof(IntPtr));

        // ---- ① CreateInvoker 参数压栈循环的 NativeType 结果规范化 ----
        var nativeCall = createInvoker.Body.Instructions.FirstOrDefault(i =>
            i.OpCode == OpCodes.Call && i.Operand is MethodReference mr &&
            mr.Name == "NativeType" &&
            mr.DeclaringType.FullName == "Il2CppInterop.Runtime.Injection.TrampolineHelpers" &&
            i.Next != null && i.Next.OpCode == OpCodes.Stloc_S &&
            i.Next.Operand is VariableDefinition v && v.Index == 6);
        if (nativeCall == null) throw new Exception("[R317] 找不到 CreateInvoker 参数 NativeType -> stloc.s V_6");
        var v6 = (VariableDefinition)nativeCall.Next.Operand;
        var afterV6 = nativeCall.Next.Next;
        if (afterV6 == null) throw new Exception("[R317] stloc.s V_6 后无指令");

        bool patchedLoop = false;
        if (!createInvoker.Body.Instructions.Any(i => i.Operand is MethodReference r && r.Name == "get_IsByRef"))
        {
            var il = createInvoker.Body.GetILProcessor();
            il.InsertBefore(afterV6, il.Create(OpCodes.Ldloc_S, v6));
            il.InsertBefore(afterV6, il.Create(OpCodes.Callvirt, getIsByRef));
            il.InsertBefore(afterV6, il.Create(OpCodes.Brfalse_S, afterV6));
            il.InsertBefore(afterV6, il.Create(OpCodes.Ldtoken, intPtrRef));
            il.InsertBefore(afterV6, il.Create(OpCodes.Call, getTypeFromHandle));
            il.InsertBefore(afterV6, il.Create(OpCodes.Stloc_S, v6));
            patchedLoop = true;
        }

        // ---- ② EmitCalli 签名的 lambda 规范化 ----
        var ret = lambda.Body.Instructions.LastOrDefault(i => i.OpCode == OpCodes.Ret);
        if (ret == null) throw new Exception("[R317] <CreateInvoker>b__25_0 无 ret");
        bool patchedLambda = false;
        if (!lambda.Body.Instructions.Any(i => i.Operand is MethodReference r && r.Name == "get_IsByRef"))
        {
            var il2 = lambda.Body.GetILProcessor();
            // 进入插入段时栈顶为原 Type（深度 1），退出时仍为 1 个 Type：
            //   dup; callvirt get_IsByRef; brfalse.s ret; pop; ldtoken IntPtr; call GetTypeFromHandle; ret
            il2.InsertBefore(ret, il2.Create(OpCodes.Dup));
            il2.InsertBefore(ret, il2.Create(OpCodes.Callvirt, getIsByRef));
            il2.InsertBefore(ret, il2.Create(OpCodes.Brfalse_S, ret));
            il2.InsertBefore(ret, il2.Create(OpCodes.Pop));
            il2.InsertBefore(ret, il2.Create(OpCodes.Ldtoken, intPtrRef));
            il2.InsertBefore(ret, il2.Create(OpCodes.Call, getTypeFromHandle));
            patchedLambda = true;
        }

        if (!patchedLoop && !patchedLambda)
        {
            Console.WriteLine("[R317] 幂等跳过：byref 参数已按 IntPtr 规范化");
            asm.Dispose();
            return 0;
        }
        if (patchedLoop != patchedLambda)
            throw new Exception("[R317] 两处补丁状态不一致，拒绝产出");

        // 栈与形态自检
        var seq = new[] { OpCodes.Ldloc_S, OpCodes.Callvirt, OpCodes.Brfalse_S, OpCodes.Ldtoken };
        var cur = nativeCall.Next.Next; // 原 stloc.s V_6 之后 = 插入段起点
        foreach (var op in seq)
        {
            if (cur == null || cur.OpCode != op)
                throw new Exception("[R317] CreateInvoker 插入后形态校验失败");
            cur = cur.Next;
        }
        if (ret.Previous?.OpCode != OpCodes.Call ||
            ret.Previous?.Previous?.OpCode != OpCodes.Ldtoken ||
            ret.Previous?.Previous?.Previous?.OpCode != OpCodes.Pop)
            throw new Exception("[R317] lambda 插入后形态校验失败");

        // Cecil 写回不会自动拓宽短分支：插入段把原 br.s(目标 d=127) 推到 >127，
        // 必须把两个被改方法的全部短分支显式放宽为长分支，否则目标令牌被写坏。
        WidenShortBranches(createInvoker);
        WidenShortBranches(lambda);

        var tmp = path + ".r317.tmp";
        asm.Write(tmp);
        asm.Dispose();
        File.Replace(tmp, path, null);
        Console.WriteLine("[R317] √ CreateInvoker byref 参数统一按 IntPtr 传递，消除 ldobj <T>& 非法 IL");
        return 0;
    }

    static void WidenShortBranches(MethodDefinition m)
    {
        foreach (var ins in m.Body.Instructions)
        {
            if (ins.OpCode.OperandType != OperandType.ShortInlineBrTarget) continue;
            string longName = ins.OpCode.Name.Substring(0, ins.OpCode.Name.Length - 2);
            var field = typeof(OpCodes).GetField(longName, BindingFlags.Public | BindingFlags.Static | BindingFlags.IgnoreCase);
            if (field == null) throw new Exception("[R317] 找不到长分支 " + longName);
            ins.OpCode = (OpCode)field.GetValue(null);
        }
    }
}
