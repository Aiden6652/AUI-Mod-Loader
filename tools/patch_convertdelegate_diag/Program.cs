// R235 (零行为改变·纯诊断插桩): 精确定位 ConvertDelegate<UnityAction`2> 的 NRE 行。
// R232/R233/R234 三版真机均崩同一处:
//   Error loading [NebulaLoader]: NRE at Il2CppInterop.Runtime.DelegateSupport.ConvertDelegate[UnityAction`2]
//   <- UnityEngine.Events.UnityAction`2.op_Implicit <- Nebula.NebulaPlugin.LoadInternal
// R233 已把 122,649 处 interop cctor 的 ByToken 全量改按名解析, R234 已确认 [R134-CLOSED]=NONZERO,
// 但 NRE 仍在 -> 说明 null 来自 ConvertDelegate 内部某个具体环节, 不再静态猜测, 插桩一次钉死。
// 插桩点(全部栈中立, 不改参数/返回值/分支/执行顺序):
//   classPtr / il2cpp_class_get_type / internal_from_handle / GetMethod("Invoke") /
//   GetParameters / GetOrCreateNativeToManagedTrampoline / 最终 Il2CppSystem.Delegate
// 幂等: 方法体内出现 [R235-DIAG] 即跳过。原子写回。
using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R235-DIAG]";
    static MethodReference writeLine, concat, intPtrToString, objectToString;
    static int injected = 0;

    static Instruction InsertBefore(ILProcessor il, Instruction anchor, Instruction ins)
    { il.InsertBefore(anchor, ins); return ins; }

    // 栈中立块: 入口栈顶为 IntPtr, 出口栈顶仍为同一 IntPtr (S+1 -> S+1), 返回 WriteLine 指令
    static Instruction InjectIntPtr(ILProcessor il, Instruction anchor, string name, bool before)
    {
        var s = il.Create(OpCodes.Dup);
        var toString = il.Create(OpCodes.Call, intPtrToString);
        var prefix = il.Create(OpCodes.Ldstr, TAG + " " + name + "=");
        var cat = il.Create(OpCodes.Call, concat);
        var wl = il.Create(OpCodes.Call, writeLine);
        var seq = new[] { s, toString, prefix, cat, wl };
        foreach (var ins in seq)
        {
            if (before) il.InsertBefore(anchor, ins);
            else { il.InsertAfter(anchor, ins); anchor = ins; }
        }
        injected++;
        return wl;
    }

    // 栈中立且 null 安全的块: 入口栈顶为 object, 出口栈顶仍为同一 object (S+1 -> S+1)
    //   dup; brtrue Ln; ldstr "NULL"; br Le;
    //   Ln: ldstr "NONNULL";
    //   Le: WriteLine;
    // 不调用任何 ToString, 零副作用, 绝不在诊断代码里二次崩。
    static Instruction InjectObject(ILProcessor il, Instruction anchor, string name, bool before)
    {
        var wlOk = il.Create(OpCodes.Call, writeLine);
        var dup0 = il.Create(OpCodes.Dup);
        var ldOkStr = il.Create(OpCodes.Ldstr, TAG + " " + name + "=NONNULL");
        var brNonNull = il.Create(OpCodes.Brtrue, ldOkStr);
        var ldNullStr = il.Create(OpCodes.Ldstr, TAG + " " + name + "=NULL");
        var brEnd = il.Create(OpCodes.Br, wlOk);
        var seq = new[] { dup0, brNonNull, ldNullStr, brEnd, ldOkStr, wlOk };
        foreach (var ins in seq)
        {
            if (before) il.InsertBefore(anchor, ins);
            else { il.InsertAfter(anchor, ins); anchor = ins; }
        }
        injected++;
        return wlOk;
    }

    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine("用法: patch_convertdelegate_diag <Il2CppInterop.Runtime.dll>"); return 2; }
        string path = args[0];
        if (!System.IO.File.Exists(path)) { Console.Error.WriteLine("[R235] x 文件不存在: " + path); return 2; }
        var mod = ModuleDefinition.ReadModule(path, new ReaderParameters { InMemory = true, ReadWrite = true });
        var iir = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.IL2CPP");
        var m = mod.GetTypes().SelectMany(t => t.Methods).FirstOrDefault(x =>
            x.Name == "ConvertDelegate" && x.HasBody && x.Body.Instructions.Any(i =>
                i.OpCode == OpCodes.Call && i.Operand is MethodReference mr &&
                mr.Name == "il2cpp_class_get_type"));
        if (iir == null || m == null) { Console.Error.WriteLine("[R235] x 找不到 ConvertDelegate 或 IL2CPP"); return 3; }
        if (m.Body.Instructions.Any(i => i.OpCode == OpCodes.Ldstr &&
            ((string)i.Operand ?? "").Contains(TAG)))
        { Console.WriteLine("[R235] 已打过诊断插桩（幂等跳过）"); return 0; }

        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));
        concat = mod.ImportReference(typeof(string).GetMethod("Concat", new[] { typeof(string), typeof(string) }));
        intPtrToString = mod.ImportReference(typeof(IntPtr).GetMethod("ToString", Type.EmptyTypes));
        objectToString = mod.ImportReference(typeof(object).GetMethod("ToString", Type.EmptyTypes));
        var il = m.Body.GetILProcessor();
        var ins = m.Body.Instructions;

        // 1) classPtr = Il2CppClassPointerStore<T>.GetNativeClassPointer(typeof(T)) -> stloc.2
        var stClassPtr = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stloc_2);
        if (stClassPtr == null) { Console.Error.WriteLine("[R235] x 找不到 stloc.2"); return 3; }
        var ld2 = il.Create(OpCodes.Ldloc_2);
        il.InsertAfter(stClassPtr, ld2);
        var wl1 = InjectIntPtr(il, ld2, "classPtr", false);
        il.InsertAfter(wl1, il.Create(OpCodes.Pop));

        // 2) il2cpp_class_get_type(classPtr) -> 返回值在栈顶
        var clsGetType = ins.FirstOrDefault(i => i.OpCode == OpCodes.Call &&
            i.Operand is MethodReference r1 && r1.Name == "il2cpp_class_get_type");
        if (clsGetType == null) { Console.Error.WriteLine("[R235] x 找不到 il2cpp_class_get_type"); return 3; }
        InjectIntPtr(il, clsGetType, "il2cppTypeHandle", false);

        // 3) internal_from_handle 返回值在栈顶, 紧接 ldstr "Invoke"
        var ldInvoke = ins.FirstOrDefault(i => i.OpCode == OpCodes.Ldstr && (string)i.Operand == "Invoke");
        if (ldInvoke == null) { Console.Error.WriteLine("[R235] x 找不到 ldstr Invoke"); return 3; }
        InjectObject(il, ldInvoke, "typeFromHandle", true);

        // 4) stloc.3 = GetMethod("Invoke") 结果
        var stMethod = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stloc_3);
        if (stMethod == null) { Console.Error.WriteLine("[R235] x 找不到 stloc.3"); return 3; }
        var ld3 = il.Create(OpCodes.Ldloc_3);
        il.InsertAfter(stMethod, ld3);
        var wlM = InjectObject(il, ld3, "getMethodInvoke", false);
        il.InsertAfter(wlM, il.Create(OpCodes.Pop));

        // 5) stloc.s V_4 = GetParameters() 结果
        InjectAfterStlocLocal(il, 4, "getParameters");
        // 6) stloc.s V_5 = GetOrCreateNativeToManagedTrampoline() 结果
        InjectAfterStlocLocal(il, 5, "trampoline");
        // 7) stloc.s V_8 = 最终 Il2CppSystem.Delegate
        InjectAfterStlocLocal(il, 8, "il2cppDelegate");

        // 栈平衡自检: 所有 ret 处栈深须为 1 (ConvertDelegate 返回 T)
        if (!VerifyStack(m))
        { Console.Error.WriteLine("[R235] x 插桩后栈校验不过, 拒绝写回"); return 4; }

        string tmp = path + ".r235tmp";
        mod.Write(tmp);
        mod.Dispose();
        System.IO.File.Copy(tmp, path, true);
        System.IO.File.Delete(tmp);
        Console.WriteLine($"[R235] √ ConvertDelegate 诊断插桩完成: {injected} 处, 栈校验通过, 原子写回");
        return 0;
    }

    static void InjectAfterStlocLocal(ILProcessor il, int idx, string name)
    {
        var ins = il.Body.Instructions;
        var st = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stloc_S &&
            i.Operand is VariableDefinition vd && vd.Index == idx);
        if (st == null) throw new InvalidOperationException("找不到 stloc.s V_" + idx);
        var ld = il.Create(OpCodes.Ldloc_S, (VariableDefinition)st.Operand);
        il.InsertAfter(st, ld);
        var wl = InjectObject(il, ld, name, false);
        il.InsertAfter(wl, il.Create(OpCodes.Pop));
    }

    static bool VerifyStack(MethodDefinition m)
    {
        var il = m.Body.Instructions;
        var idx = new System.Collections.Generic.Dictionary<Instruction, int>();
        for (int i = 0; i < il.Count; i++) idx[il[i]] = i;
        var depth = new int[il.Count];
        for (int i = 0; i < il.Count; i++) depth[i] = -1;
        var work = new System.Collections.Generic.Stack<int>();
        work.Push(0); depth[0] = 0;
        while (work.Count > 0)
        {
            int k = work.Pop();
            var ins = il[k];
            int d = depth[k];
            if (ins.OpCode == OpCodes.Ret)
            { if (d != 1) { Console.Error.WriteLine($"[R235] ret@{k} 栈深={d}"); for (int q = Math.Max(0, k - 8); q <= k; q++) Console.Error.WriteLine($"   {q}: {il[q]}"); return false; } continue; }
            if (ins.OpCode == OpCodes.Throw) continue;
            int nd = d + Delta(ins);
            if (nd < 0) { Console.Error.WriteLine($"[R235] 下溢@{k} d={d} delta={Delta(ins)} ins={ins}"); return false; }
            void Go(int t, int dd)
            {
                if (t < 0 || t >= depth.Length) return;
                if (depth[t] == -1) { depth[t] = dd; work.Push(t); }
                else if (depth[t] != dd) throw new InvalidOperationException("栈不一致 @" + t);
            }
            if (ins.OpCode.FlowControl == FlowControl.Branch && ins.Operand is Instruction tb)
            { Go(idx[tb], nd); continue; }
            int cpop = 0;
            if (ins.OpCode.FlowControl == FlowControl.Cond_Branch && ins.Operand is Instruction tc)
            {
                var bn = ins.OpCode.Name;
                cpop = (bn.StartsWith("brtrue") || bn.StartsWith("brfalse")) ? 1 :
                       (bn.StartsWith("beq") || bn.StartsWith("bne") || bn.StartsWith("bge") ||
                        bn.StartsWith("bgt") || bn.StartsWith("ble") || bn.StartsWith("blt")) ? 2 : 0;
                Go(idx[tc], nd - cpop);
            }
            if (ins.OpCode.FlowControl != FlowControl.Branch && k + 1 < il.Count) Go(k + 1, nd - cpop);
        }
        return true;
    }

    static int Delta(Instruction ins)
    {
        var n = ins.OpCode.Name;
        if (ins.OpCode.FlowControl == FlowControl.Branch ||
            ins.OpCode.FlowControl == FlowControl.Cond_Branch) return 0;
        if (n == "dup") return 1;
        if (n == "pop" || n == "throw") return -1;
        if (n == "initobj") return -1;
        if (n.StartsWith("stelem")) return -3;
        if (n.StartsWith("ldelem")) return -1;
        if (n == "add" || n == "sub" || n == "mul" || n == "mul.ovf.un" ||
            n == "add.ovf.un" || n == "sub.ovf.un") return -1;
        if (n.StartsWith("ldc.") || n.StartsWith("ldarg") || n.StartsWith("ldloc") ||
            n == "ldstr" || n == "ldnull" || n == "ldtoken" || n == "sizeof") return 1;
        if (n.StartsWith("stloc") || n.StartsWith("starg") || n.StartsWith("stsfld")) return -1;
        if (n.StartsWith("stind")) return -2;
        if (n == "ldlen" || n == "ldfld" || n == "ldflda" ||
            n.StartsWith("ldind.") || n == "ldobj") return 0;
        if (n == "ldsfld" || n == "ldsflda" || n == "ldftn" || n == "ldvirtftn" ||
            n == "arglist" || n == "ldloca" || n == "ldloca.s") return 1;
        if (n == "stfld") return -2;
        if (n == "ldelema") return -1;
        if (n == "localloc" || n == "newarr" || n.StartsWith("conv.") ||
            n == "box" || n == "unbox" || n == "unbox.any" ||
            n == "isinst" || n == "castclass" || n == "neg" || n == "not" ||
            n == "ckfinite" || n == "nop" || n == "br" || n == "br.s") return 0;
        if (n.StartsWith("br") || n.StartsWith("leave")) return 0;
        if (n == "call" || n == "callvirt" || n == "newobj")
        {
            if (ins.Operand is MethodReference mr)
            {
                if (n == "newobj") return 1 - mr.Parameters.Count;
                int d = (mr.HasThis && !mr.ExplicitThis) ? -1 : 0;
                foreach (var p in mr.Parameters) d--;
                if (mr.ReturnType.FullName != "System.Void") d++;
                return d;
            }
        }
        throw new InvalidOperationException("未处理指令: " + n);
    }
}
