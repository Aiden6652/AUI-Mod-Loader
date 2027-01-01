// [R299] 修 R197 SKIP UnityEngine.Object cctor 导致 NativeMethodInfoPtr_* 全为 0。
// 真机日志 5895-5896：[R197] SKIP bad-chain cctor UnityEngine.Object（放行会 R195 活锁），
// 故 Il2CppClassPointerStore<UnityEngine.Object>.NativeClassPtr 与 UnityEngine.Object
// 的全部 NativeMethodInfoPtr_* 静态字段恒 0；CreateObject 里的 Object.op_Inequality
// 取到 0 -> il2cpp_runtime_invoke(0) -> 守卫返回 0 -> il2cpp_object_unbox(0) NRE。
// R295 的按名兜底依赖 NativeClassPtr（也是 0）故从未生效。
//
// 修法（零跳过、零伪造、不重启坏链 cctor、不改 UnityFramework）：
// 复用 R230 已真机验证的 Il2CppClassPointerStore::GetNativeClassPointer(Type)
// 特判直取链（遍历 IL2CPP.ourImagesMap + il2cpp_class_from_name，不依赖 cctor），
// 在 UnityEngine.Object 每个 NativeMethodInfoPtr_* 读取点前做一次惰性按名解析：
//   if (fld == 0) { klass = GetNativeClassPointer(typeof(UnityEngine.Object));
//                   if (klass != 0) { 回填 NativeClassPtr;
//                     fld = il2cpp_class_get_method_from_name(klass, m.Name, m.Parameters.Count); } }
// 覆盖整类全部 interop 方法，非 UnityEngine.Object 一字不动；正常路径（fld!=0）零开销。
using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R299]";
    const string MODULE = "nebula_guard";

    static MethodReference diagP, getNativeClassPtr, classGetMethodByName, getTypeFromHandle;
    static TypeReference tIntPtr;
    static FieldReference nativeClassField;
    static TypeDefinition objType;

    static bool Tagged(MethodDefinition m)
        => m.HasBody && m.Body.Instructions.Any(i =>
            i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.StartsWith(TAG + " "));

    static MethodReference AddPInvoke(ModuleDefinition mod, TypeDefinition type, string name,
        TypeReference ret, params TypeReference[] ps)
    {
        var existing = type.Methods.FirstOrDefault(x => x.Name == name);
        if (existing != null) return existing;
        var mr = new MethodReference(name, ret, type) { HasThis = false };
        foreach (var p in ps) mr.Parameters.Add(new ParameterDefinition(p));
        var mref = mod.ModuleReferences.FirstOrDefault(x => x.Name == MODULE)
                   ?? new ModuleReference(MODULE);
        if (!mod.ModuleReferences.Contains(mref)) mod.ModuleReferences.Add(mref);
        var md = new MethodDefinition(name,
            MethodAttributes.Public | MethodAttributes.Static | MethodAttributes.PInvokeImpl
                | MethodAttributes.HideBySig, ret);
        foreach (var p in ps) md.Parameters.Add(new ParameterDefinition(p));
        md.PInvokeInfo = new PInvokeInfo(PInvokeAttributes.CallConvCdecl
                                         | PInvokeAttributes.CharSetAnsi, name, mref);
        type.Methods.Add(md);
        Console.WriteLine(TAG + " + 注入 P/Invoke " + MODULE + ":" + name);
        return mr;
    }

    static void VerifyStack(MethodBody body)
    {
        var ins = body.Instructions;
        int[] depth = new int[ins.Count];
        for (int i = 0; i < ins.Count; i++) depth[i] = -9999;
        depth[0] = 0;
        var q = new Queue<int>();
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
                case Code.Ldloca: case Code.Ldloca_S: case Code.Ldarga: case Code.Ldarga_S:
                case Code.Ldtoken: push = 1; break;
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

    static void InsertBefore(ILProcessor il, Instruction anchor, params Instruction[] seq)
    {
        foreach (var s in seq) il.InsertBefore(anchor, s);
    }

    static int Main(string[] argv)
    {
        if (argv.Length != 2)
        {
            Console.Error.WriteLine("usage: patch_r299 <UnityEngine.CoreModule.dll> <Il2CppInterop.Runtime.dll>");
            return 2;
        }
        try
        {
            var core = AssemblyDefinition.ReadAssembly(argv[0],
                new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                                       AssemblyResolver = new DefaultAssemblyResolver() });
            var ip = AssemblyDefinition.ReadAssembly(argv[1],
                new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                                       AssemblyResolver = new DefaultAssemblyResolver() });
            var cm = core.MainModule;
            var im = ip.MainModule;
            tIntPtr = cm.TypeSystem.IntPtr;

            var storeDef = im.GetTypes().FirstOrDefault(x => x.FullName == "Il2CppInterop.Runtime.Il2CppClassPointerStore");
            var il2cpp = im.GetTypes().FirstOrDefault(x => x.FullName == "Il2CppInterop.Runtime.IL2CPP");
            if (storeDef == null || il2cpp == null) throw new Exception("找不到 Il2CppInterop 类型");
            getNativeClassPtr = cm.ImportReference(storeDef.Methods.FirstOrDefault(x =>
                x.Name == "GetNativeClassPointer" && x.Parameters.Count == 1)
                ?? throw new Exception("找不到 R230 GetNativeClassPointer(Type)"));
            classGetMethodByName = cm.ImportReference(il2cpp.Methods.FirstOrDefault(x =>
                x.Name == "il2cpp_class_get_method_from_name" && x.Parameters.Count == 3)
                ?? throw new Exception("找不到 il2cpp_class_get_method_from_name"));
            getTypeFromHandle = cm.ImportReference(typeof(Type).GetMethod("GetTypeFromHandle"));
            var storeInst = new GenericInstanceType(cm.ImportReference(storeDef));
            objType = cm.GetTypes().FirstOrDefault(x => x.FullName == "UnityEngine.Object")
                      ?? throw new Exception("找不到 UnityEngine.Object");
            storeInst.GenericArguments.Add(objType);
            nativeClassField = new FieldReference("NativeClassPtr", tIntPtr, storeInst);
            diagP = AddPInvoke(cm, objType, "nebula_diag_p", cm.TypeSystem.Void,
                               cm.TypeSystem.String, tIntPtr);

            int patchedMethods = 0, patchedSites = 0;
            foreach (var m in objType.Methods.Where(x => x.HasBody))
            {
                var sites = m.Body.Instructions.Where(i =>
                    i.OpCode == OpCodes.Ldsfld && i.Operand is FieldReference fr &&
                    fr.DeclaringType.FullName == "UnityEngine.Object" &&
                    fr.Name.StartsWith("NativeMethodInfoPtr_")).ToList();
                if (sites.Count == 0) continue;
                if (Tagged(m)) { Console.WriteLine(TAG + " " + m.Name + " 已插过（幂等）"); continue; }

                var vKlass = new VariableDefinition(tIntPtr);
                var vFix = new VariableDefinition(tIntPtr);
                m.Body.Variables.Add(vKlass);
                m.Body.Variables.Add(vFix);
                var il = m.Body.GetILProcessor();
                foreach (var site in sites)
                {
                    var fld = (FieldReference)site.Operand;
                    var keep = il.Create(OpCodes.Nop);
                    var haveKlass = il.Create(OpCodes.Nop);
                    var havePtr = il.Create(OpCodes.Nop);
                    InsertBefore(il, site,
                        il.Create(OpCodes.Ldsfld, fld),
                        il.Create(OpCodes.Brtrue, keep),
                        il.Create(OpCodes.Ldtoken, objType),
                        il.Create(OpCodes.Call, getTypeFromHandle),
                        il.Create(OpCodes.Call, getNativeClassPtr),
                        il.Create(OpCodes.Stloc, vKlass),
                        il.Create(OpCodes.Ldloc, vKlass),
                        il.Create(OpCodes.Brtrue, haveKlass),
                        il.Create(OpCodes.Br, keep),
                        haveKlass,
                        il.Create(OpCodes.Ldsfld, nativeClassField),
                        il.Create(OpCodes.Brtrue, havePtr),
                        il.Create(OpCodes.Ldloc, vKlass),
                        il.Create(OpCodes.Stsfld, nativeClassField),
                        havePtr,
                        il.Create(OpCodes.Ldloc, vKlass),
                        il.Create(OpCodes.Ldstr, m.Name),
                        m.Parameters.Count == 0 ? il.Create(OpCodes.Ldc_I4_0)
                        : m.Parameters.Count == 1 ? il.Create(OpCodes.Ldc_I4_1)
                        : m.Parameters.Count == 2 ? il.Create(OpCodes.Ldc_I4_2)
                        : il.Create(OpCodes.Ldc_I4, m.Parameters.Count),
                        il.Create(OpCodes.Call, classGetMethodByName),
                        il.Create(OpCodes.Stloc, vFix),
                        il.Create(OpCodes.Ldloc, vFix),
                        il.Create(OpCodes.Stsfld, fld),
                        il.Create(OpCodes.Ldstr, TAG + " " + m.Name),
                        il.Create(OpCodes.Ldloc, vFix),
                        il.Create(OpCodes.Call, diagP),
                        keep);
                    patchedSites++;
                }
                VerifyStack(m.Body);
                patchedMethods++;
            }
            if (patchedMethods == 0 && patchedSites == 0)
                Console.WriteLine(TAG + " 所有目标已插过（幂等）");
            else
            {
                string tmp = argv[0] + ".r299tmp";
                core.Write(tmp);
                core.Dispose(); ip.Dispose();
                File.Copy(tmp, argv[0], true);
                File.Delete(tmp);
                Console.WriteLine(TAG + " √ 完成：" + patchedMethods + " 方法 / " + patchedSites +
                                  " 处 NativeMethodInfoPtr 惰性按名解析，IL 栈校验通过");
            }
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine(TAG + " !! 补丁失败: " + e); return 1; }
    }
}
