using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R242] 在 Il2CppInterop.Runtime.dll 的 IL2CPP 类注入 3 个 public static 公共 helper，
// 供全量 interop dll 的 native method 指针兜底调用（同程序集内引用，零跨程序集 scope 风险）。
//   R242_GetMethodByName(IntPtr klass, string name, int paramCount) -> IntPtr
//     il2cpp_class_get_methods 遍历 class 的 MethodInfo*，按 name + paramCount 匹配，
//     绕开 iOS 上按名哈希/字符串被 strip 导致的 il2cpp_class_get_method_from_name 失效。
//   R242_EnsureMethod(IntPtr klass, string name, int paramCount, IntPtr orig) -> IntPtr
//     orig != 0 原样返回；否则遍历匹配，命中返回，未命中仍返回 0（与现状同坏度绝不更差）。
//   R242_ResolveIcall(string name) -> IntPtr
//     il2cpp_resolve_icall_Raw(Marshal.StringToHGlobalAnsi(name))，Unity 静态 icall 直调兜底。
// 幂等 + 栈自检 + 原子写回。
class PatchR242Helper
{
    const string T_IIL2CPP = "Il2CppInterop.Runtime.IL2CPP";
    static ModuleDefinition mod;
    static TypeReference tIntPtr, tString, tInt32, tU32;
    static MethodReference mGetMethods, mMethodGetName, mMethodGetParamCount, mResolveIcallRaw;
    static MethodReference ptrToStr, strToHGlobal, strEq;

    static int Delta(Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Nop: case Code.Br: case Code.Br_S: case Code.Ret: return 0;
            case Code.Ldarg_0: case Code.Ldarg_1: case Code.Ldarg_2: case Code.Ldarg_3:
            case Code.Ldc_I4: case Code.Ldc_I4_0: case Code.Ldc_I4_1: case Code.Ldc_I4_2:
            case Code.Ldc_I4_3: case Code.Ldc_I4_4: case Code.Ldc_I4_5: case Code.Ldc_I4_6:
            case Code.Ldc_I4_7: case Code.Ldc_I4_8: case Code.Ldc_I4_M1: case Code.Ldc_I4_S:
            case Code.Ldstr: case Code.Ldsfld: case Code.Ldloc: case Code.Ldloc_S:
            case Code.Ldloca: case Code.Ldloca_S: case Code.Dup: case Code.Conv_I:
            case Code.Ldnull: case Code.Ldtoken: case Code.Box: return 1;
            case Code.Pop: case Code.Stsfld: case Code.Stloc: case Code.Stloc_S:
            case Code.Stloc_0: case Code.Stloc_1: case Code.Stloc_2: case Code.Stloc_3:
            case Code.Starg: case Code.Starg_S: return -1;
            case Code.Brtrue: case Code.Brtrue_S: case Code.Brfalse: case Code.Brfalse_S: return -1;
            case Code.Beq: case Code.Beq_S: case Code.Bne_Un: case Code.Bne_Un_S:
            case Code.Blt: case Code.Blt_S: case Code.Bge: case Code.Bge_S: return -2;
            case Code.Call: case Code.Callvirt: {
                var mr = (MethodReference)i.Operand;
                int d = mr.HasThis ? -1 : 0;
                foreach (var p in mr.Parameters) d -= 1;
                return d + (mr.ReturnType.FullName == "System.Void" ? 0 : 1);
            }
            case Code.Calli: {
                var cs = (CallSite)i.Operand;
                int d = cs.HasThis ? -1 : 0;
                foreach (var p in cs.Parameters) d -= 1;
                return d + (cs.ReturnType.FullName == "System.Void" ? 0 : 1);
            }
            case Code.Newobj: {
                var mr = (MethodReference)i.Operand;
                return 1 - mr.Parameters.Count;
            }
            default: throw new Exception("栈自检未覆盖 opcode: " + i.OpCode);
        }
    }

    static void VerifyStack(MethodDefinition m)
    {
        var ins = m.Body.Instructions;
        var depth = new Dictionary<Instruction, int>();
        var work = new Queue<Instruction>();
        depth[ins[0]] = 0; work.Enqueue(ins[0]);
        while (work.Count > 0)
        {
            var i = work.Dequeue();
            int nd = depth[i] + Delta(i);
            if (nd < 0) throw new Exception($"{m.Name}: 负栈深 @ IL_{i.Offset:X4} {i.OpCode}");
            var targets = new List<Instruction>();
            if (i.Operand is Instruction t) targets.Add(t);
            bool ft = i.OpCode != OpCodes.Ret && i.OpCode != OpCodes.Throw &&
                      i.OpCode.FlowControl != FlowControl.Branch;
            foreach (var t2 in targets)
            {
                if (depth.TryGetValue(t2, out var prev) && prev != nd)
                    throw new Exception($"{m.Name}: 分支栈深不一致 @ IL_{t2.Offset:X4} prev={prev} now={nd}");
                if (!depth.ContainsKey(t2)) { depth[t2] = nd; work.Enqueue(t2); }
            }
            if (ft && i.Next != null)
            {
                if (depth.TryGetValue(i.Next, out var prev2) && prev2 != nd)
                    throw new Exception($"{m.Name}: 顺序栈深不一致 @ IL_{i.Next.Offset:X4} prev={prev2} now={nd}");
                if (!depth.ContainsKey(i.Next)) { depth[i.Next] = nd; work.Enqueue(i.Next); }
            }
        }
    }

    static MethodDefinition Ensure(string name, TypeReference ret, TypeReference[] ps, Action<ILProcessor> emit)
    {
        var t = mod.GetTypes().First(x => x.FullName == T_IIL2CPP);
        var old = t.Methods.FirstOrDefault(m => m.Name == name);
        if (old != null) return old;
        var m = new MethodDefinition(name,
            MethodAttributes.Public | MethodAttributes.Static | MethodAttributes.HideBySig, ret);
        foreach (var p in ps) m.Parameters.Add(new ParameterDefinition(p));
        m.Body.InitLocals = true;
        emit(m.Body.GetILProcessor());
        t.Methods.Add(m);
        Console.WriteLine("[R242] + " + name);
        return m;
    }

    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine("usage: patch_r242_helper <Il2CppInterop.Runtime.dll>"); return 2; }
        string path = args[0];
        try
        {
            var asm = AssemblyDefinition.ReadAssembly(path,
                new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                                       AssemblyResolver = new DefaultAssemblyResolver() });
            mod = asm.MainModule;
            var t = mod.GetTypes().FirstOrDefault(x => x.FullName == T_IIL2CPP);
            if (t == null) throw new Exception("找不到 " + T_IIL2CPP);
            tIntPtr = mod.TypeSystem.IntPtr;
            tString = mod.TypeSystem.String;
            tInt32 = mod.TypeSystem.Int32;
            tU32 = mod.TypeSystem.UInt32;

            Func<string, TypeReference, TypeReference[], MethodReference> local = (n, r, ps) =>
            {
                var m = t.Methods.FirstOrDefault(x => x.Name == n && x.IsPInvokeImpl);
                if (m == null) throw new Exception("IL2CPP 缺少 P/Invoke " + n);
                var mr = new MethodReference(n, r, t) { HasThis = false };
                foreach (var p in ps) mr.Parameters.Add(new ParameterDefinition(p));
                return mr;
            };
            mGetMethods = local("il2cpp_class_get_methods", tIntPtr, new[] { tIntPtr, new ByReferenceType(tIntPtr) });
            mMethodGetName = local("il2cpp_method_get_name", tIntPtr, new[] { tIntPtr });
            mMethodGetParamCount = local("il2cpp_method_get_param_count", tU32, new[] { tIntPtr });
            mResolveIcallRaw = local("il2cpp_resolve_icall_Raw", tIntPtr, new[] { tIntPtr });

            ptrToStr = mod.ImportReference(typeof(System.Runtime.InteropServices.Marshal)
                .GetMethod("PtrToStringAnsi", new[] { typeof(IntPtr) }));
            strToHGlobal = mod.ImportReference(typeof(System.Runtime.InteropServices.Marshal)
                .GetMethod("StringToHGlobalAnsi", new[] { typeof(string) }));
            strEq = mod.ImportReference(typeof(string).GetMethod("op_Equality",
                new[] { typeof(string), typeof(string) }));

            var m1 = Ensure("R242_GetMethodByName", tIntPtr,
                new[] { tIntPtr, tString, tInt32 }, il =>
            {
                var vIter = new VariableDefinition(tIntPtr);
                var vM = new VariableDefinition(tIntPtr);
                il.Body.Variables.Add(vIter);
                il.Body.Variables.Add(vM);
                var retZero = il.Create(OpCodes.Ldc_I4_0);
                il.Emit(OpCodes.Ldarg_0);
                il.Emit(OpCodes.Brfalse, retZero);   // klass==0 直接返回 0，不进 native 遍历
                var loop = il.Create(OpCodes.Ldarg_0);
                il.Emit(OpCodes.Ldc_I4_0);
                il.Emit(OpCodes.Stloc, vIter);
                il.Append(loop);
                il.Emit(OpCodes.Ldloca, vIter);
                il.Emit(OpCodes.Call, mGetMethods);
                il.Emit(OpCodes.Stloc, vM);
                il.Emit(OpCodes.Ldloc, vM);
                il.Emit(OpCodes.Brfalse, retZero);
                il.Emit(OpCodes.Ldloc, vM);
                il.Emit(OpCodes.Call, mMethodGetParamCount);
                il.Emit(OpCodes.Ldarg_2);
                il.Emit(OpCodes.Bne_Un, loop);
                il.Emit(OpCodes.Ldloc, vM);
                il.Emit(OpCodes.Call, mMethodGetName);
                var popNp = il.Create(OpCodes.Pop);
                il.Emit(OpCodes.Dup);
                il.Emit(OpCodes.Brfalse, popNp);
                il.Emit(OpCodes.Call, ptrToStr);
                il.Emit(OpCodes.Ldarg_1);
                il.Emit(OpCodes.Call, strEq);
                il.Emit(OpCodes.Brfalse, loop);
                il.Emit(OpCodes.Ldloc, vM);
                il.Emit(OpCodes.Ret);
                il.Append(popNp);
                il.Emit(OpCodes.Br, loop);
                il.Append(retZero);
                il.Emit(OpCodes.Conv_I);
                il.Emit(OpCodes.Ret);
            });

            var m2 = Ensure("R242_EnsureMethod", tIntPtr,
                new[] { tIntPtr, tString, tInt32, tIntPtr }, il =>
            {
                var retOrig = il.Create(OpCodes.Ldarg_3);
                il.Emit(OpCodes.Ldarg_3);
                il.Emit(OpCodes.Brtrue, retOrig);
                il.Emit(OpCodes.Ldarg_0);
                il.Emit(OpCodes.Ldarg_1);
                il.Emit(OpCodes.Ldarg_2);
                il.Emit(OpCodes.Call, m1);
                var retFound = il.Create(OpCodes.Ret);
                il.Emit(OpCodes.Dup);
                il.Emit(OpCodes.Brtrue, retFound);
                il.Emit(OpCodes.Pop);
                il.Emit(OpCodes.Ldarg_3);
                il.Emit(OpCodes.Ret);
                il.Append(retFound);
                il.Append(retOrig);
                il.Emit(OpCodes.Ret);
            });

            var m3 = Ensure("R242_ResolveIcall", tIntPtr, new[] { tString }, il =>
            {
                il.Emit(OpCodes.Ldarg_0);
                il.Emit(OpCodes.Call, strToHGlobal);
                il.Emit(OpCodes.Call, mResolveIcallRaw);
                il.Emit(OpCodes.Ret);
            });

            foreach (var m in new[] { m1, m2, m3 }) VerifyStack(m);

            var tmp = path + ".r242h.tmp";
            asm.Write(tmp);
            asm.Dispose();
            File.Replace(tmp, path, null);
            Console.WriteLine("[R242] √ IIR 公共 helper 注入完成（栈自检全过·幂等·原子写回）");
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine("[R242] ✗ " + e); return 1; }
    }
}
