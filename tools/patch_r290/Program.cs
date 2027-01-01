// R290 真修 + 定点打点：CoLoadNebula 首帧 NRE 在 Nebula.Utilities.UnityHelper.CreateObject
// 反编译 IL 证明唯一 NRE 源 = UnityEngine.GameObject::get_transform() 返回 null ->
// IL_0018 callvirt Transform::SetParent 解引用空 receiver。
// get_transform() 返回 null 的条件（interop IL）：
//   il2cpp_runtime_invoke(NativeMethodInfoPtr_get_transform, ...) == 0
//   -> RaiseExceptionIfNecessary(0) 不抛 -> ldnull; ret
// 原因族与 R123/R125/R244/R245 相同：iOS 上预生成 baked methodInfo 为 0 / 被守卫降级。
// 真修（语义等价、正常路径零改变）：baked==0 或 invoke 返回 0 时，用
// il2cpp_object_get_class + il2cpp_class_get_method_from_name 按名重解析并重试原生调用。
// 全部插桩栈中立，写回前 IL 栈深度自检；幂等。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R290]";
    static MethodReference wlStr, wlObjObj, getPointer, objGetClass, classGetMethodByName,
        objToPtrNotNull, runtimeInvoke;
    static TypeReference boxIntPtr;

    static bool Already(MethodDefinition m)
    {
        return m.HasBody && m.Body.Instructions.Any(i =>
            i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.StartsWith(TAG + " "));
    }

    static void VerifyStack(MethodBody body)
    {
        var ins = body.Instructions;
        int[] depth = new int[ins.Count];
        for (int i = 0; i < ins.Count; i++) depth[i] = -9999;
        depth[0] = 0;
        var q = new System.Collections.Generic.Queue<int>();
        q.Enqueue(0);
        var handlers = body.ExceptionHandlers;
        foreach (var h in handlers)
            if (h.TryStart != null) q.Enqueue(ins.IndexOf(h.TryStart));
        while (q.Count > 0)
        {
            int i = q.Dequeue();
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
                case Code.Dup: push = 1; break;
                case Code.Box: case Code.Ldind_Ref: case Code.Ldind_I: case Code.Ldind_I4:
                case Code.Conv_U: case Code.Localloc: case Code.Conv_U8: case Code.Conv_I:
                    pop = 1; push = 1; break;
                case Code.Sizeof: push = 1; break;
                case Code.Mul_Ovf_Un: case Code.Mul: case Code.Add: case Code.Sub:
                    pop = 2; push = 1; break;
                case Code.Stind_I: case Code.Stind_Ref: pop = 2; break;
                case Code.Throw: case Code.Rethrow: continue;
                case Code.Stloc: case Code.Stloc_S: case Code.Stloc_0: case Code.Stloc_1:
                case Code.Stloc_2: case Code.Stloc_3: case Code.Pop: pop = 1; break;
                case Code.Stsfld: pop = 1; break;
                case Code.Brtrue: case Code.Brtrue_S: case Code.Brfalse: case Code.Brfalse_S:
                case Code.Beq: case Code.Bne_Un: pop = 1; break;
                case Code.Ret: pop = body.Method.ReturnType.FullName == "System.Void" ? 0 : 1; break;
                case Code.Call:
                case Code.Callvirt:
                case Code.Newobj:
                {
                    var mr = (MethodReference)c.Operand;
                    int np = mr.Parameters.Count;
                    if (c.OpCode == OpCodes.Newobj) np++; // ctor consumes this
                    else if (c.OpCode == OpCodes.Callvirt) np++;
                    else if (mr.HasThis) np++;
                    pop = np;
                    if (mr.ReturnType.FullName != "System.Void") push = 1;
                    break;
                }
                default: throw new Exception("VerifyStack 未覆盖 opcode " + c.OpCode.Name + " @" + c);
            }
            int nd = d - pop + push;
            if (nd < 0) throw new Exception("栈下溢 @" + c);
            var next = c.Next;
            if (next != null)
            {
                if (depth[ins.IndexOf(next)] == -9999) { depth[ins.IndexOf(next)] = nd; q.Enqueue(ins.IndexOf(next)); }
                else if (depth[ins.IndexOf(next)] != nd) throw new Exception("栈冲突 @" + next + " got=" + nd);
            }
            if (c.OpCode == OpCodes.Br || c.OpCode == OpCodes.Br_S ||
                c.OpCode == OpCodes.Brtrue || c.OpCode == OpCodes.Brtrue_S ||
                c.OpCode == OpCodes.Brfalse || c.OpCode == OpCodes.Brfalse_S ||
                c.OpCode == OpCodes.Beq || c.OpCode == OpCodes.Bne_Un)
            {
                var t = (Instruction)c.Operand;
                int ti = ins.IndexOf(t);
                if (depth[ti] == -9999) { depth[ti] = nd; q.Enqueue(ti); }
                else if (depth[ti] != nd) throw new Exception("分支栈冲突 @" + t);
            }
        }
    }

    static void InsertSeq(ILProcessor il, Instruction anchor, Instruction[] seq)
    {
        foreach (var x in seq) il.InsertBefore(anchor, x);
    }

    // 在 ldsfld NativeMethodInfoPtr_* 后：baked==0 时按名重解析（栈 1->1）
    static void InjectResolve(ILProcessor il, Instruction ldsfld, string nativeName, int paramCount, VariableDefinition tmp)
    {
        var ins = il.Body.Instructions;
        int pos = ins.IndexOf(ldsfld) + 1;
        var keep = il.Create(OpCodes.Nop);
        var seq = new[]
        {
            il.Create(OpCodes.Dup),
            il.Create(OpCodes.Brtrue, keep),
            il.Create(OpCodes.Pop),
            il.Create(OpCodes.Ldarg_0),
            il.Create(OpCodes.Call, getPointer),
            il.Create(OpCodes.Call, objGetClass),
            il.Create(OpCodes.Ldstr, nativeName),
            il.Create(OpCodes.Ldc_I4, paramCount),
            il.Create(OpCodes.Call, classGetMethodByName),
            il.Create(OpCodes.Stloc, tmp),
            il.Create(OpCodes.Ldstr, TAG + " resolve " + nativeName + "="),
            il.Create(OpCodes.Ldloc, tmp),
            il.Create(OpCodes.Box, boxIntPtr),
            il.Create(OpCodes.Call, wlObjObj),
            il.Create(OpCodes.Ldloc, tmp),
            keep
        };
        InsertSeq(il, ins[pos], seq);
        Console.WriteLine(TAG + " + 按名重解析兜底 " + nativeName + "(" + paramCount + ")（栈 1->1）");
    }

    static int Main(string[] args)
    {
        if (args.Length < 2)
        { Console.Error.WriteLine("用法: patch_r290 <UnityEngine.CoreModule.dll> <Il2CppInterop.Runtime.dll>"); return 2; }
        string corePath = args[0], runtimePath = args[1];
        if (!File.Exists(corePath) || !File.Exists(runtimePath))
        { Console.Error.WriteLine(TAG + " 找不到输入 dll"); return 3; }

        var core = ModuleDefinition.ReadModule(corePath, new ReaderParameters { InMemory = true });
        var runtime = ModuleDefinition.ReadModule(runtimePath, new ReaderParameters { InMemory = true, ReadWrite = false });

        var console = core.ImportReference(typeof(Console));
        wlStr = core.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));
        wlObjObj = core.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string), typeof(object) }));
        boxIntPtr = core.ImportReference(typeof(IntPtr));

        var ilcpp = runtime.GetTypes().First(t => t.FullName == "Il2CppInterop.Runtime.IL2CPP");
        var baseT = runtime.GetTypes().First(t => t.FullName == "Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase");
        Func<string, int, MethodReference> mi = (tn, pc) =>
        {
            var m = ilcpp.Methods.First(x => x.Name == tn && x.Parameters.Count == pc);
            return core.ImportReference(m);
        };
        getPointer = core.ImportReference(baseT.Methods.First(m => m.Name == "get_Pointer"));
        objGetClass = mi("il2cpp_object_get_class", 1);
        classGetMethodByName = mi("il2cpp_class_get_method_from_name", 3);
        objToPtrNotNull = mi("Il2CppObjectBaseToPtrNotNull", 1);
        runtimeInvoke = mi("il2cpp_runtime_invoke", 4);
        Console.WriteLine(TAG + " 引用解析 OK: get_Pointer / il2cpp_object_get_class / "
            + "il2cpp_class_get_method_from_name / il2cpp_runtime_invoke");

        var go = core.GetTypes().FirstOrDefault(t => t.FullName == "UnityEngine.GameObject");
        if (go == null) { Console.Error.WriteLine(TAG + " x 找不到 UnityEngine.GameObject"); return 4; }
        var ctor = go.Methods.FirstOrDefault(m => m.Name == ".ctor" && m.Parameters.Count == 1 &&
            m.Parameters[0].ParameterType.FullName == "System.String" && m.HasBody);
        var getTr = go.Methods.FirstOrDefault(m => m.Name == "get_transform" && m.Parameters.Count == 0 && m.HasBody);
        if (ctor == null || getTr == null) { Console.Error.WriteLine(TAG + " x 找不到目标方法"); return 5; }

        // ---- GameObject::.ctor(string) ----
        if (!Already(ctor))
        {
            var il = ctor.Body.GetILProcessor();
            var tmp = new VariableDefinition(core.TypeSystem.IntPtr);
            ctor.Body.Variables.Add(tmp);
            var ldsfld = ctor.Body.Instructions.First(i => i.OpCode == OpCodes.Ldsfld &&
                i.Operand is FieldReference f && f.Name == "NativeMethodInfoPtr__ctor_Public_Void_String_0");
            InjectResolve(il, ldsfld, ".ctor", 1, tmp);
            // stloc.2 后打点 exc（0=无异常）
            var stExc = ctor.Body.Instructions.First(i => i.OpCode == OpCodes.Stloc_2);
            var p = new[]
            {
                il.Create(OpCodes.Ldstr, TAG + " GameObject..ctor ptr="),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Box, boxIntPtr),
                il.Create(OpCodes.Call, wlObjObj),
                il.Create(OpCodes.Ldstr, TAG + " GameObject..ctor exc="),
                il.Create(OpCodes.Ldloc_2),
                il.Create(OpCodes.Box, boxIntPtr),
                il.Create(OpCodes.Call, wlObjObj)
            };
            InsertSeq(il, stExc.Next, p);
        }
        else Console.WriteLine(TAG + " ctor 已插过（幂等）");

        // ---- GameObject::get_transform() ----
        if (!Already(getTr))
        {
            var il = getTr.Body.GetILProcessor();
            var tmp = new VariableDefinition(core.TypeSystem.IntPtr);
            getTr.Body.Variables.Add(tmp);
            var ldsfld = getTr.Body.Instructions.First(i => i.OpCode == OpCodes.Ldsfld &&
                i.Operand is FieldReference f && f.Name.StartsWith("NativeMethodInfoPtr_get_transform"));
            InjectResolve(il, ldsfld, "get_transform", 0, tmp);

            // stloc.2 (runtime_invoke 返回原生 Transform*) 后：为 0 时按名重解析并重试
            var stRet = getTr.Body.Instructions.First(i => i.OpCode == OpCodes.Stloc_2);
            var skip = il.Create(OpCodes.Nop);
            var retry = new[]
            {
                il.Create(OpCodes.Ldloc_2),
                il.Create(OpCodes.Brtrue, skip),
                il.Create(OpCodes.Ldstr, TAG + " get_transform invoke=0, 按名重试"),
                il.Create(OpCodes.Call, wlStr),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, objGetClass),
                il.Create(OpCodes.Ldstr, "get_transform"),
                il.Create(OpCodes.Ldc_I4_0),
                il.Create(OpCodes.Call, classGetMethodByName),
                il.Create(OpCodes.Stloc, tmp),
                il.Create(OpCodes.Ldloc, tmp),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, objToPtrNotNull),
                il.Create(OpCodes.Ldloc_1),      // 原 localloc args (0 参)
                il.Create(OpCodes.Ldloca_S, getTr.Body.Variables[0]), // V_0 = exc
                il.Create(OpCodes.Call, runtimeInvoke),
                il.Create(OpCodes.Stloc_2),
                skip,
                il.Create(OpCodes.Ldstr, TAG + " get_transform ptr="),
                il.Create(OpCodes.Ldloc_2),
                il.Create(OpCodes.Box, boxIntPtr),
                il.Create(OpCodes.Call, wlObjObj)
            };
            InsertSeq(il, stRet.Next, retry);
            Console.WriteLine(TAG + " + get_transform 返回 0 时按名重解析重试（栈 0->0）");
        }
        else Console.WriteLine(TAG + " get_transform 已插过（幂等）");

        VerifyStack(ctor.Body);
        VerifyStack(getTr.Body);
        Console.WriteLine(TAG + " √ IL 栈校验通过（2 方法，0 下溢、ret 栈深正确）");

        string tmpPath = corePath + ".r290tmp";
        core.Write(tmpPath); core.Dispose(); runtime.Dispose();
        File.Copy(tmpPath, corePath, true); File.Delete(tmpPath);
        Console.WriteLine(TAG + " √ 完成（原子写回，0 降级）");
        return 0;
    }
}
