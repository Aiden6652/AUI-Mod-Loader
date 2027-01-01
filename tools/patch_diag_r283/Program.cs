// R283 纯诊断插桩（0 行为改变）：钉死 NOS 加载协程到底有没有被 Unity 驱动。
// 真机 R282 铁证：
//   - NebulaLog.txt 只有 37 字节文件头，NOS 自身日志一行未写；
//   - [R277] 已出现 CollectionExtensions.WrapToIl2Cpp -> Il2CppManagedEnumerator 注册，
//     说明 LoadPatch.Prefix 执行到了 StartCoroutine(WrapToIl2Cpp(CoLoadNebula(...)))；
//   - [R282] pause:false 已真调、_displayLink paused=0、vsync 120Hz 到主线程，
//     但 [R278] t0 仍 107/125 次停在 mach_msg2_trap；
//   - LoadPatch.cs 的 CoLoadNebula state=0 创建 NebulaLogo 后按 Time.deltaTime 淡入，
//     第一帧 p=1 -> alpha=0（全黑）；要到 IL_0614 才 MoveNext PreloadManager.CoLoad()
//     并写 NOS 日志。若 Unity 不驱动协程，画面必黑且 NebulaLog.txt 必只有文件头。
// 本工具只在 BepInEx.Unity.IL2CPP.dll 的 4 个托管立足点插纯标签 Console.WriteLine，
// 不改任何控制流/参数/返回值，全部栈中立（入口栈 0 -> 出口栈 0；MoveNext 出口保留 bool）。
// 与 R237 已真机验证的 [R237-DIAG] 同一引用 scope 与落盘通道（[mono-out] -> nebula_host.txt）。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R283-M]";
    static MethodReference writeLine;

    static bool Already(MethodDefinition m)
    {
        return m.HasBody && m.Body.Instructions.Any(i =>
            i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.StartsWith(TAG + " "));
    }

    // [R284] 修 R283 非法 IL：Console.WriteLine(string) 返回 void，
    // ldstr(+1) + call void(-1) 净栈深已是 0，绝不能多插 pop（R127 同族错误）。
    // 入口栈空 -> 出口栈空。
    static void InjectEntry(ILProcessor il, string label)
    {
        var first = il.Body.Instructions[0];
        il.InsertBefore(first, il.Create(OpCodes.Ldstr, TAG + " " + label));
        il.InsertBefore(first, il.Create(OpCodes.Call, writeLine));
        Console.WriteLine("[R284] + 入口 " + label + "（栈中立 0->0，无 pop）");
    }

    // MoveNext 的 ret 前：栈顶是 bool。dup(+1) + brtrue(-1) 留下原 bool，
    // 两分支各 ldstr(+1) + call void(-1) 后栈仍为原 bool，出口栈不变。
    static void InjectRetBool(ILProcessor il)
    {
        var ret = il.Body.Instructions.Last(i => i.OpCode == OpCodes.Ret);
        var nopEnd = il.Create(OpCodes.Nop);
        var dup = il.Create(OpCodes.Dup);
        var brTrue = il.Create(OpCodes.Brtrue, nopEnd);
        var ld0 = il.Create(OpCodes.Ldstr, TAG + " MoveNext RET=0");
        var wl0 = il.Create(OpCodes.Call, writeLine);
        var brEnd = il.Create(OpCodes.Br, nopEnd);
        var ld1 = il.Create(OpCodes.Ldstr, TAG + " MoveNext RET=1");
        var wl1 = il.Create(OpCodes.Call, writeLine);
        brTrue.Operand = ld1;
        foreach (var x in new[] { dup, brTrue, ld0, wl0, brEnd, ld1, wl1, nopEnd })
            il.InsertBefore(ret, x);
        Console.WriteLine("[R284] + MoveNext RET=1/0（栈中立 bool->bool，无 pop）");
    }

    static void VerifyStack(MethodBody body)
    {
        var ins = body.Instructions;
        int[] depth = new int[ins.Count];
        for (int i = 0; i < ins.Count; i++) depth[i] = -9999;
        depth[0] = 0;
        var queue = new System.Collections.Generic.Queue<int>();
        queue.Enqueue(0);
        while (queue.Count > 0)
        {
            int i = queue.Dequeue();
            var c = ins[i];
            int d = depth[i]; if (d == -9999) throw new Exception("不可达指令 @" + c);
            int pop = 0, push = 0;
            switch (c.OpCode.Code)
            {
                case Code.Nop: case Code.Break: case Code.Br: case Code.Br_S: break;
                case Code.Ldarg_0: case Code.Ldarg_1: case Code.Ldarg_2: case Code.Ldarg_3:
                case Code.Ldc_I4_M1: case Code.Ldc_I4_0: case Code.Ldc_I4_1: case Code.Ldc_I4_2:
                case Code.Ldc_I4_3: case Code.Ldc_I4_4: case Code.Ldc_I4_5: case Code.Ldc_I4_6:
                case Code.Ldc_I4_7: case Code.Ldc_I4_8: case Code.Ldnull: push = 1; break;
                case Code.Ldc_I4: case Code.Ldc_I4_S: case Code.Ldc_I8: case Code.Ldc_R4:
                case Code.Ldc_R8: case Code.Ldstr: case Code.Ldarg: case Code.Ldarg_S:
                case Code.Ldloc: case Code.Ldloc_S: case Code.Ldloc_0: case Code.Ldloc_1:
                case Code.Ldloc_2: case Code.Ldloc_3: case Code.Ldsfld:
                case Code.Ldloca: case Code.Ldloca_S: case Code.Ldtoken: push = 1; break;
                case Code.Dup: pop = 0; push = 1; break;
                case Code.Conv_I: case Code.Conv_U: case Code.Conv_U8: case Code.Conv_I4:
                case Code.Conv_I8: case Code.Conv_U1: case Code.Conv_U2: case Code.Conv_I1:
                case Code.Conv_I2: case Code.Conv_R_Un:
                case Code.Ldobj: case Code.Unbox: case Code.Unbox_Any: case Code.Box:
                case Code.Ldfld: case Code.Ldflda: case Code.Ldind_I4: case Code.Ldind_R4:
                case Code.Ldind_Ref: case Code.Ldind_I: case Code.Conv_R4: case Code.Conv_R8:
                case Code.Ldlen: case Code.Neg: case Code.Not: case Code.Newarr:
                case Code.Ldind_I1: case Code.Ldind_U1: case Code.Ldind_I2: case Code.Ldind_U2:
                case Code.Ldind_I8: case Code.Ldind_U4: case Code.Ldind_R8:
                    pop = 1; push = 1; break;
                case Code.Stind_Ref: case Code.Stind_I4: case Code.Stind_R4: case Code.Stind_I:
                case Code.Stind_I1: case Code.Stind_I2: case Code.Stind_I8: case Code.Stind_R8:
                case Code.Stfld: case Code.Cpobj: case Code.Stobj:
                    pop = 2; push = 0; break;
                case Code.Stelem_Ref: case Code.Stelem_I4: case Code.Stelem_Any:
                    pop = 3; push = 0; break;
                case Code.Initobj: pop = 1; break;
                case Code.Shl: case Code.Add: case Code.Sub: case Code.Mul: case Code.Div:
                case Code.And: case Code.Or: case Code.Xor:
                case Code.Ldelem_Ref: case Code.Ldelem_I4: case Code.Ldelem_Any:
                    pop = 2; push = 1; break;
                case Code.Newobj:
                {
                    var mr = (MethodReference)c.Operand;
                    pop = mr.Parameters.Count; push = 1; break;
                }
                case Code.Throw: case Code.Rethrow: continue;
                case Code.Brtrue: case Code.Brtrue_S: case Code.Brfalse: case Code.Brfalse_S: pop = 1; break;
                case Code.Bge_Un: case Code.Bge_Un_S: case Code.Blt_Un: case Code.Blt_Un_S:
                case Code.Beq: case Code.Beq_S: case Code.Bne_Un: case Code.Bne_Un_S:
                case Code.Bge: case Code.Bge_S: case Code.Blt: case Code.Blt_S:
                case Code.Bgt: case Code.Bgt_S: case Code.Ble: case Code.Ble_S:
                case Code.Bgt_Un: case Code.Bgt_Un_S: case Code.Ble_Un: case Code.Ble_Un_S:
                    pop = 2; break;
                case Code.Pop: case Code.Stloc: case Code.Stloc_S: case Code.Stloc_0:
                case Code.Stloc_1: case Code.Stloc_2: case Code.Stloc_3: case Code.Stsfld: pop = 1; break;
                case Code.Call: case Code.Callvirt:
                {
                    var mr = (MethodReference)c.Operand;
                    pop = mr.Parameters.Count + (mr.HasThis ? 1 : 0);
                    push = mr.ReturnType.FullName == "System.Void" ? 0 : 1;
                    break;
                }
                case Code.Calli:
                {
                    var cs = (CallSite)c.Operand;
                    pop = cs.Parameters.Count + (cs.HasThis ? 1 : 0) + 1;
                    push = cs.ReturnType.FullName == "System.Void" ? 0 : 1;
                    break;
                }
                case Code.Ret:
                {
                    if (body.Method.ReturnType.FullName != "System.Void" && d != 1)
                        throw new Exception("ret 栈深 != 1 @ " + c);
                    // [R248] 防回归：ldnull 是对象引用，不能作为值类型(如 IntPtr)返回值，
                    // 否则 mono JIT 校验器抛 InvalidProgramException(at ret)。
                    if (c.Previous != null && c.Previous.OpCode == OpCodes.Ldnull &&
                        body.Method.ReturnType.IsValueType)
                        throw new Exception("ret 前 ldnull 不能返回值类型 " +
                                            body.Method.ReturnType.FullName + " @ " + c);
                    continue;
                }
                default: throw new Exception("栈校验未覆盖 opcode: " + c.OpCode + " @ " + c);
            }
            int next = d - pop + push;
            if (Environment.GetEnvironmentVariable("R284_TRACE") == "1")
                Console.WriteLine($"  T i={i} d={d} pop={pop} push={push} next={next} :: {c}");
            if (next < 0) throw new Exception("栈下溢 @ " + c);
            if (c.OpCode == OpCodes.Br || c.OpCode == OpCodes.Br_S)
            {
                int t = ins.IndexOf((Instruction)c.Operand);
                if (depth[t] != -9999 && depth[t] != next) throw new Exception("分支栈冲突 @" + c);
                if (depth[t] == -9999) { depth[t] = next; queue.Enqueue(t); }
            }
            else if (c.OpCode.FlowControl == FlowControl.Cond_Branch)
            {
                int t = ins.IndexOf((Instruction)c.Operand);
                if (depth[t] != -9999 && depth[t] != next) throw new Exception("条件分支栈冲突 @" + c + " target=" + ins[t] + " depth[t]=" + depth[t] + " next=" + next + " d=" + d);
                if (depth[t] == -9999) { depth[t] = next; queue.Enqueue(t); }
                int nx = i + 1;
                if (nx < ins.Count)
                {
                    if (depth[nx] != -9999 && depth[nx] != next) throw new Exception("落空分支栈冲突 @" + c);
                    if (depth[nx] == -9999) { depth[nx] = next; queue.Enqueue(nx); }
                }
            }
            else if (i + 1 < ins.Count)
            {
                if (depth[i + 1] != -9999 && depth[i + 1] != next) throw new Exception("顺序栈冲突 @" + c);
                if (depth[i + 1] == -9999) { depth[i + 1] = next; queue.Enqueue(i + 1); }
            }
        }
    }


    static int Main(string[] args)
    {
        if (args.Length < 1)
        { Console.Error.WriteLine("用法: patch_diag_r283 <BepInEx.Unity.IL2CPP.dll>"); return 2; }
        string path = args[0];
        if (!File.Exists(path)) { Console.Error.WriteLine("[R283] 找不到 " + path); return 3; }

        var mod = ModuleDefinition.ReadModule(path, new ReaderParameters { InMemory = true });
        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));

        var ce = mod.GetTypes().FirstOrDefault(t => t.FullName ==
            "BepInEx.Unity.IL2CPP.Utils.Collections.CollectionExtensions");
        var wrap = ce?.Methods.FirstOrDefault(m => m.Name == "WrapToIl2Cpp" &&
            m.Parameters.Count == 1 &&
            m.Parameters[0].ParameterType.FullName == "System.Collections.IEnumerator" &&
            m.HasBody);
        if (wrap == null) { Console.Error.WriteLine("[R283] x 找不到 WrapToIl2Cpp(IEnumerator)"); return 4; }
        if (!Already(wrap)) InjectEntry(wrap.Body.GetILProcessor(), "WrapToIl2Cpp ENTER");
        else Console.WriteLine("[R283] WrapToIl2Cpp 已插过（幂等）");

        var ime = mod.GetTypes().FirstOrDefault(t => t.FullName ==
            "BepInEx.Unity.IL2CPP.Utils.Collections.Il2CppManagedEnumerator");
        if (ime == null) { Console.Error.WriteLine("[R283] x 找不到 Il2CppManagedEnumerator"); return 5; }

        var ctor = ime.Methods.FirstOrDefault(m => m.Name == ".ctor" && m.Parameters.Count == 1 &&
            m.Parameters[0].ParameterType.FullName == "System.Collections.IEnumerator" && m.HasBody);
        if (ctor == null) { Console.Error.WriteLine("[R283] x 找不到 IME..ctor(IEnumerator)"); return 6; }
        if (!Already(ctor)) InjectEntry(ctor.Body.GetILProcessor(), "IME ctor ENTER");
        else Console.WriteLine("[R283] IME ctor 已插过（幂等）");

        var mn = ime.Methods.FirstOrDefault(m => m.Name == "MoveNext" && m.HasBody);
        if (mn == null) { Console.Error.WriteLine("[R283] x 找不到 IME::MoveNext"); return 7; }
        if (!Already(mn))
        {
            var il = mn.Body.GetILProcessor();
            InjectEntry(il, "MoveNext ENTER");
            InjectRetBool(il);
        }
        else Console.WriteLine("[R283] IME::MoveNext 已插过（幂等）");

        // [R284] 写回前强制 IL 栈校验：R283 曾因 Console.WriteLine(void) 后多插
        // pop 导致真机 InvalidProgramException: IL_000a: pop，协程根本没启动。
        VerifyStack(wrap.Body);
        VerifyStack(ctor.Body);
        VerifyStack(mn.Body);
        Console.WriteLine("[R284] √ IL 栈校验通过（3 方法，0 下溢、ret 栈深正确）");

        string tmp = path + ".r283tmp";
        mod.Write(tmp);
        mod.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
        Console.WriteLine("[R284] √ 协程驱动诊断插桩完成（0 行为改变、幂等、原子写回）");
        return 0;
    }
}
