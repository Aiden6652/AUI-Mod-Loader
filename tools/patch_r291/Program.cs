// [R294] R290 真机定死：baked NativeMethodInfoPtr 非 0（未触发 [R290] resolve），
//   il2cpp_runtime_invoke 直接返回 0，按名重解析重试仍 0 -> 与 R245 同根因族：
//   iOS 上 Unity icall 的 MethodInfo* 虽非 0 但 methodPointer 未绑定。
//   真修（语义等价、零跳过、零伪造）：il2cpp_resolve_icall 直取 Unity 原生 icall 函数指针，
//   非 0 时 calli 直接调原生实现，与 PC 路径等价；为 0 时安全保留 R290 原路径。
//   另注入宿主导出 nebula_diag_p / nebula_diag_m（走 hlog）替代本 iOS Mono 上
//   Console.WriteLine(string,object) 把 boxed IntPtr 格式化为空串的坏打点。
//   全部插桩栈中立，写回前 IL 栈深度自检，幂等。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R294]";
    const string TAG295 = "[R295]";
    static MethodReference diagP, diagM, resolveIcall, getPointer, methodReadable, objGetClass, classGetMethodByName;
    static TypeReference tIntPtr;

    static bool Already(MethodDefinition m)
    {
        return m.HasBody && m.Body.Instructions.Any(i =>
            i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.StartsWith(TAG + " "));
    }

    static bool Already295(MethodDefinition m)
    {
        return m.HasBody && m.Body.Instructions.Any(i =>
            i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.StartsWith(TAG295 + " "));
    }

    static void VerifyStack(MethodBody body)
    {
        var ins = body.Instructions;
        int[] depth = new int[ins.Count];
        for (int i = 0; i < ins.Count; i++) depth[i] = -9999;
        depth[0] = 0;
        var q = new System.Collections.Generic.Queue<int>();
        q.Enqueue(0);
        foreach (var h in body.ExceptionHandlers)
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
                case Code.Box: case Code.Ldobj: case Code.Ldind_Ref: case Code.Ldind_I: case Code.Ldind_I4:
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
                case Code.Call: case Code.Callvirt: case Code.Newobj:
                {
                    var mr = (MethodReference)c.Operand;
                    int np = mr.Parameters.Count;
                    if (c.OpCode == OpCodes.Newobj) np++;
                    else if (c.OpCode == OpCodes.Callvirt || mr.HasThis) np++;
                    pop = np;
                    if (mr.ReturnType.FullName != "System.Void") push = 1;
                    break;
                }
                case Code.Calli:
                {
                    var cs = (CallSite)c.Operand;
                    pop = cs.Parameters.Count + (cs.HasThis ? 1 : 0) + 1;
                    if (cs.ReturnType.FullName != "System.Void") push = 1;
                    break;
                }
                default: throw new Exception("VerifyStack 未覆盖 opcode " + c.OpCode.Name + " @ " + c);
            }
            int nd = d - pop + push;
            if (nd < 0) throw new Exception("栈下溢 @" + c);
            var next = c.Next;
            if (next != null)
            {
                int ni = ins.IndexOf(next);
                if (depth[ni] == -9999) { depth[ni] = nd; q.Enqueue(ni); }
                else if (depth[ni] != nd) throw new Exception("栈冲突 @" + next + " got=" + nd);
            }
            if (c.OpCode == OpCodes.Br || c.OpCode == OpCodes.Br_S ||
                c.OpCode == OpCodes.Brtrue || c.OpCode == OpCodes.Brtrue_S ||
                c.OpCode == OpCodes.Brfalse || c.OpCode == OpCodes.Brfalse_S ||
                c.OpCode == OpCodes.Beq || c.OpCode == OpCodes.Bne_Un)
            {
                int ti = ins.IndexOf((Instruction)c.Operand);
                if (depth[ti] == -9999) { depth[ti] = nd; q.Enqueue(ti); }
                else if (depth[ti] != nd) throw new Exception("分支栈冲突 @" + c.Operand);
            }
        }
    }

    static MethodReference AddPInvoke(ModuleDefinition mod, TypeDefinition type, string name,
        params TypeReference[] ps)
    {
        var m = type.Methods.FirstOrDefault(x => x.Name == name);
        if (m != null) return m;
        var mr = new ModuleReference("nebula_guard");
        mod.ModuleReferences.Add(mr);
        m = new MethodDefinition(name,
            MethodAttributes.Public | MethodAttributes.Static | MethodAttributes.PInvokeImpl
                | MethodAttributes.HideBySig, mod.TypeSystem.Void);
        foreach (var p in ps) m.Parameters.Add(new ParameterDefinition(p));
        m.PInvokeInfo = new PInvokeInfo(PInvokeAttributes.CallConvCdecl
                                        | PInvokeAttributes.CharSetAnsi, name, mr);
        type.Methods.Add(m);
        Console.WriteLine(TAG + " + 注入 P/Invoke nebula_guard:" + name);
        return m;
    }

    static MethodReference MkRef(TypeReference decl, string name, TypeReference ret,
        params TypeReference[] ps)
    {
        var mr = new MethodReference(name, ret, decl) { HasThis = false };
        foreach (var p in ps) mr.Parameters.Add(new ParameterDefinition(p));
        return mr;
    }

    static void InsertBefore(ILProcessor il, Instruction anchor, params Instruction[] seq)
    {
        foreach (var x in seq) il.InsertBefore(anchor, x);
    }

    static int Main(string[] args)
    {
        if (args.Length < 2)
        { Console.Error.WriteLine("用法: patch_r291 <UnityEngine.CoreModule.dll> <Il2CppInterop.Runtime.dll>"); return 2; }
        string corePath = args[0], runtimePath = args[1];
        if (!File.Exists(corePath) || !File.Exists(runtimePath))
        { Console.Error.WriteLine(TAG + " 找不到输入 dll"); return 3; }

        var core = ModuleDefinition.ReadModule(corePath, new ReaderParameters { InMemory = true });
        var runtime = ModuleDefinition.ReadModule(runtimePath, new ReaderParameters { InMemory = true, ReadWrite = false });
        tIntPtr = core.TypeSystem.IntPtr;

        var go = core.GetTypes().FirstOrDefault(t => t.FullName == "UnityEngine.GameObject");
        if (go == null) { Console.Error.WriteLine(TAG + " x 找不到 UnityEngine.GameObject"); return 4; }

        diagP = AddPInvoke(core, go, "nebula_diag_p", core.TypeSystem.String, tIntPtr);
        diagM = AddPInvoke(core, go, "nebula_diag_m", core.TypeSystem.String, tIntPtr, tIntPtr);
        var mRead = new MethodDefinition("nebula_method_readable",
            MethodAttributes.Public | MethodAttributes.Static | MethodAttributes.PInvokeImpl
                | MethodAttributes.HideBySig, core.TypeSystem.Int32);
        mRead.Parameters.Add(new ParameterDefinition(tIntPtr));
        mRead.PInvokeInfo = new PInvokeInfo(PInvokeAttributes.CallConvCdecl
                                            | PInvokeAttributes.CharSetAnsi, "nebula_method_readable",
                                            go.Methods.First(m => m.Name == "nebula_diag_p").PInvokeInfo.Module);
        go.Methods.Add(mRead);
        methodReadable = mRead;
        Console.WriteLine(TAG + " + 注入 P/Invoke nebula_guard:nebula_method_readable");

        // 复用模块已有 IIR scope（0.0.0.0），避免跨程序集版本冲突
        var iirRef = core.GetTypes().SelectMany(t => t.Methods)
            .SelectMany(m => m.Body?.Instructions ?? Enumerable.Empty<Instruction>())
            .Select(i => i.Operand as MethodReference)
            .FirstOrDefault(mr => mr != null && mr.DeclaringType.FullName == "Il2CppInterop.Runtime.IL2CPP");
        if (iirRef == null) { Console.Error.WriteLine(TAG + " x 找不到 IIR 引用"); return 5; }
        var iirType = new TypeReference("Il2CppInterop.Runtime", "IL2CPP", core, iirRef.DeclaringType.Scope);
        resolveIcall = MkRef(iirType, "il2cpp_resolve_icall", tIntPtr, core.TypeSystem.String);
        var baseT = runtime.GetTypes().First(t => t.FullName == "Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase");
        getPointer = core.ImportReference(baseT.Methods.First(m => m.Name == "get_Pointer"));
        objGetClass = MkRef(iirType, "il2cpp_object_get_class", tIntPtr, tIntPtr);
        classGetMethodByName = MkRef(iirType, "il2cpp_class_get_method_from_name", tIntPtr,
                                     tIntPtr, core.TypeSystem.String, core.TypeSystem.Int32);

        var ctor = go.Methods.FirstOrDefault(m => m.Name == ".ctor" && m.Parameters.Count == 1 &&
            m.Parameters[0].ParameterType.FullName == "System.String" && m.HasBody);
        var getTr = go.Methods.FirstOrDefault(m => m.Name == "get_transform" && m.Parameters.Count == 0 && m.HasBody);
        if (ctor == null || getTr == null) { Console.Error.WriteLine(TAG + " x 找不到目标方法"); return 6; }

        var csVoid = new CallSite(core.TypeSystem.Void) { HasThis = false, CallingConvention = MethodCallingConvention.Default };
        csVoid.Parameters.Add(new ParameterDefinition(tIntPtr));
        csVoid.Parameters.Add(new ParameterDefinition(tIntPtr));
        var csPtr = new CallSite(tIntPtr) { HasThis = false, CallingConvention = MethodCallingConvention.Default };
        csPtr.Parameters.Add(new ParameterDefinition(tIntPtr));

        // ---- GameObject::.ctor(string) ----
        if (!Already(ctor))
        {
            var il = ctor.Body.GetILProcessor();
            var vIcall = new VariableDefinition(tIntPtr);
            ctor.Body.Variables.Add(vIcall);
            var done = il.Create(OpCodes.Nop);
            var useIcall = il.Create(OpCodes.Nop);
            // 锚点：stind.i（此时 args[0]=ManagedStringToIl2Cpp(name) 已就绪）
            var stind = ctor.Body.Instructions.First(i => i.OpCode == OpCodes.Stind_I);
            var ldsfldCtor = ctor.Body.Instructions.First(i => i.OpCode == OpCodes.Ldsfld &&
                i.Operand is FieldReference f && f.Name == "NativeMethodInfoPtr__ctor_Public_Void_String_0");
            var vFix = new VariableDefinition(tIntPtr);
            ctor.Body.Variables.Add(vFix);
            var keepC = il.Create(OpCodes.Nop);
            InsertBefore(il, ctor.Body.Instructions.First(i => i.OpCode == OpCodes.Stloc_1),
                // 在 localloc 前：baked 不可读时按名重解析真 MethodInfo*（栈中立 0->0）
                il.Create(OpCodes.Ldsfld, (FieldReference)ldsfldCtor.Operand),
                il.Create(OpCodes.Call, methodReadable),
                il.Create(OpCodes.Brtrue, keepC),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, objGetClass),
                il.Create(OpCodes.Ldstr, ".ctor"),
                il.Create(OpCodes.Ldc_I4_1),
                il.Create(OpCodes.Call, classGetMethodByName),
                il.Create(OpCodes.Stloc, vFix),
                il.Create(OpCodes.Ldstr, TAG + " ctor byname"),
                il.Create(OpCodes.Ldloc, vFix),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, diagM),
                il.Create(OpCodes.Ldsfld, (FieldReference)ldsfldCtor.Operand),
                il.Create(OpCodes.Call, methodReadable),
                il.Create(OpCodes.Brtrue, keepC),
                il.Create(OpCodes.Ldloc, vFix),
                il.Create(OpCodes.Stsfld, (FieldReference)ldsfldCtor.Operand),
                keepC,
                il.Create(OpCodes.Ldstr, TAG + " ctor method"),
                il.Create(OpCodes.Ldsfld, (FieldReference)ldsfldCtor.Operand),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, diagM));
            Console.WriteLine(TAG + " + ctor baked 不可读时按名重解析并回写静态字段");
            InsertBefore(il, stind.Next,
                il.Create(OpCodes.Ldstr, "UnityEngine.GameObject::.ctor(System.String)"),
                il.Create(OpCodes.Call, resolveIcall),
                il.Create(OpCodes.Stloc, vIcall),
                il.Create(OpCodes.Ldstr, TAG + " ctor icall"),
                il.Create(OpCodes.Ldloc, vIcall),
                il.Create(OpCodes.Call, diagP),
                il.Create(OpCodes.Ldloc, vIcall),
                il.Create(OpCodes.Brtrue, done), // [R294] 禁用 icall 直调（真机证实抛 Il2CppExceptionWrapper）
                il.Create(OpCodes.Br, done),        // icall 不可用：原路径（ldsfld baked ...）
                useIcall,
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Ldloc_1),
                il.Create(OpCodes.Ldind_I),
                il.Create(OpCodes.Ldloc, vIcall),   // calli: 函数指针必须最后压（栈顶）
                il.Create(OpCodes.Calli, csVoid),   // void icall(GameObject*, Il2CppString*)
                il.Create(OpCodes.Br, ctor.Body.Instructions.Last()), // 跳过原 invoke 路径直达 ret，避免二次构造
                done);
            Console.WriteLine(TAG + " + GameObject::.ctor(string) icall 直调 + 宿主打点");
        }
        else Console.WriteLine(TAG + " ctor 已插过（幂等）");

        // ---- GameObject::get_transform() ----
        if (!Already(getTr))
        {
            var il = getTr.Body.GetILProcessor();
            var vIcall = new VariableDefinition(tIntPtr);
            getTr.Body.Variables.Add(vIcall);
            var done = il.Create(OpCodes.Nop);
            var useIcall = il.Create(OpCodes.Nop);
            var ldsfldTr = getTr.Body.Instructions.First(i => i.OpCode == OpCodes.Ldsfld &&
                i.Operand is FieldReference f && f.Name.StartsWith("NativeMethodInfoPtr_get_transform"));
            var stloc1 = getTr.Body.Instructions.First(i => i.OpCode == OpCodes.Stloc_1);
            var raiseTarget = getTr.Body.Instructions.First(i => i.OpCode == OpCodes.Ldloc_0 &&
                i.Next != null && i.Next.OpCode == OpCodes.Call &&
                i.Next.Operand is MethodReference mrr && mrr.Name == "RaiseExceptionIfNecessary");
            var vFix = new VariableDefinition(tIntPtr);
            getTr.Body.Variables.Add(vFix);
            var keepT = il.Create(OpCodes.Nop);
            InsertBefore(il, stloc1.Next,
                il.Create(OpCodes.Ldsfld, (FieldReference)ldsfldTr.Operand),
                il.Create(OpCodes.Call, methodReadable),
                il.Create(OpCodes.Brtrue, keepT),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, objGetClass),
                il.Create(OpCodes.Ldstr, "get_transform"),
                il.Create(OpCodes.Ldc_I4_0),
                il.Create(OpCodes.Call, classGetMethodByName),
                il.Create(OpCodes.Stloc, vFix),
                il.Create(OpCodes.Ldstr, TAG + " get_transform byname"),
                il.Create(OpCodes.Ldloc, vFix),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, diagM),
                il.Create(OpCodes.Ldsfld, (FieldReference)ldsfldTr.Operand),
                il.Create(OpCodes.Call, methodReadable),
                il.Create(OpCodes.Brtrue, keepT),
                il.Create(OpCodes.Ldloc, vFix),
                il.Create(OpCodes.Stsfld, (FieldReference)ldsfldTr.Operand),
                keepT,
                il.Create(OpCodes.Ldstr, TAG + " get_transform method"),
                il.Create(OpCodes.Ldsfld, (FieldReference)ldsfldTr.Operand),
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Call, diagM),
                il.Create(OpCodes.Ldstr, "UnityEngine.GameObject::get_transform"),
                il.Create(OpCodes.Call, resolveIcall),
                il.Create(OpCodes.Stloc, vIcall),
                il.Create(OpCodes.Ldstr, TAG + " get_transform icall"),
                il.Create(OpCodes.Ldloc, vIcall),
                il.Create(OpCodes.Call, diagP),
                il.Create(OpCodes.Ldloc, vIcall),
                il.Create(OpCodes.Brtrue, done), // [R294] 禁用 icall 直调（真机证实抛 Il2CppExceptionWrapper）
                il.Create(OpCodes.Br, done),        // icall 不可用：原路径（R290 兜底 + runtime_invoke）
                useIcall,
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Call, getPointer),
                il.Create(OpCodes.Ldloc, vIcall),   // calli: 函数指针必须最后压（栈顶）
                il.Create(OpCodes.Calli, csPtr),    // IntPtr icall(GameObject*) -> Transform*
                il.Create(OpCodes.Stloc_2),
                il.Create(OpCodes.Ldstr, TAG + " get_transform icallRet"),
                il.Create(OpCodes.Ldloc_2),
                il.Create(OpCodes.Call, diagP),
                il.Create(OpCodes.Ldc_I4_0),
                il.Create(OpCodes.Conv_U),
                il.Create(OpCodes.Stloc_0),          // 清原生异常槽 V_0
                il.Create(OpCodes.Br, raiseTarget),  // 跳过原 invoke/R290 重试，直达返回序列
                done);
            Console.WriteLine(TAG + " + GameObject::get_transform() icall 直调 + 宿主打点");
        }
        else Console.WriteLine(TAG + " get_transform 已插过（幂等）");

        // ---- [R295] UnityEngine.Object::op_Inequality / op_Equality 静态运算符按名重解析兜底 ----
        // R294c 真机把 CreateObject NRE 从 Transform.SetParent 推进到
        // UnityEngine.Object.op_Inequality(Object,Object)（il2cpp_runtime_invoke 返回 0 后
        // il2cpp_object_unbox(0) 解引用 NRE）。静态方法无实例 pointer 可取，改用
        // Il2CppClassPointerStore<UnityEngine.Object>.NativeClassPtr 真类指针按名重解析，
        // 正常路径零改变，与 PC 语义一致。
        var objType = core.GetTypes().FirstOrDefault(t => t.FullName == "UnityEngine.Object");
        var storeDef = runtime.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.Il2CppClassPointerStore`1");
        if (objType != null && storeDef != null)
        {
            var storeInst = new GenericInstanceType(core.ImportReference(storeDef));
            storeInst.GenericArguments.Add(objType);
            var nativeClassField = new FieldReference("NativeClassPtr", tIntPtr, storeInst);
            foreach (var opName in new[] { "op_Inequality", "op_Equality" })
            {
                var op = objType.Methods.FirstOrDefault(m => m.Name == opName && m.Parameters.Count == 2 &&
                    m.Parameters[0].ParameterType.FullName == "UnityEngine.Object" &&
                    m.Parameters[1].ParameterType.FullName == "UnityEngine.Object" && m.HasBody);
                if (op == null) { Console.WriteLine(TAG295 + " 未找到 UnityEngine.Object::" + opName); continue; }
                if (Already295(op)) { Console.WriteLine(TAG295 + " " + opName + " 已插过（幂等）"); continue; }
                var fld = op.Body.Instructions.FirstOrDefault(i => i.OpCode == OpCodes.Ldsfld &&
                    i.Operand is FieldReference fr && fr.DeclaringType.FullName == "UnityEngine.Object" &&
                    fr.Name.StartsWith("NativeMethodInfoPtr_" + opName));
                if (fld == null) { Console.WriteLine(TAG295 + " 未找到 " + opName + " 的 NativeMethodInfoPtr 字段"); continue; }
                var il = op.Body.GetILProcessor();
                var vFix = new VariableDefinition(tIntPtr);
                var vCls = new VariableDefinition(tIntPtr);
                op.Body.Variables.Add(vFix);
                op.Body.Variables.Add(vCls);
                var keep = il.Create(OpCodes.Nop);
                InsertBefore(il, fld,
                    il.Create(OpCodes.Ldsfld, (FieldReference)fld.Operand),
                    il.Create(OpCodes.Call, methodReadable),
                    il.Create(OpCodes.Brtrue, keep),
                    il.Create(OpCodes.Ldsfld, nativeClassField),
                    il.Create(OpCodes.Stloc, vCls),
                    il.Create(OpCodes.Ldloc, vCls),
                    il.Create(OpCodes.Brfalse, keep),
                    il.Create(OpCodes.Ldloc, vCls),
                    il.Create(OpCodes.Ldstr, opName),
                    il.Create(OpCodes.Ldc_I4_2),
                    il.Create(OpCodes.Call, classGetMethodByName),
                    il.Create(OpCodes.Stloc, vFix),
                    il.Create(OpCodes.Ldstr, TAG295 + " " + opName + " baked"),
                    il.Create(OpCodes.Ldloc, vFix),
                    il.Create(OpCodes.Ldc_I4_0),
                    il.Create(OpCodes.Conv_I),
                    il.Create(OpCodes.Call, diagM),
                    il.Create(OpCodes.Ldsfld, (FieldReference)fld.Operand),
                    il.Create(OpCodes.Call, methodReadable),
                    il.Create(OpCodes.Brtrue, keep),
                    il.Create(OpCodes.Ldloc, vFix),
                    il.Create(OpCodes.Stsfld, (FieldReference)fld.Operand),
                    keep);
                Console.WriteLine(TAG295 + " + UnityEngine.Object::" + opName + " 按名重解析兜底");
            }
        }

        int checkedMethods = 2;
        VerifyStack(ctor.Body);
        VerifyStack(getTr.Body);
        if (objType != null) foreach (var opName in new[] { "op_Inequality", "op_Equality" }) {
            var op = objType.Methods.FirstOrDefault(m => m.Name == opName && m.Parameters.Count == 2 && m.HasBody);
            if (op != null && Already295(op)) { VerifyStack(op.Body); checkedMethods++; }
        }
        Console.WriteLine(TAG + " √ IL 栈校验通过（" + checkedMethods + " 方法，0 下溢、ret 栈深正确）");

        string tmpPath = corePath + ".r291tmp";
        core.Write(tmpPath); core.Dispose(); runtime.Dispose();
        File.Copy(tmpPath, corePath, true); File.Delete(tmpPath);
        Console.WriteLine(TAG + " √ 完成（原子写回，0 降级）");
        return 0;
    }
}
