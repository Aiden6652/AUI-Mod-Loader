// [R215] Class_FromIl2CppType_Hook.Hook 源头 null 守卫（音乐桥 NRE 治本，一处覆盖全部调用点）。
//
// 真机 R214(BUILD=0672b1c)：批量 brk 完全成功（4 批 163 个 hook 全写入、全程不卡死），
// 但 PatchAll 仍异常终止 seq=83 ok=81（正常应>=150），崩链：
//   Harmony.PatchAll -> Il2CppClassPointerStore<AsyncOperationHandle<T>>.cctor
//     -> AsyncOperationHandle<T>..cctor -> Class_FromIl2CppType_Hook.Hook(Il2CppType* type, bool)
//       -> ldfld data on type==null -> NRE  (IL Compile Error / TypeInitializationException)
// 与 R211 get_TypeHandle null guard 是同一条坏链的下一环：
//   R211 让 get_TypeHandle 在 null this 上返回 default(RuntimeTypeHandle)=0，
//   下游 il2cpp_class_from_type(0) 内部走 class_from_il2cpp_type 时把 null 传进本 Hook，
//   Hook 第一条 ldfld type->data 直接解引用 null -> NRE。
//
// 反编译 Il2CppInterop.Runtime.dll 的 Hook 方法实证（两个 NRE 点）：
//   [0] ldarg.1 ; ldfld data        <- type==null 时 NRE（本次崩点）
//   ...
//   [尾] ldarg.0 ; call get_Original ; ldarg.1 ; ldarg.2 ; callvirt Invoke
//                                       <- Original==null 时 callvirt NRE（保险）
//
// 修法：入口加 type 判空 + Original 调用前判空，均返回 null Il2CppClass* (=0)，
// 让下游 il2cpp 走其自带 null 分支（R122/R123/R211 同款语义）。成功路径一字不动。
//
// IL 注入（全部栈中立）：
//   Guard1 入口：ldarg.1 ; brtrue.s <orig> ; ldc.i4.0 ; conv.u ; ret ; <orig>:...
//   Guard2 尾部：在 call get_Original 之后插 dup ; brtrue.s <next> ; pop ; ldc.i4.0 ; conv.u ; ret
//
// 幂等：入口已 ldarg.1+brtrue.s 则跳过 Guard1；call get_Original 后已 dup 则跳过 Guard2。
// 锚点断言：返回类型是指针、首条 ldarg.1、存在 get_Original 调用。原子写回。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class PatchFromIl2CppTypeNullGuard
{
    const string TYPE = "Il2CppInterop.Runtime.Injection.Hooks.Class_FromIl2CppType_Hook";
    const string METHOD = "Hook";
    const string GETORIG = "get_Original";

    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine("用法: patch_fromil2cpptype_nullguard <Il2CppInterop.Runtime.dll...>"); return 2; }
        int totalChanged = 0, totalSkip = 0;

        foreach (string path in args)
        {
            if (!File.Exists(path)) { Console.Error.WriteLine("[R215] 文件不存在: " + path); return 2; }
            var resolver = new DefaultAssemblyResolver();
            resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
            var rp = new ReaderParameters { InMemory = true, ReadWrite = true, AssemblyResolver = resolver };
            var mod = ModuleDefinition.ReadModule(path, rp);

            var types = mod.GetTypes().Where(t => t.FullName == TYPE).ToList();
            if (types.Count == 0)
            { Console.Error.WriteLine("[R215] 缺类型 " + TYPE + "，跳过 " + Path.GetFileName(path)); mod.Dispose(); resolver.Dispose(); continue; }

            int changed = 0, skipped = 0;
            foreach (var t in types)
            {
                var m = t.Methods.FirstOrDefault(x => x.Name == METHOD && x.HasBody);
                if (m == null) continue;
                if (m.ReturnType == null || !m.ReturnType.IsPointer)
                { Console.Error.WriteLine("[R215] 返回类型非指针: " + m.ReturnType); mod.Dispose(); resolver.Dispose(); return 4; }

                var ins = m.Body.Instructions;
                var ilp = m.Body.GetILProcessor();

                // ---- Guard1: 入口 type==null -> 返回 0 ----
                if (ins.Count >= 2 && ins[0].OpCode == OpCodes.Ldarg_1 &&
                    (ins[1].OpCode == OpCodes.Brtrue_S || ins[1].OpCode == OpCodes.Brtrue))
                {
                    skipped++;   // 幂等
                }
                else
                {
                    if (ins.Count < 1 || ins[0].OpCode != OpCodes.Ldarg_1)
                    { Console.Error.WriteLine("[R215] Guard1 锚点缺失(首条非 ldarg.1): " + t.FullName); mod.Dispose(); resolver.Dispose(); return 5; }
                    var origFirst = ins[0];
                    ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldarg_1));
                    ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Brtrue_S, origFirst));
                    ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldc_I4_0));
                    ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Conv_U));
                    ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ret));
                    changed++;
                    Console.WriteLine("[R215] Guard1 入口 type null guard 注入");
                }

                // ---- Guard2: 每个 call get_Original 后插 Original==null -> 返回 0 ----
                var origCalls = m.Body.Instructions
                    .Where(i => i.OpCode == OpCodes.Call && i.Operand is MethodReference mr && mr.Name == GETORIG)
                    .ToList();
                foreach (var oc in origCalls)
                {
                    if (oc.Next != null && oc.Next.OpCode == OpCodes.Dup) continue;   // 幂等
                    var next = oc.Next;
                    if (next == null)
                    { Console.Error.WriteLine("[R215] Guard2 锚点缺失(get_Original 后无指令)"); mod.Dispose(); resolver.Dispose(); return 6; }
                    var cur = oc;
                    Action<Instruction> after = x => { ilp.InsertAfter(cur, x); cur = x; };
                    after(ilp.Create(OpCodes.Dup));
                    after(ilp.Create(OpCodes.Brtrue_S, next));
                    after(ilp.Create(OpCodes.Pop));
                    after(ilp.Create(OpCodes.Ldc_I4_0));
                    after(ilp.Create(OpCodes.Conv_U));
                    after(ilp.Create(OpCodes.Ret));
                    changed++;
                    Console.WriteLine("[R215] Guard2 Original null guard 注入");
                }
            }

            string tmp = null;
            if (changed > 0) { tmp = path + ".r215.tmp"; mod.Write(tmp); }
            mod.Dispose(); resolver.Dispose();
            if (changed > 0) { File.Copy(tmp, path, true); File.Delete(tmp); }
            Console.WriteLine($"[R215] {Path.GetFileName(path)}: {changed} 注入, {skipped} 跳过");
            totalChanged += changed; totalSkip += skipped;
        }
        Console.WriteLine($"[R215] 合计 {totalChanged} 注入, {totalSkip} 跳过");
        return 0;
    }
}
