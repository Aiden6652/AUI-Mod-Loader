using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R242] UnityEngine.Time.get_time() NRE 真修 + 诊断（纯 interop dll，0 行为改变于正常路径）。
//
// R240 真机：PatchAll seq=339 ok=328 跑满，[R237-DIAG] 两处 NONNULL，sceneLoaded += 成功，
//   但 SplashManager.Update -> LoadPatch.Prefix -> UnityEngine.Time.get_time() 每帧 NRE。
// 根因链：
//   R233 把 Time::.cctor 的 GetIl2CppMethodByToken 改成
//     il2cpp_class_get_method_from_name(CPS<Time>.NativeClassPtr, "get_time", 0)
//   iOS GameAssembly 原生反射按名解析对部分 Unity icall 返回 0 ->
//   NativeMethodInfoPtr_get_time=0 -> R125 守卫把 il2cpp_runtime_invoke(0) 降级 IntPtr.Zero ->
//   il2cpp_object_unbox(null) / ldobj System.Single -> NRE at UnityEngine.Time.get_time()。
//
// 三层真修（全在 UnityEngine.CoreModule.dll 内，scope 严格复用模块已有 IIR 0.0.0.0 引用）：
//   ① 元数据遍历兜底：按名为 0 时，il2cpp_class_get_methods 遍历 class 的 MethodInfo*，
//      按 il2cpp_method_get_name + il2cpp_method_get_param_count 匹配，命中写回字段。
//   ② icall 直调兜底：il2cpp_resolve_icall_Raw("UnityEngine.Time::get_time") 得 C++ 函数指针，
//      Time::get_time() 入口在 NativeMethodInfoPtr 为 0 且 icall 非 0 时直接 calli float() 返回
//      （Unity 静态 icall 签名由同 cctor 的 get_timeAsDoubleDelegate:Double() 自证为无参）。
//   ③ 诊断：纯标签 NULL/NONNULL（R241 同款空栈版，零跨程序集方法引用）
//      [R242-DIAG] Time.NativeClassPtr / Time.get_time.method / Time.get_time.icall。
// 幂等 + 原子写回 + 栈平衡自检。
class PatchTimeGetTime
{
    const string TAG = "[R242-DIAG]";
    const string T_TIME = "UnityEngine.Time";
    const string T_CPS = "Il2CppInterop.Runtime.Il2CppClassPointerStore`1<UnityEngine.Time>";
    const string IIR_TYPE = "Il2CppInterop.Runtime.IL2CPP";
    const string FIELD_PREFIX = "NativeMethodInfoPtr_";

    static ModuleDefinition mod;
    static TypeReference iirType, tIntPtr;
    static MethodReference writeLine, ptrToStr, strToHGlobal;
    static MethodReference mGetMethods, mMethodGetName, mMethodGetParamCount, mResolveIcallRaw;
    static MethodDefinition mGetByName, mEnsure, mResolveIcall;

    static int patched = 0, skipped = 0;

    static AssemblyDefinition Load(string path) => AssemblyDefinition.ReadAssembly(path,
        new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                               AssemblyResolver = new DefaultAssemblyResolver() });

    static MethodReference MkRef(TypeReference decl, string name, TypeReference ret, params TypeReference[] ps)
    {
        var mr = new MethodReference(name, ret, decl);
        mr.HasThis = false;
        foreach (var p in ps) mr.Parameters.Add(new ParameterDefinition(p));
        return mr;
    }

    static void InitRefs(TypeDefinition time)
    {
        tIntPtr = mod.TypeSystem.IntPtr;
        // 从模块已有 IIR 引用取 Scope（Version=0.0.0.0），绝不引入 1.5.3.0（R241 教训）
        var existing = mod.GetTypes().SelectMany(t => t.Methods)
            .SelectMany(m => m.Body?.Instructions ?? Enumerable.Empty<Instruction>())
            .Select(i => i.Operand as MethodReference)
            .FirstOrDefault(mr => mr != null && mr.DeclaringType.FullName == IIR_TYPE);
        if (existing == null)
            throw new Exception("模块中找不到任何 Il2CppInterop.Runtime.IL2CPP 引用，拒绝产出");
        iirType = new TypeReference("Il2CppInterop.Runtime", "IL2CPP", mod, existing.DeclaringType.Scope);

        mGetMethods = MkRef(iirType, "il2cpp_class_get_methods", tIntPtr,
            tIntPtr, new ByReferenceType(tIntPtr));
        mMethodGetName = MkRef(iirType, "il2cpp_method_get_name", tIntPtr, tIntPtr);
        mMethodGetParamCount = MkRef(iirType, "il2cpp_method_get_param_count", mod.TypeSystem.UInt32, tIntPtr);
        mResolveIcallRaw = MkRef(iirType, "il2cpp_resolve_icall_Raw", tIntPtr, tIntPtr);

        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));
        ptrToStr = mod.ImportReference(typeof(System.Runtime.InteropServices.Marshal)
            .GetMethod("PtrToStringAnsi", new[] { typeof(IntPtr) }));
        strToHGlobal = mod.ImportReference(typeof(System.Runtime.InteropServices.Marshal)
            .GetMethod("StringToHGlobalAnsi", new[] { typeof(string) }));
    }

    static MethodDefinition EnsureHelper(string name, TypeReference ret, TypeReference[] ps, Action<ILProcessor> emit)
    {
        var time = mod.GetTypes().First(t => t.FullName == T_TIME);
        var old = time.Methods.FirstOrDefault(m => m.Name == name);
        if (old != null) return old;
        var m = new MethodDefinition(name,
            MethodAttributes.Private | MethodAttributes.Static | MethodAttributes.HideBySig, ret);
        foreach (var p in ps) m.Parameters.Add(new ParameterDefinition(p));
        m.Body.InitLocals = true;
        emit(m.Body.GetILProcessor());
        time.Methods.Add(m);
        Console.WriteLine($"[R242] + 辅助方法 {name}");
        return m;
    }

    static void BuildHelpers()
    {
        // static IntPtr R242_GetMethodByName(IntPtr klass, string name, int paramCount)
        //   IntPtr iter = 0;
        //   while (true) {
        //     IntPtr m = il2cpp_class_get_methods(klass, ref iter);
        //     if (m == 0) return 0;
        //     if (il2cpp_method_get_param_count(m) != (uint)paramCount) continue;
        //     IntPtr np = il2cpp_method_get_name(m);
        //     if (np == 0) continue;
        //     if (Marshal.PtrToStringAnsi(np) == name) return m;
        //   }
        mGetByName = EnsureHelper("R242_GetMethodByName", tIntPtr,
            new[] { tIntPtr, mod.TypeSystem.String, mod.TypeSystem.Int32 }, il =>
        {
            var vIter = new VariableDefinition(tIntPtr);
            var vM = new VariableDefinition(tIntPtr);
            il.Body.Variables.Add(vIter);
            il.Body.Variables.Add(vM);
            var loop = il.Create(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldc_I4_0);
            il.Emit(OpCodes.Stloc, vIter);
            il.Append(loop);
            il.Emit(OpCodes.Ldloca, vIter);
            il.Emit(OpCodes.Call, mGetMethods);          // 栈: m
            il.Emit(OpCodes.Stloc, vM);                  // 栈: 0
            il.Emit(OpCodes.Ldloc, vM);
            var retZero = il.Create(OpCodes.Ldc_I4_0);
            il.Emit(OpCodes.Brfalse, retZero);
            il.Emit(OpCodes.Ldloc, vM);
            il.Emit(OpCodes.Call, mMethodGetParamCount); // u32
            il.Emit(OpCodes.Ldarg_2);                    // u32, i32
            il.Emit(OpCodes.Bne_Un, loop);               // 栈: 0
            il.Emit(OpCodes.Ldloc, vM);
            il.Emit(OpCodes.Call, mMethodGetName);       // 栈: np
            var popNp = il.Create(OpCodes.Pop);
            il.Emit(OpCodes.Dup);
            il.Emit(OpCodes.Brfalse, popNp);             // 栈: np
            il.Emit(OpCodes.Call, ptrToStr);             // string
            il.Emit(OpCodes.Ldarg_1);
            var eq = mod.ImportReference(typeof(string).GetMethod("op_Equality",
                new[] { typeof(string), typeof(string) }));
            il.Emit(OpCodes.Call, eq);                   // bool
            il.Emit(OpCodes.Brfalse, loop);              // 栈: 0
            il.Emit(OpCodes.Ldloc, vM);
            il.Emit(OpCodes.Ret);
            il.Append(popNp);
            il.Emit(OpCodes.Br, loop);
            il.Append(retZero);
            il.Emit(OpCodes.Conv_I);
            il.Emit(OpCodes.Ret);
        });

        // static IntPtr R242_EnsureMethod(IntPtr klass, string name, int paramCount, IntPtr orig)
        //   if (orig != 0) return orig;
        //   IntPtr found = R242_GetMethodByName(klass, name, paramCount);
        //   return found != 0 ? found : orig;
        mEnsure = EnsureHelper("R242_EnsureMethod", tIntPtr,
            new[] { tIntPtr, mod.TypeSystem.String, mod.TypeSystem.Int32, tIntPtr }, il =>
        {
            var retOrig = il.Create(OpCodes.Ldarg_3);
            il.Emit(OpCodes.Ldarg_3);
            il.Emit(OpCodes.Brtrue, retOrig);
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldarg_1);
            il.Emit(OpCodes.Ldarg_2);
            il.Emit(OpCodes.Call, mGetByName);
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

        // static IntPtr R242_ResolveICall(string name)
        //   return il2cpp_resolve_icall_Raw(Marshal.StringToHGlobalAnsi(name));
        mResolveIcall = EnsureHelper("R242_ResolveICall", tIntPtr,
            new[] { mod.TypeSystem.String }, il =>
        {
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Call, strToHGlobal);
            il.Emit(OpCodes.Call, mResolveIcallRaw);
            il.Emit(OpCodes.Ret);
        });
    }

    // R241 同款纯标签空栈版打点：ldsfld -> 出口栈0，零跨程序集方法引用
    static void InjectDiag(ILProcessor il, Instruction anchor, string label, FieldReference field)
    {
        var nopEnd = il.Create(OpCodes.Nop);
        var brOk = il.Create(OpCodes.Brtrue, nopEnd);
        var ldNull = il.Create(OpCodes.Ldstr, TAG + " " + label + "=NULL");
        var wlNull = il.Create(OpCodes.Call, writeLine);
        var popNull = il.Create(OpCodes.Pop);
        var brEnd = il.Create(OpCodes.Br, nopEnd);
        var ldOk = il.Create(OpCodes.Ldstr, TAG + " " + label + "=NONNULL");
        var wlOk = il.Create(OpCodes.Call, writeLine);
        var popOk = il.Create(OpCodes.Pop);
        brOk.Operand = ldOk;
        var seq = new[] {
            il.Create(OpCodes.Ldsfld, field),
            il.Create(OpCodes.Dup), brOk, ldNull, wlNull, popNull, brEnd,
            ldOk, wlOk, popOk, nopEnd
        };
        foreach (var x in seq) { il.InsertAfter(anchor, x); anchor = x; }
        Console.WriteLine($"[R242] + 诊断 {label} (纯标签·空栈版)");
    }

    // 从 NativeMethodInfoPtr_<methodName>_Public_Static_get_<type>_0 反解方法名
    static string MethodNameOf(FieldDefinition f)
    {
        if (!f.Name.StartsWith(FIELD_PREFIX)) return null;
        int i = f.Name.IndexOf("_Public_", FIELD_PREFIX.Length, StringComparison.Ordinal);
        if (i < 0) i = f.Name.IndexOf("_Private_", FIELD_PREFIX.Length, StringComparison.Ordinal);
        if (i < 0) return null;
        return f.Name.Substring(FIELD_PREFIX.Length, i - FIELD_PREFIX.Length);
    }

    static int Main(string[] argv)
    {
        if (argv.Length < 1) { Console.Error.WriteLine("usage: patch_time_get_time <UnityEngine.CoreModule.dll>"); return 2; }
        string path = argv[0];
        try
        {
            var asm = Load(path);
            mod = asm.MainModule;
            var time = mod.GetTypes().FirstOrDefault(t => t.FullName == T_TIME);
            if (time == null) throw new Exception("找不到 " + T_TIME);
            InitRefs(time);

            var cctor = time.Methods.FirstOrDefault(m => m.Name == ".cctor" && m.HasBody);
            if (cctor == null) throw new Exception("找不到 Time::.cctor");
            var il = cctor.Body.GetILProcessor();
            var ins = cctor.Body.Instructions;

            if (ins.Any(i => i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.Contains(TAG)))
            {
                Console.WriteLine("[R242] 已插过（幂等跳过）");
                asm.Dispose();
                return 0;
            }

            BuildHelpers();

            // CPS<Time>.NativeClassPtr 的 FieldReference 直接从 cctor 的 stsfld 取（其声明类型
            // 可能驻留在别的程序集，不能在 mod.GetTypes() 里按 FullName 找）
            var stCps = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld &&
                i.Operand is FieldReference fr && fr.Name == "NativeClassPtr" &&
                fr.DeclaringType.FullName.Contains("Il2CppClassPointerStore"));
            if (stCps == null) throw new Exception("找不到 CPS<Time>.NativeClassPtr stsfld");
            FieldReference cpsField = (FieldReference)stCps.Operand;

            // 1) NativeClassPtr 诊断
            InjectDiag(il, stCps, "Time.NativeClassPtr", cpsField);

            // 2) 所有零参 getter 字段的元数据遍历兜底
            var getterFields = time.Fields
                .Where(f => f.IsStatic && f.Name.StartsWith(FIELD_PREFIX) && MethodNameOf(f) != null)
                .ToList();
            var icallFields = new Dictionary<string, FieldDefinition>();
            foreach (var f in getterFields)
            {
                string mname = MethodNameOf(f);
                var st = cctor.Body.Instructions.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld &&
                    i.Operand is FieldReference fr && fr.Name == f.Name);
                if (st == null) continue;
                il.InsertAfter(st, il.Create(OpCodes.Ldsfld, cpsField));
                var cur = st.Next;
                foreach (var x in new Instruction[] {
                    il.Create(OpCodes.Ldstr, mname),
                    il.Create(OpCodes.Ldc_I4_0),
                    il.Create(OpCodes.Ldsfld, f),
                    il.Create(OpCodes.Call, mEnsure),
                    il.Create(OpCodes.Stsfld, f)
                }) { il.InsertAfter(cur, x); cur = x; }
                patched++;
                Console.WriteLine($"[R242] + 元数据遍历兜底 {mname}");

                // 只看 get_time / get_deltaTime 等核心 getter 的 icall 直调兜底
                if (mname == "get_time" || mname == "get_deltaTime" ||
                    mname == "get_unscaledTime" || mname == "get_realtimeSinceStartup" ||
                    mname == "get_fixedTime" || mname == "get_frameCount")
                {
                    var ic = time.Fields.FirstOrDefault(x => x.Name == "NativeIcallPtr_" + mname);
                    if (ic == null)
                    {
                        ic = new FieldDefinition("NativeIcallPtr_" + mname,
                            FieldAttributes.Private | FieldAttributes.Static,
                            tIntPtr);
                        time.Fields.Add(ic);
                    }
                    icallFields[mname] = ic;
                    if (mname == "get_time") InjectDiag(il, cur, "Time.get_time.method", f);
                }
            }

            // 3) cctor 末尾解析 icall 指针并打点
            var lastRet = cctor.Body.Instructions.Last(i => i.OpCode == OpCodes.Ret);
            var anchor = lastRet.Previous;
            foreach (var kv in icallFields)
            {
                foreach (var x in new Instruction[] {
                    il.Create(OpCodes.Ldstr, "UnityEngine.Time::" + kv.Key),
                    il.Create(OpCodes.Call, mResolveIcall),
                    il.Create(OpCodes.Stsfld, kv.Value)
                }) { il.InsertAfter(anchor, x); anchor = x; }
                if (kv.Key == "get_time") InjectDiag(il, anchor, "Time.get_time.icall", kv.Value);
            }

            // 4) get_time() 等方法入口 icall 直调分支
            foreach (var kv in icallFields)
            {
                var m = time.Methods.FirstOrDefault(x => x.Name == kv.Key && x.HasBody && x.Parameters.Count == 0);
                if (m == null) continue;
                var f = getterFields.FirstOrDefault(x => MethodNameOf(x) == kv.Key);
                if (f == null) continue;
                var first = m.Body.Instructions[0];
                var mil = m.Body.GetILProcessor();
                var orig = first;
                var retType = m.ReturnType;
                var cs = new CallSite(retType) { HasThis = false, CallingConvention = MethodCallingConvention.Default };
                foreach (var x in new Instruction[] {
                    mil.Create(OpCodes.Ldsfld, f),
                    mil.Create(OpCodes.Brtrue, orig),
                    mil.Create(OpCodes.Ldsfld, kv.Value),
                    mil.Create(OpCodes.Brfalse, orig),
                    mil.Create(OpCodes.Ldsfld, kv.Value),
                    mil.Create(OpCodes.Calli, (CallSite)cs),
                    mil.Create(OpCodes.Ret)
                }) mil.InsertBefore(orig, x);
                Console.WriteLine($"[R242] + icall 直调兜底 {kv.Key}()");
            }

            // 栈自检（全方法栈深一致性 + 非负值）
            VerifyStack(cctor);
            foreach (var kv in icallFields)
            {
                var m = time.Methods.FirstOrDefault(x => x.Name == kv.Key && x.HasBody && x.Parameters.Count == 0);
                if (m != null) VerifyStack(m);
            }
            foreach (var h in new[] { mGetByName, mEnsure, mResolveIcall }) VerifyStack(h);

            var tmp = path + ".r242.tmp";
            asm.Write(tmp);
            asm.Dispose();
            File.Replace(tmp, path, null);
            Console.WriteLine($"[R242] √ 完成：{patched} 处元数据兜底 + {icallFields.Count} 处 icall 兜底 + 3 处诊断（栈自检全过·幂等·原子写回）");
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine("[R242] ✗ " + e); return 1; }
    }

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
            case Code.Ldloc_0: case Code.Ldloc_1: case Code.Ldloc_2: case Code.Ldloc_3:
            case Code.Ldloca: case Code.Ldloca_S: case Code.Dup: case Code.Conv_I:
            case Code.Ldnull: case Code.Ldtoken: case Code.Box: return 1;
            case Code.Conv_U: case Code.Conv_U1: case Code.Conv_U2: case Code.Conv_U4:
            case Code.Conv_U8: case Code.Conv_I1: case Code.Conv_I2: case Code.Conv_I4:
            case Code.Conv_I8: case Code.Conv_R4: case Code.Conv_R8: return 0;
            case Code.Pop: case Code.Stsfld: case Code.Stloc: case Code.Stloc_S:
            case Code.Stloc_0: case Code.Stloc_1: case Code.Stloc_2: case Code.Stloc_3:
            case Code.Starg: case Code.Starg_S: return -1;
            case Code.Brtrue: case Code.Brtrue_S: case Code.Brfalse: case Code.Brfalse_S: return -1;
            case Code.Add: case Code.Sub: case Code.Mul: case Code.Div:
            case Code.And: case Code.Or: case Code.Xor: case Code.Shl: case Code.Shr:
            case Code.Ceq: case Code.Clt: case Code.Cgt: case Code.Ldlen: return -1;
            case Code.Ldind_I: case Code.Ldind_I1: case Code.Ldind_I2: case Code.Ldind_I4:
            case Code.Ldind_U1: case Code.Ldind_U2: case Code.Ldind_U4: case Code.Ldind_Ref:
            case Code.Ldobj: case Code.Ldelem_Ref: case Code.Ldelem_I4: return 0;
            case Code.Stind_Ref: case Code.Stind_I4: case Code.Stobj: case Code.Stelem_Ref: return -2;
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
            int d = depth[i];
            int nd = d + Delta(i);
            if (nd < 0) throw new Exception($"{m.Name}: 负栈深 @ IL_{i.Offset:X4} {i.OpCode} (d={d})");
            var targets = new List<Instruction>();
            if (i.Operand is Instruction t) targets.Add(t);
            bool ft = i.OpCode != OpCodes.Ret && i.OpCode != OpCodes.Throw &&
                      i.OpCode.FlowControl != FlowControl.Branch;
            foreach (var t2 in targets)
            {
                if (depth.TryGetValue(t2, out var prev) && prev != nd)
                    throw new Exception($"{m.Name}: 分支栈深不一致 @ IL_{t2.Offset:X4} prev={prev} now={nd} (源 IL_{i.Offset:X4})");
                if (!depth.ContainsKey(t2)) { depth[t2] = nd; work.Enqueue(t2); }
            }
            if (ft && i.Next != null)
            {
                if (depth.TryGetValue(i.Next, out var prev2) && prev2 != nd)
                    throw new Exception($"{m.Name}: 顺序栈深不一致 @ IL_{i.Next.Offset:X4} prev={prev2} now={nd} (源 IL_{i.Offset:X4})");
                if (!depth.ContainsKey(i.Next)) { depth[i.Next] = nd; work.Enqueue(i.Next); }
            }
        }
    }
}
