// [R211] Il2CppSystem.Type.get_TypeHandle() 源头 null 守卫（治本，一处覆盖全部调用点）。
//
// 真机 R210(BUILD=e86e540)：NebulaLoader 加载失败，崩链：
//   Harmony.PatchAll -> Il2CppClassPointerStore<AsyncOperationHandle<T>>.cctor
//     -> AsyncOperationHandle<T>..cctor
//       -> MakeGenericType([Type])=null (closed generic 未 AOT)
//       -> Il2CppSystem.Type::get_TypeHandle() 在 null this 上被 call
//         -> Il2CppObjectBaseToPtrNotNull(null) -> NRE -> IL Compile Error
//   同一坏链族 R131 修过 UnityAction`2.cctor，只是那次 null 来自 token 错位。
//
// R210 按类名白名单（MethodInfoStoreGeneric_）逐个补 cctor 是打地鼠：
// AsyncOperationHandle`1 / Il2CppClassPointerStore`1 都不在那批里，继续崩。
// 治本=在 get_TypeHandle 入口判 this==null：直接返回 default(RuntimeTypeHandle)（value=0）。
// 成功路径（this 非 null）一字不动，零影响；null 路径原本必抛 NRE，现安全返回 0，
// 后续 il2cpp_class_from_type(0) 走其自带 null 分支（R122/R123 同款语义）。
//
// IL 注入（方法体最前面，栈中立）：
//   ldarg.0
//   brtrue.s <orig_first>
//   ldloca.s V_handle      ; RuntimeTypeHandle 局部变量
//   initobj RuntimeTypeHandle
//   ldloc V_handle
//   ret
//   <orig_first>: ...原方法体...
//
// 幂等：入口已是 ldarg.0; brtrue.s 则跳过。锚点断言：返回类型 RuntimeTypeHandle、
// 存在 RuntimeTypeHandle 局部变量、原首条是 ldarg.0 + call NotNull。原子写回。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class PatchGetTypeHandleNullGuard
{
    const string TYPE = "Il2CppSystem.Type";
    const string METHOD = "get_TypeHandle";
    const string RETTYPE = "Il2CppSystem.RuntimeTypeHandle";
    const string NOTNULL = "Il2CppObjectBaseToPtrNotNull";

    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine("用法: patch_gettypehandle_nullguard <Il2Cppmscorlib.dll...>"); return 2; }
        int totalChanged = 0, totalSkip = 0;

        foreach (string path in args)
        {
            if (!File.Exists(path)) { Console.Error.WriteLine("[R211] 文件不存在: " + path); return 2; }
            var resolver = new DefaultAssemblyResolver();
            resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
            var rp = new ReaderParameters { InMemory = true, ReadWrite = true, AssemblyResolver = resolver };
            var mod = ModuleDefinition.ReadModule(path, rp);

            var types = mod.GetTypes().Where(t => t.FullName == TYPE).ToList();
            if (types.Count == 0)
            { Console.Error.WriteLine("[R211] 缺类型 " + TYPE + "，跳过 " + Path.GetFileName(path)); mod.Dispose(); resolver.Dispose(); continue; }

            int changed = 0, skipped = 0;
            foreach (var t in types)
            {
                var m = t.Methods.FirstOrDefault(x => x.Name == METHOD && x.HasBody);
                if (m == null) continue;
                if (m.ReturnType == null || m.ReturnType.FullName != RETTYPE)
                { Console.Error.WriteLine("[R211] 返回类型不符: " + m.ReturnType); mod.Dispose(); resolver.Dispose(); return 4; }

                var ins = m.Body.Instructions;
                // 幂等：入口 ldarg.0 紧跟 brtrue.s
                if (ins.Count >= 2 && ins[0].OpCode == OpCodes.Ldarg_0 &&
                    (ins[1].OpCode == OpCodes.Brtrue_S || ins[1].OpCode == OpCodes.Brtrue))
                { skipped++; continue; }

                // 锚点：原首条 ldarg.0，第二条是 call NotNull
                if (ins.Count < 2 || ins[0].OpCode != OpCodes.Ldarg_0 ||
                    ins[1].OpCode != OpCodes.Call ||
                    !(ins[1].Operand is MethodReference mr) || mr.Name != NOTNULL)
                { Console.Error.WriteLine("[R211] 锚点缺失(非 ldarg.0+call NotNull): " + t.FullName); mod.Dispose(); resolver.Dispose(); return 5; }

                // 找／建 RuntimeTypeHandle 局部变量
                VariableDefinition vh = m.Body.Variables.FirstOrDefault(v => v.VariableType.FullName == RETTYPE);
                if (vh == null)
                {
                    vh = new VariableDefinition(mod.ImportReference(m.ReturnType));
                    m.Body.Variables.Add(vh);
                }
                int vhIdx = m.Body.Variables.IndexOf(vh);

                var ilp = m.Body.GetILProcessor();
                var origFirst = ins[0];
                // 入口插：ldarg.0 ; brtrue.s origFirst ; ldloca V ; initobj ; ldloc V ; ret
                ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldarg_0));
                var br = ilp.Create(OpCodes.Brtrue_S, origFirst);
                ilp.InsertBefore(origFirst, br);
                ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldloca, vh));
                ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Initobj, mod.ImportReference(m.ReturnType)));
                ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldloc, vh));
                ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ret));
                changed++;
                Console.WriteLine($"[R211] {TYPE}::{METHOD} 入口 null guard 注入 (V_{vhIdx})");
            }

            string tmp = null;
            if (changed > 0) { tmp = path + ".r211.tmp"; mod.Write(tmp); }
            mod.Dispose(); resolver.Dispose();
            if (changed > 0) { File.Copy(tmp, path, true); File.Delete(tmp); }
            Console.WriteLine($"[R211] {Path.GetFileName(path)}: {changed} 注入, {skipped} 跳过");
            totalChanged += changed; totalSkip += skipped;
        }
        Console.WriteLine($"[R211] 合计 {totalChanged} 注入, {totalSkip} 跳过");
        return 0;
    }
}
