using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R314] 真机 R312/R313：进主界面后 ConvertDelegate[UnityAction] 抛
//   System.ArgumentException: Cannot bind to the target method because its
//   signature is not compatible with that of the delegate type
//   at DynamicMethod.CreateDelegate(Type delegateType)
//   at DelegateSupport.GenerateNativeToManagedTrampoline
//   at DelegateSupport.ConvertDelegate[UnityAction] <- UnityAction.op_Implicit(Action)
//   <- UnityHelper.AddListener <- MouseOverPopup.Awake / MainMenuSetUpPatch.Postfix。
//   Awake 中途失败导致字段为空，之后每帧 MouseOverPopup.Update() 抛 171 次 NRE，
//   加上 [R236] 取证刷屏，是进游戏后严重卡顿的直接原因。
//
// 根因：R259 把 MethodSignature::_hashCode 改成 nativeMethod.Pointer.GetHashCode()，
// 而 MethodSignature.Equals 只比 _hashCode；iOS 上坏反射让 native Invoke 的 Pointer
// 无效/碰撞，ourDelegateTypes 缓存命中了另一个签名的委托类型（例如 UnityAction`2
// 的三参数类型被复用到 UnityAction 的两参数 trampoline），CreateDelegate 必然失败。
//
// 真修：GenerateNativeToManagedTrampoline 末尾不再走 GetOrCreateDelegateType 缓存，
// 直接调用 CreateDelegateType(managedMethod, signature) 按当前托管方法签名现造
// 与 DynamicMethod 完全一致的委托类型。CreateDelegateType 内部只用纯托管反射
// (managedMethod.GetParameters / ReturnType.NativeType)，不碰 iOS 坏掉的 IL2CPP 反射；
// 原 IL 的求值栈净效果逐字等价，只交换两个参数并改调用目标。
// 幂等、零跳过、不改模组 dll / IPA / PC 原生联机。
class PatchR314
{
    static int Main(string[] args)
    {
        if (args.Length < 1 || !File.Exists(args[0]))
        {
            Console.Error.WriteLine("[R314] 用法: patch_r314 <Il2CppInterop.Runtime.dll>");
            return 1;
        }
        string path = args[0];
        var asm = AssemblyDefinition.ReadAssembly(path, new ReaderParameters { ReadWrite = false, InMemory = true });
        var mod = asm.MainModule;

        var ds = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        if (ds == null) throw new Exception("[R314] 找不到 DelegateSupport");
        var gen = ds.Methods.FirstOrDefault(m => m.Name == "GenerateNativeToManagedTrampoline" &&
            m.Parameters.Count == 3 &&
            m.Parameters[0].ParameterType.FullName == "Il2CppSystem.Reflection.MethodInfo");
        if (gen == null) throw new Exception("[R314] 找不到 GenerateNativeToManagedTrampoline");
        var create = ds.Methods.FirstOrDefault(m => m.Name == "CreateDelegateType" &&
            m.Parameters.Count == 2 &&
            m.Parameters[0].ParameterType.FullName == "System.Reflection.MethodInfo");
        if (create == null) throw new Exception("[R314] 找不到 CreateDelegateType(MethodInfo, MethodSignature)");

        var il = gen.Body.GetILProcessor();
        MethodReference createRef = mod.ImportReference(create);
        int patched = 0;
        foreach (var ins in gen.Body.Instructions.ToArray())
        {
            if (ins.OpCode != OpCodes.Call || !(ins.Operand is MethodReference mr) ||
                mr.Name != "GetOrCreateDelegateType" ||
                mr.DeclaringType.FullName != "Il2CppInterop.Runtime.DelegateSupport") continue;

            // 基线 IL: ldloc.3 (trampoline); ldarg.2 (signature); ldarg.1 (managedMethod);
            //          call GetOrCreateDelegateType(MethodSignature, MethodInfo);
            //          callvirt MethodInfo::CreateDelegate(Type)
            var p1 = ins.Previous;   // ldarg.1 (managedMethod)
            var p2 = p1?.Previous;   // ldarg.2 (signature)
            if (p1 == null || p2 == null ||
                p1.OpCode != OpCodes.Ldarg_1 || p2.OpCode != OpCodes.Ldarg_2)
                throw new Exception("[R314] GetOrCreateDelegateType 前不是 ldarg.2/ldarg.1");
            // 交换压栈顺序：先 managedMethod 后 signature，调用 CreateDelegateType
            il.Replace(p2, il.Create(OpCodes.Ldarg_1));
            il.Replace(p1, il.Create(OpCodes.Ldarg_2));
            ins.Operand = createRef;
            patched++;
        }
        if (patched == 0)
        {
            bool already = gen.Body.Instructions.Any(i => i.OpCode == OpCodes.Call &&
                i.Operand is MethodReference r && r.Name == "CreateDelegateType" &&
                r.DeclaringType.FullName == "Il2CppInterop.Runtime.DelegateSupport");
            if (!already) throw new Exception("[R314] 未找到 GetOrCreateDelegateType 调用且未打过补丁");
            Console.WriteLine("[R314] 幂等跳过：已直调 CreateDelegateType");
            return 0;
        }
        // 栈等价性：两处原指令均压入 1 个参数（顺序互换），call 目标同为
        // 2 参 1 返回值（MethodSignature/MethodInfo -> Type），对求值栈净效果逐字一致。
        var call = gen.Body.Instructions.First(i => i.OpCode == OpCodes.Call &&
            i.Operand is MethodReference r && r.Name == "CreateDelegateType");
        if (call.Previous?.OpCode != OpCodes.Ldarg_2 ||
            call.Previous?.Previous?.OpCode != OpCodes.Ldarg_1 ||
            call.Next?.OpCode != OpCodes.Callvirt)
            throw new Exception("[R314] 替换后 IL 形态校验失败");

        var tmp = path + ".r314.tmp";
        asm.Write(tmp); asm.Dispose();
        File.Replace(tmp, path, null);
        Console.WriteLine($"[R314] √ GenerateNativeToManagedTrampoline 改为直调 CreateDelegateType，绕开坏哈希缓存，汇总={patched}");
        return 0;
    }
}
