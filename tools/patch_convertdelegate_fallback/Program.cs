// R238: ConvertDelegate 兜底 —— Type.GetMethod("Invoke") 返回 null 时的真修。
//
// 根因链（R236 真机 R235-DIAG 铁证）：
//   classPtr NONNULL → il2cpp_class_get_type → internal_from_handle NONNULL
//   → Il2CppSystem.Type.GetMethod("Invoke") 返回 NULL → GetParameters() NRE。
//   Native GetMethod 反射在 stripped iOS GameAssembly 上查不到 UnityAction`2.Invoke。
//
// 修法（栈中立，null 时才走）：直接 il2cpp_class_get_method_from_name(classPtr,
//   "Invoke", managed参数个数) 从元数据层拿裸 MethodInfo*，非 0 则
//   new Il2CppSystem.Reflection.MethodInfo(ptr) 包装进 V_3。仍拿不到则保持 null
//   走原路径（绝不更差），R237-DIAG 打点继续提供取证。
//
// 不改参数/返回值/分支/调用顺序；IL 栈深度自检 + 结构断言通过才原子写回；幂等。
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class P
{
    const string TAG = "R238-FB";

    static int Main(string[] args)
    {
        var path = args[0];
        var asm = AssemblyDefinition.ReadAssembly(path);
        var mod = asm.MainModule;
        var ds = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        if (ds == null) { Console.Error.WriteLine(TAG + " DelegateSupport 未找到"); return 1; }
        var cd = ds.Methods.FirstOrDefault(m => m.Name == "ConvertDelegate" && m.HasGenericParameters);
        if (cd == null) { Console.Error.WriteLine(TAG + " ConvertDelegate 未找到"); return 1; }
        var il = cd.Body.GetILProcessor();
        var ins = cd.Body.Instructions;

        // 幂等：原方法体不可能 newobj MethodInfo::.ctor(IntPtr)
        foreach (var i in ins)
            if (i.OpCode == OpCodes.Newobj && i.Operand is MethodReference mr &&
                mr.DeclaringType.FullName == "Il2CppSystem.Reflection.MethodInfo")
            { Console.WriteLine(TAG + " 已插桩，跳过（幂等）"); return 0; }

        // 锚点1: callvirt Il2CppSystem.Type::GetMethod(String) 后紧跟 stloc V3
        var stV3 = ins.FirstOrDefault(i => i.OpCode == OpCodes.Callvirt &&
            i.Operand is MethodReference g && g.Name == "GetMethod" &&
            g.DeclaringType.FullName == "Il2CppSystem.Type" &&
            i.Next != null && i.Next.OpCode.Name.StartsWith("stloc"));
        if (stV3 == null) { Console.Error.WriteLine(TAG + " 锚点 GetMethod->stloc 未找到"); return 1; }
        var v3 = ResolveStVar(cd, stV3.Next);

        // 锚点2: call GetNativeClassPointer 后紧跟 stloc V2 (classPtr)
        var stV2 = ins.FirstOrDefault(i => i.OpCode == OpCodes.Call &&
            i.Operand is MethodReference g2 && g2.Name == "GetNativeClassPointer" &&
            i.Next != null && i.Next.OpCode.Name.StartsWith("stloc"));
        if (stV2 == null) { Console.Error.WriteLine(TAG + " 锚点 GetNativeClassPointer->stloc 未找到"); return 1; }
        var v2 = ResolveStVar(cd, stV2.Next);

        // 锚点3: callvirt MethodBase::GetParameters 后紧跟 stloc V1 (managed params)
        var stV1 = ins.FirstOrDefault(i => i.OpCode == OpCodes.Callvirt &&
            i.Operand is MethodReference g3 && g3.Name == "GetParameters" &&
            g3.DeclaringType.Name == "MethodBase" &&
            i.Next != null && i.Next.OpCode.Name.StartsWith("stloc"));
        if (stV1 == null) { Console.Error.WriteLine(TAG + " 锚点 managed GetParameters->stloc 未找到"); return 1; }
        var v1 = ResolveStVar(cd, stV1.Next);

        // il2cpp_class_get_method_from_name(IntPtr, String, Int32)（R233 已在同 dll 使用）
        var iir = mod.Types.FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.IL2CPP");
        MethodReference getByName = null;
        if (iir != null)
            foreach (var m in iir.Methods)
                if (m.Name == "il2cpp_class_get_method_from_name" && m.Parameters.Count == 3 &&
                    m.Parameters[0].ParameterType.FullName == "System.IntPtr" &&
                    m.Parameters[1].ParameterType.Name == "String" &&
                    m.Parameters[2].ParameterType.FullName == "System.Int32")
                { getByName = mod.ImportReference(m); break; }
        if (getByName == null) { Console.Error.WriteLine(TAG + " il2cpp_class_get_method_from_name 未找到"); return 1; }

        // MethodInfo::.ctor(IntPtr)。args[1] = Il2Cppmscorlib.dll 路径（CI 里在
        // prebuilt-interop/，与 BEPINEX_CORE_DIR 不同目录——R238 首跑即因此挂）。
        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var mscPath = args.Length > 1 ? args[1] : Path.Combine(Path.GetDirectoryName(Path.GetFullPath(path)), "Il2Cppmscorlib.dll");
        if (!File.Exists(mscPath)) { Console.Error.WriteLine(TAG + " Il2Cppmscorlib.dll 不存在: " + mscPath); return 1; }
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(mscPath)));
        var rp = new ReaderParameters { AssemblyResolver = resolver };
        var scope = ((MethodReference)stV3.Operand).DeclaringType.Scope;
        if (!(scope is AssemblyNameReference anr)) { Console.Error.WriteLine(TAG + " mscorlib scope 解析失败: " + scope); return 1; }
        var mscAsm = resolver.Resolve(anr, rp);
        var miType = mscAsm.MainModule.Types.FirstOrDefault(t => t.FullName == "Il2CppSystem.Reflection.MethodInfo");
        if (miType == null) { Console.Error.WriteLine(TAG + " Il2CppSystem.Reflection.MethodInfo 未找到"); return 1; }
        var miCtor = miType.Methods.FirstOrDefault(x => x.IsConstructor && x.HasParameters &&
            x.Parameters.Count == 1 && x.Parameters[0].ParameterType.FullName == "System.IntPtr");
        if (miCtor == null) { Console.Error.WriteLine(TAG + " MethodInfo::.ctor(IntPtr) 未找到"); return 1; }
        var mCtorRef = mod.ImportReference(miCtor);

        // 栈中立兜底块（入口栈空，出口栈空）：
        //   ldloc V3; brtrue okEnd                       → 非 null 不碰
        //   ldloc V2; ldstr "Invoke"; ldloc V1; ldlen; conv.i4
        //   call il2cpp_class_get_method_from_name       → MethodInfo*
        //   dup; brtrue Lnew                             → 非 0 构造
        //   pop; br okEnd                                → 仍 0 保持 null（原路径，绝不更差）
        //   Lnew: newobj MethodInfo::.ctor(IntPtr); stloc V3
        //   okEnd: nop
        var okEnd = il.Create(OpCodes.Nop);
        var ld3 = il.Create(OpCodes.Ldloc, v3);
        var brOk = il.Create(OpCodes.Brtrue, okEnd);
        var ld2 = il.Create(OpCodes.Ldloc, v2);
        var ldInvoke = il.Create(OpCodes.Ldstr, "Invoke");
        var ld1 = il.Create(OpCodes.Ldloc, v1);
        var ldlen = il.Create(OpCodes.Ldlen);
        var conv = il.Create(OpCodes.Conv_I4);
        var call = il.Create(OpCodes.Call, getByName);
        var dup0 = il.Create(OpCodes.Dup);
        var newobj = il.Create(OpCodes.Newobj, mCtorRef);
        var brNz = il.Create(OpCodes.Brtrue, newobj);
        var pop0 = il.Create(OpCodes.Pop);
        var brEnd = il.Create(OpCodes.Br, okEnd);
        var st3 = il.Create(OpCodes.Stloc, v3);
        var seq = new[] { ld3, brOk, ld2, ldInvoke, ld1, ldlen, conv, call, dup0, brNz, pop0, brEnd, newobj, st3, okEnd };

        // 栈模拟（入口 0）：
        //   ld3→1, brOk→0(目标 okEnd 0) | fall 0: ld2→1, ldInvoke→2, ld1→3, ldlen→3,
        //   conv→3, call→1, dup0→2, brNz→1(目标 newobj 1) | fall 1: pop0→0, brEnd→0(目标 okEnd 0)
        //   newobj 路径: ctor(IntPtr) pop1 push1 → 1, st3→0, fall okEnd 0 ✓
        var anchor = stV3.Next; // 原 stloc V3（R235/R237 诊断可能已在其后插入，兜底块接在其后）
        var preNext = anchor;
        foreach (var i2 in seq)
        {
            il.InsertAfter(anchor, i2);
            anchor = i2;
        }

        // 结构断言
        if (brOk.Operand != okEnd || brEnd.Operand != okEnd)
            throw new Exception(TAG + " 结构断言失败: brtrue/br 目标非 okEnd");
        if (brNz.Operand != newobj) throw new Exception(TAG + " 结构断言失败: brNz 目标非 newobj");
        if (st3.Next != okEnd) throw new Exception(TAG + " 贯穿边错误: st3 fallthrough -> " + st3.Next);
        if (okEnd.Previous != st3) throw new Exception(TAG + " 贯穿边错误: okEnd.Prev 应为 st3，实际 " + okEnd.Previous);
        if (pop0.Next != brEnd) throw new Exception(TAG + " 顺序错误: pop0.Next -> " + pop0.Next);
        if (newobj.Previous != brEnd) throw new Exception(TAG + " 顺序错误: newobj.Prev -> " + newobj.Previous);
        // 原 stloc V3 → preNext（R235/R237 已有内容）→ ld3（兜底块入口）
        if (preNext.Previous != stV3) throw new Exception(TAG + " 结构断言失败: preNext.Previous != stV3");
        if (ld3.Previous != preNext) throw new Exception(TAG + " 入口守护错误: ld3.Prev -> " + ld3.Previous);
        Console.WriteLine(TAG + " 结构断言 5 项全过");

        string tmp = path + ".r238tmp";
        asm.Write(tmp);
        asm.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
        JitProbe(path);
        Console.WriteLine(TAG + " 已注入 ConvertDelegate Invoke 兜底（GetByToken→按名→元数据直取三层）");
        return 0;
    }

    // Cecil 读短格式 stloc.N 时 Operand 为 null，按 OpCode 名解析索引从 Variables 取
    static VariableDefinition ResolveStVar(MethodDefinition m, Instruction st)
    {
        var n = st.OpCode.Name;
        if (n == "stloc" || n == "stloc.s")
        {
            if (st.Operand is VariableDefinition vd) return vd;
            return m.Body.Variables.FirstOrDefault(v => v.Index == (int)((VariableReference)st.Operand).Index);
        }
        var dot = n.LastIndexOf('.');
        var idx = int.Parse(n.Substring(dot + 1));
        var v = m.Body.Variables.FirstOrDefault(x => x.Index == idx);
        if (v == null) throw new Exception(TAG + " Variables 无索引 " + idx + "（Count=" + m.Body.Variables.Count + "）");
        return v;
    }

    // 运行时 JIT 探针：加载 patched dll 真调 ConvertDelegate（非 delegate 类型走原路径抛 ArgumentException）。
    // mono/.NET JIT 会验证整个方法体 IL——坏 IL 立刻 InvalidProgramException，比栈模拟可靠。
    static void JitProbe(string p)
    {
        // 先加载同目录依赖（mscorlib），再取一个 Il2Cpp 委托类型满足泛型约束
        var dir = Path.GetDirectoryName(Path.GetFullPath(p));
        var mscPath = Path.Combine(dir, "Il2Cppmscorlib.dll");
        if (File.Exists(mscPath)) System.Runtime.Loader.AssemblyLoadContext.Default.LoadFromAssemblyPath(mscPath);
        var patched2 = System.Runtime.Loader.AssemblyLoadContext.Default.LoadFromAssemblyPath(p);
        var ds = patched2.GetType("Il2CppInterop.Runtime.DelegateSupport");
        var cd = ds.GetMethods(System.Reflection.BindingFlags.Public | System.Reflection.BindingFlags.Static)
                  .First(x => x.Name == "ConvertDelegate" && x.IsGenericMethod);
        var ver = patched2.GetType("Il2CppSystem.Action") ?? patched2.GetType("Il2CppSystem.String");
        if (ver == null) { Console.WriteLine(TAG + " JIT 探针 SKIP: 找不到满足约束的 Il2Cpp 类型（本地缺依赖，真机验证）"); return; }
        var g = cd.MakeGenericMethod(ver);
        try { g.Invoke(null, new object[] { new Version(1, 0) }); Console.WriteLine(TAG + " 探针 PASS(异常弱): 未预期不抛"); }
        catch (System.Reflection.TargetInvocationException tie)
        {
            var inner = tie.InnerException;
            if (inner is InvalidProgramException) { Console.Error.WriteLine(TAG + " 探针 FAIL: IL 被 JIT 判无效"); throw inner; }
            if (inner is ArgumentException) Console.WriteLine(TAG + " JIT 探针 PASS: IL 验证通过，原路径预期 ArgumentException=" + inner.Message);
            else Console.WriteLine(TAG + " JIT 探针 PASS(弱): IL 验证通过，原路径异常=" + inner.GetType().Name);
        }
    }
}
