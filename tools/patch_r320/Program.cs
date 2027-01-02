// [R320] 一次修两处 Il2CppInterop 托管层的 iOS 加载链中断：
//   A) IL2CPP.GenerateDelegateForMissingICall<T>：UnityEngine.RenderTexture::get_depth
//      icall 在 iOS AOT 被 strip，NOS 的 WideCamera.SetUpShadowCam -> NebulaGameManager..ctor
//      -> PreloadManager.Preload 在此抛 "ICall with signature ... was not resolved"，
//      直接掐断后续 86 个 [NebulaPreprocess] 与 435 条 RPC 注册。
//      补等价原生语义：iOS Metal 渲染深度缓冲固定 24-bit，返回 24 的合法托管委托，
//      仅对这一个精确签名生效，其余 missing icall 保持原异常行为（零掩盖）。
//   B) ClassInjector.RegisterTypeInIl2Cpp(Type,options)：入口幂等只查
//      Il2CppClassPointerStore.GetNativeClassPointer，iOS 上 cctor/反射顺序竞争会让
//      该字段为 0 而 InjectedTypes 已含该类型 -> 类型 cctor 内二次注册抛
//      "already injected"（Nebula.Modules.MetaScreen / Nebula.NebulaManager 实测），
//      中断 NOS 版本界面与全局配置/教程初始化。补 InjectedTypes.Contains 幂等短路。
// 幂等：重复运行检测两个标记并直接返回 0；Cecil 写回后校验所有短分支范围。
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string Tag = "[R320]";
    const string DepthSig = "UnityEngine.RenderTexture::get_depth";

    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine(Tag + " 用法: patch_r320 <Il2CppInterop.Runtime.dll>"); return 2; }
        string path = args[0];
        if (!File.Exists(path)) { Console.Error.WriteLine(Tag + " 找不到 " + path); return 3; }

        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var rp = new ReaderParameters { AssemblyResolver = resolver, ReadWrite = false };
        var asm = AssemblyDefinition.ReadAssembly(path, rp);
        var mod = asm.MainModule;

        var il2cpp = mod.GetType("Il2CppInterop.Runtime.IL2CPP");
        var ci = mod.GetType("Il2CppInterop.Runtime.Injection.ClassInjector");
        var gen = il2cpp?.Methods.FirstOrDefault(m => m.Name == "GenerateDelegateForMissingICall" && m.GenericParameters.Count == 1 && m.HasBody);
        var reg = ci?.Methods.FirstOrDefault(m => m.Name == "RegisterTypeInIl2Cpp" && m.Parameters.Count == 2 && m.HasBody);
        if (gen == null || reg == null) { Console.Error.WriteLine(Tag + " 找不到目标方法"); return 4; }

        bool hasA = gen.Body.Instructions.Any(i => i.OpCode == OpCodes.Ldstr && (string)i.Operand == DepthSig);
        bool hasB = HasInjectedGuard(reg);
        if (hasA && hasB) { Console.WriteLine(Tag + " 补丁已就位（幂等跳过）"); return 0; }

        int nA = 0, nB = 0;
        if (!hasA) nA = PatchA(mod, gen);
        if (!hasB) nB = PatchB(mod, reg);

        CheckStackA(gen);
        // 插入后统一把短分支扩成长分支，写回时绝不因位移越界（Cecil CodeWriter 自动重算偏移）
        WidenShortBranches(gen);
        WidenShortBranches(reg);
        CheckBranches(gen);
        CheckBranches(reg);

        string tmp = path + ".r320.tmp";
        asm.Write(tmp);
        asm.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
        Console.WriteLine(Tag + " ✓ missing icall get_depth→24 (" + nA + " 条指令) + InjectedTypes 幂等短路 (" + nB + " 条指令)");
        return 0;
    }

    static bool HasInjectedGuard(MethodDefinition reg)
    {
        return reg.Body.Instructions.Any(i => i.Operand is MethodReference mr && mr.Name == "Contains" &&
                                              mr.DeclaringType.Name.StartsWith("HashSet`1"));
    }

    static int PatchA(ModuleDefinition mod, MethodDefinition gen)
    {
        var ins = gen.Body.Instructions;
        // 插入点：IL_007B（ldloc.2; ldsfld OpCodes::Ldstr），即动态方法体开始写 "throw Exception" 之前
        int at = -1;
        for (int i = 0; i < ins.Count - 1; i++)
        {
            if (ins[i].OpCode == OpCodes.Ldloc_2 &&
                ins[i + 1].OpCode == OpCodes.Ldsfld &&
                ins[i + 1].Operand is FieldReference fr && fr.Name == "Ldstr")
            { at = i; break; }
        }
        if (at < 0) throw new Exception(Tag + " A: 找不到 GenerateDelegateForMissingICall 动态方法体开头");
        // join：原 IL_00CE（ldloc.1），其后是 ldtoken T / CreateDelegate
        int join = -1;
        for (int i = at; i < ins.Count - 1; i++)
        {
            if (ins[i].OpCode == OpCodes.Ldloc_1 &&
                ins[i + 1].OpCode == OpCodes.Ldtoken)
            { join = i; break; }
        }
        if (join < 0) throw new Exception(Tag + " A: 找不到 CreateDelegate 汇合点");

        var ilGen = gen.Body.GetILProcessor();
        var tStr = mod.TypeSystem.String;
        var tInt = mod.TypeSystem.Int32;
        var opEq = mod.ImportReference(typeof(string).GetMethod("op_Equality", new[] { typeof(string), typeof(string) }));
        var tOpCode = mod.ImportReference(typeof(System.Reflection.Emit.OpCode));
        var tILGen = mod.ImportReference(typeof(System.Reflection.Emit.ILGenerator));
        var fLdcI4 = mod.ImportReference(typeof(System.Reflection.Emit.OpCodes).GetField("Ldc_I4"));
        var fRet = mod.ImportReference(typeof(System.Reflection.Emit.OpCodes).GetField("Ret"));
        var mEmitInt = mod.ImportReference(typeof(System.Reflection.Emit.ILGenerator).GetMethod("Emit", new[] { typeof(System.Reflection.Emit.OpCode), typeof(int) }));
        var mEmitOp = mod.ImportReference(typeof(System.Reflection.Emit.ILGenerator).GetMethod("Emit", new[] { typeof(System.Reflection.Emit.OpCode) }));

        var first = ins[at];
        var targetJoin = ins[join];
        var list = new List<Instruction>
        {
            Instruction.Create(OpCodes.Ldarg_0),
            Instruction.Create(OpCodes.Ldstr, DepthSig),
            Instruction.Create(OpCodes.Call, opEq),
            Instruction.Create(OpCodes.Brfalse, first),
            Instruction.Create(OpCodes.Ldloc_2),
            Instruction.Create(OpCodes.Ldsfld, fLdcI4),
            Instruction.Create(OpCodes.Ldc_I4, 24),
            Instruction.Create(OpCodes.Callvirt, mEmitInt),
            Instruction.Create(OpCodes.Ldloc_2),
            Instruction.Create(OpCodes.Ldsfld, fRet),
            Instruction.Create(OpCodes.Callvirt, mEmitOp),
            Instruction.Create(OpCodes.Br, targetJoin)
        };
        foreach (var x in list) ilGen.InsertBefore(first, x);
        return list.Count;
    }

    static int PatchB(ModuleDefinition mod, MethodDefinition reg)
    {
        var ins = reg.Body.Instructions;
        // 找入口幂等检查：call GetNativeClassPointer ... call op_Inequality; brfalse.s IL_00b0
        int brIdx = -1;
        for (int i = 0; i < ins.Count - 3; i++)
        {
            if (ins[i].OpCode == OpCodes.Call && ins[i].Operand is MethodReference m0 &&
                m0.Name == "GetNativeClassPointer" &&
                ins[i + 1].OpCode == OpCodes.Ldsfld && ins[i + 1].Operand is FieldReference f0 && f0.Name == "Zero" &&
                ins[i + 2].OpCode == OpCodes.Call && ins[i + 2].Operand is MethodReference m1 && m1.Name == "op_Inequality" &&
                (ins[i + 3].OpCode == OpCodes.Brfalse || ins[i + 3].OpCode == OpCodes.Brfalse_S))
            { brIdx = i + 3; break; }
        }
        if (brIdx < 0) throw new Exception(Tag + " B: 找不到 RegisterTypeInIl2Cpp 入口幂等检查");
        var br = ins[brIdx];
        var origTarget = (Instruction)br.Operand;
        br.OpCode = OpCodes.Brfalse; // 长分支，避免插桩后偏移越界

        var fInjected = mod.ImportReference(ciInjectedField(mod));
        var mGetFullName = mod.ImportReference(typeof(Type).GetProperty("FullName").GetGetMethod());
        var mContains = mod.ImportReference(typeof(HashSet<string>).GetMethod("Contains", new[] { typeof(string) }));
        var ilGen = reg.Body.GetILProcessor();
        var list = new List<Instruction>
        {
            Instruction.Create(OpCodes.Ldsfld, fInjected),
            Instruction.Create(OpCodes.Ldarg_0),
            Instruction.Create(OpCodes.Callvirt, mGetFullName),
            Instruction.Create(OpCodes.Callvirt, mContains),
            Instruction.Create(OpCodes.Brfalse, origTarget),
            Instruction.Create(OpCodes.Ret)
        };
        Instruction anchor = br;
        foreach (var x in list) { ilGen.InsertAfter(anchor, x); anchor = x; }
        return list.Count;
    }

    static FieldDefinition ciInjectedField(ModuleDefinition mod)
    {
        var ci = mod.GetType("Il2CppInterop.Runtime.Injection.ClassInjector");
        return ci.Fields.First(f => f.Name == "InjectedTypes");
    }

    static void WidenShortBranches(MethodDefinition m)
    {
        foreach (var i in m.Body.Instructions)
        {
            switch (i.OpCode.Code)
            {
                case Code.Br_S: i.OpCode = OpCodes.Br; break;
                case Code.Brfalse_S: i.OpCode = OpCodes.Brfalse; break;
                case Code.Brtrue_S: i.OpCode = OpCodes.Brtrue; break;
                case Code.Leave_S: i.OpCode = OpCodes.Leave; break;
                case Code.Blt_S: i.OpCode = OpCodes.Blt; break;
                case Code.Ble_S: i.OpCode = OpCodes.Ble; break;
                case Code.Bgt_S: i.OpCode = OpCodes.Bgt; break;
                case Code.Bge_S: i.OpCode = OpCodes.Bge; break;
                case Code.Beq_S: i.OpCode = OpCodes.Beq; break;
                case Code.Bne_Un_S: i.OpCode = OpCodes.Bne_Un; break;
                case Code.Blt_Un_S: i.OpCode = OpCodes.Blt_Un; break;
                case Code.Ble_Un_S: i.OpCode = OpCodes.Ble_Un; break;
                case Code.Bgt_Un_S: i.OpCode = OpCodes.Bgt_Un; break;
                case Code.Bge_Un_S: i.OpCode = OpCodes.Bge_Un; break;
            }
        }
    }

    static void CheckBranches(MethodDefinition m)
    {
        var ins = m.Body.Instructions;
        foreach (var i in ins)
        {
            if (!(i.Operand is Instruction t)) continue;
            int d = t.Offset - i.Offset;
            if ((i.OpCode.Code == Code.Br_S || i.OpCode.Code == Code.Brfalse_S || i.OpCode.Code == Code.Brtrue_S ||
                 i.OpCode.Code == Code.Blt_S || i.OpCode.Code == Code.Bge_S || i.OpCode.Code == Code.Leave_S) &&
                (d < -128 || d > 127))
                throw new Exception(Tag + " " + m.Name + " @" + i.Offset.ToString("X4") + " 短分支越界 d=" + d);
        }
    }

    static void CheckStackA(MethodDefinition gen)
    {
        // 验证插入段：brfalse 前净 +1(bool)，brfalse 消耗；两路径到 join 均净 0
        var ins = gen.Body.Instructions;
        int k = -1;
        for (int j = 0; j < ins.Count; j++)
            if (ins[j].OpCode == OpCodes.Ldstr && (string)ins[j].Operand == DepthSig) { k = j; break; }
        if (k < 1) throw new Exception(Tag + " A: 校验时找不到插入段");
        int depth = 0;
        for (int j = k - 1; j <= k + 10; j++)
        {
            var i = ins[j];
            if (i.OpCode == OpCodes.Ldarg_0 || i.OpCode == OpCodes.Ldloc_2 || i.OpCode == OpCodes.Ldsfld ||
                i.OpCode == OpCodes.Ldc_I4 || i.OpCode == OpCodes.Ldstr) depth++;
            else if (i.OpCode == OpCodes.Call || i.OpCode == OpCodes.Callvirt)
            {
                var mr = (MethodReference)i.Operand;
                int na = mr.Parameters.Count + (mr.HasThis ? 1 : 0);
                depth = depth - na + (mr.ReturnType.MetadataType == MetadataType.Void ? 0 : 1);
            }
            else if (i.OpCode == OpCodes.Brfalse) depth--;
            if (depth < 0) throw new Exception(Tag + " A: 插入段栈下溢 j=" + j + " k=" + k + " op=" + i.OpCode + " operand=" + i.Operand + " mr=" + ((i.Operand is MethodReference mrm) ? (mrm.Parameters.Count + "," + mrm.HasThis + "," + mrm.ReturnType.MetadataType) : ""));
        }
        if (depth != 0) throw new Exception(Tag + " A: 插入段栈不平衡 depth=" + depth);
    }
}
