// R210: 真修泛型 MethodInfoStore cctor 的 NRE（纠正 R209 判据）。
//
// 真机 R209(ab39b8d)：R209 的 CPS<T>==0 guard 没命中——cctor-init 打印 3 次说明泛型闭包
// 已解析、CPS<T> 非0，但 NRE 依旧。dump IL 定位真正的 null 源头：
//   IL_0031: MakeGenericMethod([Type])  <- closed generic 在 il2cpp 二进制里没 AOT 生成 -> null
//   IL_0036: Il2CppObjectBaseToPtrNotNull(null) -> NRE ← 实际崩点
// get_TypeHandle()/AsyncOperationHandle`1.cctor 也是同一坏链模板（都终结于 NotNull(null)）。
//
// 判据必须是 MakeGenericMethod 的【返回值是否为 null】——所有情况下 NRE 的直接前驱。
//
// 修法：在 MakeGenericMethod 与 NotNull 之间插 null-guard（栈中立，成功路径零影响）：
//   dup ; brtrue.s <NotNull> ; pop ; ldc.i4.0 ; conv.i ; stsfld Pointer ; ret
// 幂等：检测 MakeGenericMethod 后紧跟 dup 则跳过；原子写回；锚点断言。
// 批量：覆盖入参所有 dll 里全部 MethodInfoStoreGeneric_* cctor。
using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine("用法: patch_addcomponent_cctor <dll...>"); return 2; }
        int totalChanged = 0, totalSkip = 0;

        foreach (string path in args)
        {
            if (!System.IO.File.Exists(path)) { Console.Error.WriteLine("[R210] 文件不存在: " + path); return 2; }

            // 每个 dll 独立 resolver（用同目录解析依赖），读完即 dispose，避免跨 dll 句柄缓存占用
            var resolver = new DefaultAssemblyResolver();
            resolver.AddSearchDirectory(System.IO.Path.GetDirectoryName(System.IO.Path.GetFullPath(path)));
            var rp = new ReaderParameters { InMemory = true, ReadWrite = true, AssemblyResolver = resolver };
            var mod = ModuleDefinition.ReadModule(path, rp);

            var cctors = mod.GetTypes()
                .Where(t => t.FullName.Contains("MethodInfoStoreGeneric_"))
                .SelectMany(t => t.Methods.Where(m => m.Name == ".cctor" && m.HasBody))
                .ToList();

            int changed = 0, skipped = 0;
            foreach (var cctor in cctors)
            {
                var ins = cctor.Body.Instructions;
                var mgmCall = ins.FirstOrDefault(i => i.OpCode == OpCodes.Call &&
                    i.Operand is MethodReference mr && mr.Name == "MakeGenericMethod");
                var notNullCall = ins.FirstOrDefault(i => i.OpCode == OpCodes.Call &&
                    i.Operand is MethodReference mr2 && mr2.Name == "Il2CppObjectBaseToPtrNotNull");
                var ptrStore = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld &&
                    i.Operand is FieldReference f2 && f2.Name == "Pointer");
                if (mgmCall == null || notNullCall == null || ptrStore == null)
                { Console.Error.WriteLine("[R210] x 锚点缺失: " + cctor.DeclaringType.FullName); mod.Dispose(); resolver.Dispose(); return 4; }

                var pointerField = (FieldReference)ptrStore.Operand;
                int mgmIdx = ins.IndexOf(mgmCall);
                if (mgmIdx + 1 < ins.Count && ins[mgmIdx + 1].OpCode == OpCodes.Dup)
                { skipped++; continue; }

                var ilp = cctor.Body.GetILProcessor();
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Dup));
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Brtrue_S, notNullCall));
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Pop));
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Ldc_I4_0));
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Conv_I));
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Stsfld, pointerField));
                ilp.InsertBefore(notNullCall, ilp.Create(OpCodes.Ret));
                changed++;
            }

            string tmp = null;
            if (changed > 0)
            {
                tmp = path + ".r210.tmp";
                mod.Write(tmp);
            }
            mod.Dispose();
            resolver.Dispose();
            if (changed > 0)
            {
                System.IO.File.Copy(tmp, path, true);
                System.IO.File.Delete(tmp);
            }
            Console.WriteLine($"[R210] {System.IO.Path.GetFileName(path)}: {changed} 处注入, {skipped} 跳过");
            totalChanged += changed; totalSkip += skipped;
        }

        Console.WriteLine($"[R210] 合计 {totalChanged} 处注入, {totalSkip} 跳过");
        return 0;
    }
}
