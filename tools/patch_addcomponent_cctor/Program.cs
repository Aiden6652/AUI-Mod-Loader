// R209: 真修音乐桥 AddComponent<T> 泛型 MethodInfoStore cctor 的 NRE。
//
// 真机 R208 日志(BUILD=b399f49)：AudioBridge 插件 Load() 调
//   GameObject.AddComponent<BridgeRunner>() ->
//     UnityEngine.GameObject/MethodInfoStoreGeneric_AddComponent_Public_T_0`1<BridgeRunner>..cctor()
//       -> Il2CppObjectBaseToPtrNotNull(null) -> TypeInitializationException
//   → BridgeRunner 没挂上 → 大厅没声音（被插件 catch 成 Warning，不影响进大厅）。
//
// 反编译 IL 根因（唯一确定，UnityEngine.CoreModule.dll 的 interop wrapper，18 条指令）：
//   IL_001c: ldsfld CPS<T>::NativeClassPtr          <- T=BridgeRunner(RegisterTypeInIl2Cpp 注入类型)
//   IL_0021: il2cpp_class_get_type(0)               <- 注入未完成, 指针=0
//   IL_0026: Type.internal_from_handle(0)           <- null
//   IL_0031: MakeGenericMethod([null])              <- null
//   IL_0036: Il2CppObjectBaseToPtrNotNull(null)     <- NRE ← 崩点
//   IL_003b: il2cpp_method_get_from_reflection      <- managed wrapper, HasGetMethodFromReflection 时
//                                                      把参数原样透传给原生 _il2cpp_method_get_from_reflection
//   IL_0040: stsfld ...::Pointer
// 与 R132/R134 修 UnityAction`2 cctor 同族（泛型 interop cctor 拿 0 指针走坏链），
// 区别：R132 的 T 是固定引擎类型(Scene/LoadSceneMode)可按名字 GetIl2CppClass 直取；
//       本例 T 是运行时注入类型 BridgeRunner，无固定名可查，不能套 R132。
//
// 为什么不能简单把 NotNull 换成 ToPtr(null-safe)：
//   那样 Pointer=0 会流到 IL_003b il2cpp_method_get_from_reflection(0)，后者在
//   HasGetMethodFromReflection 时把 0 透传原生调用 → 潜在 SIGSEGV（把托管 NRE 换成 native 崩）。
//
// 修法（真修复·非绕过·跨版本/设备/iOS·不碰用户模组·成功路径零影响）：
//   在 cctor 入口插入 early-return guard（与 R125 null 守卫同构）：
//     ldsfld CPS<T>::NativeClassPtr ; brtrue.s <原入口>   // 指针有效→原样执行整段
//     ldc.i4.0 ; conv.i ; stsfld ...::Pointer ; ret       // 注入未完成→Pointer=0 干净返回
//   注入未完成时完全不碰 native，cctor 正常结束（不再抛异常中断插件 Load）；
//   注入完成后真正 AddComponent 时 CPS 指针已设，走原逻辑拿到有效 Pointer；
//   即使某路径 Pointer 仍为 0，il2cpp_runtime_invoke 有 R123 的 method==0 守卫兜底，不崩。
// 幂等：检测入口 guard 序列存在则跳过；原子写回；锚点断言+cps/pointer字段存在+栈中立。
using System;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    static int Main(string[] args)
    {
        if (args.Length < 1) { Console.Error.WriteLine("用法: patch_addcomponent_cctor <UnityEngine.CoreModule.dll>"); return 2; }
        string path = args[0];
        if (!System.IO.File.Exists(path)) { Console.Error.WriteLine("[R209] 文件不存在: " + path); return 2; }

        var mod = ModuleDefinition.ReadModule(path, new ReaderParameters { InMemory = true, ReadWrite = true });

        var cctors = mod.GetTypes()
            .Where(t => t.FullName.Contains("MethodInfoStoreGeneric_AddComponent"))
            .SelectMany(t => t.Methods.Where(m => m.Name == ".cctor" && m.HasBody))
            .ToList();
        if (cctors.Count == 0) { Console.Error.WriteLine("[R209] x 找不到 MethodInfoStoreGeneric_AddComponent cctor"); return 3; }

        int changed = 0, skipped = 0;
        foreach (var cctor in cctors)
        {
            var ins = cctor.Body.Instructions;

            // 锚点：精确找 CPS<T>.NativeClassPtr（T=泛型参数、注入类型、坏链源头），
            // 不能抓 CPS<UnityEngine.GameObject>（那个指针始终有效，guard 永不触发）。
            // 判据：DeclaringType 是 GenericInstanceType 且唯一泛型实参是 GenericParameter。
            var cpsLoad = ins.FirstOrDefault(i => i.OpCode == OpCodes.Ldsfld &&
                i.Operand is FieldReference f && f.Name == "NativeClassPtr" &&
                f.DeclaringType is GenericInstanceType git &&
                git.ElementType.FullName.Contains("Il2CppClassPointerStore") &&
                git.GenericArguments.Count == 1 && git.GenericArguments[0].IsGenericParameter);
            var ptrStore = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld &&
                i.Operand is FieldReference f2 && f2.Name == "Pointer");
            if (cpsLoad == null || ptrStore == null)
            { Console.Error.WriteLine("[R209] x 锚点缺失(cps ldsfld / pointer stsfld): " + cctor.DeclaringType.FullName); return 4; }

            var cpsField = (FieldReference)cpsLoad.Operand;
            var pointerField = (FieldReference)ptrStore.Operand;

            // 幂等检测：入口 guard 序列 ldc.i4.0 / conv.i / stsfld Pointer 已存在则跳过
            bool hasGuard = false;
            for (int k = 0; k + 2 < ins.Count; k++)
                if (ins[k].OpCode == OpCodes.Ldc_I4_0 &&
                    ins[k + 1].OpCode == OpCodes.Conv_I &&
                    ins[k + 2].OpCode == OpCodes.Stsfld &&
                    ReferenceEquals(ins[k + 2].Operand, pointerField)) { hasGuard = true; break; }
            if (hasGuard) { skipped++; Console.WriteLine("[R209]   " + cctor.DeclaringType.FullName + " 已注入 guard，跳过"); continue; }

            var ilp = cctor.Body.GetILProcessor();
            var origFirst = ins[0];

            // 入口插入：CPS<T>.NativeClassPtr==0 → Pointer=0 → ret；否则跳原入口
            ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldsfld, cpsField));
            ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Brtrue_S, origFirst));
            ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ldc_I4_0));
            ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Conv_I));
            ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Stsfld, pointerField));
            ilp.InsertBefore(origFirst, ilp.Create(OpCodes.Ret));

            changed++;
            Console.WriteLine("[R209]   √ " + cctor.DeclaringType.FullName + " : 入口 early-return guard（CPS=0→Pointer=0 干净返回）");
        }

        if (changed == 0) { Console.WriteLine("[R209] 已全部注入（幂等跳过）"); mod.Dispose(); return 0; }

        string tmp = path + ".r209.tmp";
        mod.Write(tmp);
        mod.Dispose();
        System.IO.File.Copy(tmp, path, true);
        System.IO.File.Delete(tmp);
        Console.WriteLine("[R209] √ AddComponent<T> cctor early-return guard 已写回（" + changed + " 处，" + skipped + " 跳过）");
        return 0;
    }
}
