using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R245] 真修两处 il2cpp_runtime_invoke 返回 null/NRE（R233/R242/R243/R244 四版症状完全一致，
// 证明与 token 接线/按名解析无关）：
//   ① MethodBase::GetParameters(): il2cpp_object_get_virtual_method(obj, abstractMethod) 在 iOS
//      返回 0 -> R125 守卫把 runtime_invoke(0) 降级 null -> GetParameters()=NULL -> ConvertDelegate NRE。
//      修法: 返回值=0 时从 obj->klass 元数据遍历按名取具体实现 RuntimeMethodInfo::GetParameters(0 参)，
//      再交 runtime_invoke。参数签名与原子指令完全一致，零栈变化。
//   ② UnityEngine.Time::get_time() 等 6 个 static icall getter: NativeMethodInfoPtr 非 0 但
//      methodPointer 未绑定 -> runtime_invoke 返回 null -> NRE；R242 已证 il2cpp_resolve_icall
//      为 NONNULL，但直调分支误加了 method==0 前置条件导致从未触发。修法: icall 优先直调。
class PatchR245
{
    static readonly string TAG = "[R245-DIAG]";
    static ModuleDefinition mod;
    static TypeReference iirType, tIntPtr;
    static MethodReference mGetClass, mGetMethods, mMethodGetName, mMethodGetParamCount, writeLine;
    static int s_p1, s_p2;

    static MethodReference MkRef(TypeReference decl, string name, TypeReference ret, params TypeReference[] ps)
    {
        var mr = new MethodReference(name, ret, decl);
        mr.HasThis = false;
        foreach (var p in ps) mr.Parameters.Add(new ParameterDefinition(p));
        return mr;
    }

    static void InitRefs()
    {
        tIntPtr = mod.TypeSystem.IntPtr;
        var existing = mod.GetTypes().SelectMany(t => t.Methods)
            .SelectMany(m => m.Body?.Instructions ?? Enumerable.Empty<Instruction>())
            .Select(i => i.Operand as MethodReference)
            .FirstOrDefault(mr => mr != null && mr.DeclaringType.FullName == "Il2CppInterop.Runtime.IL2CPP");
        if (existing == null) throw new Exception("模块无 IIR 引用");
        iirType = new TypeReference("Il2CppInterop.Runtime", "IL2CPP", mod, existing.DeclaringType.Scope);
        mGetClass = MkRef(iirType, "il2cpp_object_get_class", tIntPtr, tIntPtr);
        mGetMethods = MkRef(iirType, "il2cpp_class_get_methods", tIntPtr, tIntPtr, new ByReferenceType(tIntPtr));
        mMethodGetName = MkRef(iirType, "il2cpp_method_get_name", tIntPtr, tIntPtr);
        mMethodGetParamCount = MkRef(iirType, "il2cpp_method_get_param_count", mod.TypeSystem.UInt32, tIntPtr);
        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));
    }

    static void VerifyStack(MethodBody body)
    {
        var ins = body.Instructions;
        Console.WriteLine($"  [verify] {body.Method?.FullName} ins={ins.Count}");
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
                case Code.Ldloca: case Code.Ldloca_S: push = 1; break;
                case Code.Dup: pop = 1; push = 2; break;
                case Code.Conv_I: case Code.Conv_U: case Code.Ldobj: case Code.Unbox:
                case Code.Unbox_Any: case Code.Box: case Code.Ldfld: case Code.Ldflda:
                case Code.Ldind_I4: case Code.Ldind_R4: case Code.Ldind_Ref:
                case Code.Ldind_I: case Code.Conv_R4: case Code.Conv_R8:
                case Code.Ldlen: case Code.Neg: case Code.Not:
                    pop = 1; push = 1; break;
                case Code.Stind_Ref: case Code.Stind_I4: case Code.Stind_R4:
                case Code.Stfld: case Code.Cpobj: case Code.Stelem_Ref:
                    pop = 2; push = 0; break;
                case Code.Newobj:
                {
                    var mr = (MethodReference)c.Operand;
                    pop = mr.Parameters.Count; push = 1; break;
                }
                case Code.Throw: case Code.Rethrow: continue;
                case Code.Brtrue: case Code.Brtrue_S: case Code.Brfalse: case Code.Brfalse_S: pop = 1; break;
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
                case Code.Ret: continue;
                default: throw new Exception("栈校验未覆盖 opcode: " + c.OpCode + " @ " + c);
            }
            int next = d - pop + push;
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
                if (depth[t] != -9999 && depth[t] != next) throw new Exception("条件分支栈冲突 @" + c);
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

    static void PatchMethodBase(AssemblyDefinition asm)
    {
        mod = asm.MainModule;
        InitRefs();
        var mb = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppSystem.Reflection.MethodBase");
        if (mb == null) throw new Exception("找不到 MethodBase");
        if (mb.Methods.Any(m => m.Name == "R245_EnsureVirtual")) { Console.WriteLine("[R245] MethodBase 已补丁，跳过"); return; }
        var gp = mb.Methods.FirstOrDefault(m => m.Name == "GetParameters" && m.HasBody);
        if (gp == null) throw new Exception("找不到 GetParameters");
        var ins = gp.Body.Instructions;
        var call = ins.FirstOrDefault(i => i.OpCode == OpCodes.Call && i.Operand is MethodReference mr &&
                                           mr.Name == "il2cpp_object_get_virtual_method");
        if (call == null) throw new Exception("找不到 il2cpp_object_get_virtual_method 调用");

        // 注入 helper: static IntPtr R245_EnsureVirtual(IntPtr obj, IntPtr vm)
        var helper = new MethodDefinition("R245_EnsureVirtual",
            MethodAttributes.Private | MethodAttributes.Static | MethodAttributes.HideBySig, tIntPtr);
        helper.Parameters.Add(new ParameterDefinition(tIntPtr));
        helper.Parameters.Add(new ParameterDefinition(tIntPtr));
        helper.Body.InitLocals = true;
        var vKlass = new VariableDefinition(tIntPtr);
        var vIter = new VariableDefinition(tIntPtr);
        var vM = new VariableDefinition(tIntPtr);
        helper.Body.Variables.Add(vKlass);
        helper.Body.Variables.Add(vIter);
        helper.Body.Variables.Add(vM);
        var hil = helper.Body.GetILProcessor();
        var retVm = hil.Create(OpCodes.Ldarg_1);
        hil.Emit(OpCodes.Ldarg_1);
        hil.Emit(OpCodes.Brtrue, retVm);
        hil.Emit(OpCodes.Ldarg_0);
        hil.Emit(OpCodes.Call, mGetClass);
        hil.Emit(OpCodes.Stloc, vKlass);
        hil.Emit(OpCodes.Ldloc, vKlass);
        var retZero = hil.Create(OpCodes.Ldc_I4_0);
        hil.Emit(OpCodes.Brfalse, retZero);
        var loop = hil.Create(OpCodes.Ldloc, vKlass);
        hil.Append(loop);
        hil.Emit(OpCodes.Ldloca, vIter);
        hil.Emit(OpCodes.Call, mGetMethods);
        hil.Emit(OpCodes.Stloc, vM);
        hil.Emit(OpCodes.Ldloc, vM);
        hil.Emit(OpCodes.Brfalse, retZero);
        hil.Emit(OpCodes.Ldloc, vM);
        hil.Emit(OpCodes.Call, mMethodGetParamCount);
        hil.Emit(OpCodes.Brtrue, loop);
        hil.Emit(OpCodes.Ldloc, vM);
        hil.Emit(OpCodes.Call, mMethodGetName);
        var popNp = hil.Create(OpCodes.Pop);
        hil.Emit(OpCodes.Dup);
        hil.Emit(OpCodes.Brfalse, popNp);
        var eq = mod.ImportReference(typeof(string).GetMethod("op_Equality",
            new[] { typeof(string), typeof(string) }));
        var ptrToStr = mod.ImportReference(typeof(System.Runtime.InteropServices.Marshal)
            .GetMethod("PtrToStringAnsi", new[] { typeof(IntPtr) }));
        hil.Emit(OpCodes.Call, ptrToStr);
        hil.Emit(OpCodes.Ldstr, "GetParameters");
        hil.Emit(OpCodes.Call, eq);
        hil.Emit(OpCodes.Brfalse, loop);
        hil.Emit(OpCodes.Ldloc, vM);
        hil.Emit(OpCodes.Ret);
        hil.Append(popNp);
        hil.Emit(OpCodes.Br, loop);
        hil.Append(retZero);
        hil.Emit(OpCodes.Conv_I);
        hil.Emit(OpCodes.Ret);
        hil.Append(retVm);
        hil.Emit(OpCodes.Ret);
        mb.Methods.Add(helper);
        VerifyStack(helper.Body);

        // 替换调用点（签名 (IntPtr,IntPtr)->IntPtr 完全一致，栈零变化）
        call.Operand = helper;

        // 纯标签诊断：栈上已有 vm 返回值，dup 保留后弹射打印
        var il = gp.Body.GetILProcessor();
        var end = il.Create(OpCodes.Nop);
        var ok = il.Create(OpCodes.Ldstr, TAG + " GetParameters.vm=NONNULL");
        var brOk = il.Create(OpCodes.Brtrue, ok);
        var nullLbl = il.Create(OpCodes.Ldstr, TAG + " GetParameters.vm=NULL");
        var brEnd = il.Create(OpCodes.Br, end);
        var seq = new[] {
            il.Create(OpCodes.Dup), brOk,
            nullLbl, il.Create(OpCodes.Call, writeLine), brEnd,
            ok, il.Create(OpCodes.Call, writeLine), end
        };
        var anchor = call;
        foreach (var x in seq) { il.InsertAfter(anchor, x); anchor = x; }
        VerifyStack(gp.Body);
        s_p1++;
        Console.WriteLine("[R245] + MethodBase::GetParameters 虚方法元数据补齐 + 诊断");
    }

    static void PatchTime(AssemblyDefinition asm)
    {
        mod = asm.MainModule;
        var time = mod.GetTypes().FirstOrDefault(t => t.FullName == "UnityEngine.Time");
        if (time == null) { Console.WriteLine("[R245] 无 UnityEngine.Time，跳过"); return; }
        var icallFields = time.Fields.Where(f => f.IsStatic && f.Name.StartsWith("NativeIcallPtr_")).ToList();
        if (icallFields.Count == 0) { Console.WriteLine("[R245] Time 无 R242 icall 字段，跳过"); return; }
        foreach (var f in icallFields)
        {
            string mname = f.Name.Substring("NativeIcallPtr_".Length);
            var m = time.Methods.FirstOrDefault(x => x.Name == mname && x.HasBody && x.Parameters.Count == 0);
            if (m == null) continue;
            var il = m.Body.GetILProcessor();
            var ins = m.Body.Instructions;
            // 找到 R242 的入口分支：ldsfld NativeMethodInfoPtr_<mname>; brtrue orig
            for (int i = 0; i + 1 < ins.Count; i++)
            {
                if (ins[i].OpCode == OpCodes.Ldsfld && ins[i].Operand is FieldReference fr &&
                    fr.Name.StartsWith("NativeMethodInfoPtr_") && fr.Name.Contains(mname) &&
                    ins[i + 1].OpCode == OpCodes.Brtrue)
                {
                    il.Remove(ins[i + 1]);
                    il.Remove(ins[i]);
                    s_p2++;
                    Console.WriteLine("[R245] + " + mname + "() icall 优先直调");
                    break;
                }
            }
            VerifyStack(m.Body);
        }
        if (s_p2 == 0) Console.WriteLine("[R245] Time 已补丁或入口形态不符");
    }

    static int Main(string[] argv)
    {
        if (argv.Length < 2) { Console.Error.WriteLine("usage: patch_r245 <Il2Cppmscorlib.dll> <UnityEngine.CoreModule.dll>"); return 2; }
        foreach (var path in argv)
        {
            var asm = AssemblyDefinition.ReadAssembly(path,
                new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                                       AssemblyResolver = new DefaultAssemblyResolver() });
            int b1 = s_p1, b2 = s_p2;
            try {
                if (Path.GetFileName(path).IndexOf("mscorlib", StringComparison.OrdinalIgnoreCase) >= 0) PatchMethodBase(asm);
                else PatchTime(asm);
            } catch (Exception e) { Console.Error.WriteLine("[R245] " + path + " 失败: " + e); return 3; }
            if (s_p1 > b1 || s_p2 > b2)
            {
                var tmp = path + ".r245.tmp";
                asm.Write(tmp); asm.Dispose();
                File.Replace(tmp, path, null);
            }
            else asm.Dispose();
        }
        Console.WriteLine($"[R245] 汇总 GetParameters={s_p1} TimeGetters={s_p2}");
        return 0;
    }
}
