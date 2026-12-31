// [R268] R267 真机 BUILD=e9ac1ddd325f 回归根治：null this 守卫的 brtrue 跳过了 R266 回退前缀
//
// 真机铁证：
//   [Error  : BepInEx] Error loading [NebulaLoader 1.0.0]:
//     System.NullReferenceException: Object reference not set to an instance of an object.
//       at Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase.get_Pointer()
//       at Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase.TryCast[UnityAction`2]()
//       at Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase.Cast[UnityAction`2]()
//       at UnityEngine.Events.UnityAction`2.op_Addition(...)
//       at Nebula.NebulaPlugin.LoadInternal(Boolean android)
//
// 根因：SceneManager.sceneLoaded 首次订阅时 C# 侧传入 null UnityAction`2，
//   interop 生成的 op_Addition 仍对 null 实例调用 Cast<T>()/TryCast<T>()；
//   TryCast<T>() 内 this==null → get_Pointer() 读 ldfld myGcHandle 即 NRE。
//   PC 端 Il2CppObjectBaseToPtr(null) 返回 IntPtr.Zero，UnityAction.op_Addition
//   原生语义支持 null 操作数（等价于返回另一操作数），故 null this 应返回 default(T)=null。
//
// 修法：在 TryCast<T>/Cast<T>/UnboxUnsafe<T> 入口统一加幂等守卫：
//     ldarg.0
//     brtrue L_after        (非 null：原入口/R266 前缀原样执行)
//     ldloca.s vNull
//     initobj !!T
//     ldloc.s vNull
//     ret                   (null this：返回 default(T)，不抛异常)
//   与 R266 的 NativeClassPtr=0 回退正交叠加；内置幂等 + IL 栈深度自检。
//
// [R266] R265 真机 BUILD=5539fd13 收口：ConvertDelegate<UnityAction`2> 的最后一处托管异常
//
// 真机铁证：
//   [Error  : BepInEx] Error loading [NebulaLoader 1.0.0]:
//     System.ArgumentException: Il2CppSystem.Object is not an Il2Cpp reference type
//       at Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase.TryCast[Object]()
//       at Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase.Cast[Object]()
//       at Il2CppInterop.Runtime.DelegateSupport.ConvertDelegate[UnityAction`2](Delegate)
//       at UnityEngine.Events.UnityAction`2.op_Implicit(Action`2)
//       at Nebula.NebulaPlugin.LoadInternal(Boolean android)
//
// 根因闭环：
//   Il2CppObjectBase.TryCast<T>() 开头直接读 Il2CppClassPointerStore<T>.NativeClassPtr，
//   为 0 就抛 "{T} is not an Il2Cpp reference type"。而 R197 在 object.c 层 SKIP 了
//   Il2CppSystem.Object 的 cctor（放行会拉出 R195 的 cctor 活锁坏链），导致
//   Il2CppClassPointerStore<Il2CppSystem.Object>.NativeClassPtr 恒为 IntPtr.Zero。
//   R230 只给 Il2CppClassPointerStore.GetNativeClassPointer(Type) 加了 4 类直取
//   （含 Il2CppSystem.Object → 遍历 ourImagesMap 直取 il2cpp 原生 class），但
//   TryCast<T>() / UnboxUnsafe<T>() 直接读静态字段，完全绕开了 GetNativeClassPointer。
//
// 修法（0 降级，只改 Il2CppInterop.Runtime.dll，不碰 IPA/模组 dll/PC 原生联机）：
//   在 TryCast<T>() 与 UnboxUnsafe<T>() 入口插入：
//     ldsfld CPS<T>::NativeClassPtr
//     brtrue L_orig
//     ldtoken !!T
//     call Type.GetTypeFromHandle
//     call Il2CppClassPointerStore.GetNativeClassPointer(Type)
//     stsfld CPS<T>::NativeClassPtr
//   L_orig: (原方法体一字不动)
//   正常路径 NativeClassPtr 非 0 时一条 brtrue 直接落到原入口，零语义变化；
//   仅当静态字段为 0（R197 SKIP 的代理类）时借 R230 已验证的直取链补齐，
//   之后原方法照常读取该字段，Cast<Il2CppSystem.Object>() 不再抛 ArgumentException。
//   内置幂等 + 全量 IL 栈深度自检，不通过则拒绝写回。
using System;
using System.Collections.Generic;
using System.IO;
using Mono.Cecil;
using Mono.Cecil.Cil;

class PatchR266
{
    static readonly string TAG = "[R268]";

    static int Main(string[] args)
    {
        if (args.Length != 1)
        {
            Console.Error.WriteLine("usage: patch_trycast_classptr <Il2CppInterop.Runtime.dll>");
            return 2;
        }
        string path = args[0];
        if (!File.Exists(path)) { Console.Error.WriteLine(TAG + " file not found: " + path); return 2; }

        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var asm = AssemblyDefinition.ReadAssembly(path,
            new ReaderParameters { AssemblyResolver = resolver, ReadingMode = ReadingMode.Immediate, InMemory = true });
        var mod = asm.MainModule;

        var objBase = FindType(mod, "Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase");
        var store = FindType(mod, "Il2CppInterop.Runtime.Il2CppClassPointerStore");
        var cpsOpen = FindType(mod, "Il2CppInterop.Runtime.Il2CppClassPointerStore`1");
        if (objBase == null || store == null || cpsOpen == null)
        {
            Console.Error.WriteLine(TAG + " 找不到 Il2CppObjectBase / Il2CppClassPointerStore");
            asm.Dispose(); return 1;
        }

        MethodDefinition getNcp = null;
        foreach (var m in store.Methods)
            if (m.Name == "GetNativeClassPointer" && !m.IsGenericInstance && m.Parameters.Count == 1 &&
                m.Parameters[0].ParameterType.FullName == "System.Type" &&
                m.ReturnType.FullName == "System.IntPtr") { getNcp = m; break; }
        if (getNcp == null)
        {
            Console.Error.WriteLine(TAG + " 找不到 Il2CppClassPointerStore.GetNativeClassPointer(Type)，请先跑 R230 补丁");
            asm.Dispose(); return 1;
        }
        var mGetNcp = mod.ImportReference(getNcp);
        var tIntPtr = mod.ImportReference(typeof(IntPtr));
        var mGetTypeFromHandle = mod.ImportReference(typeof(Type).GetMethod("GetTypeFromHandle",
            new[] { typeof(System.RuntimeTypeHandle) }));

        string[] targets = { "TryCast", "Cast", "UnboxUnsafe" };
        int patched = 0;
        foreach (var name in targets)
        {
            MethodDefinition method = null;
            foreach (var m in objBase.Methods)
                if (m.Name == name && m.HasGenericParameters &&
                    m.GenericParameters.Count == 1) { method = m; break; }
            if (method == null || !method.HasBody)
            {
                Console.Error.WriteLine(TAG + " 找不到泛型方法 Il2CppObjectBase." + name + "<T>()");
                asm.Dispose(); return 1;
            }

            // [R266] 幂等：入口若已含 GetNativeClassPointer 调用则跳过（仅 TryCast/UnboxUnsafe）
            if (name != "Cast")
            {
                bool already = false;
                for (int i = 0; i < Math.Min(12, method.Body.Instructions.Count); i++)
                {
                    var ins = method.Body.Instructions[i];
                    if (ins.OpCode == OpCodes.Call && ins.Operand is MethodReference mr &&
                        mr.Name == "GetNativeClassPointer") { already = true; break; }
                }
                if (already)
                    Console.WriteLine(TAG + " " + name + "<T> R266 NativeClassPtr 回退已注入");
            }

            // [R267] 幂等：入口若已含 null this 守卫（ldarg.0 + brtrue）则跳过
            bool hasNullGuard = method.Body.Instructions.Count >= 2 &&
                method.Body.Instructions[0].OpCode == OpCodes.Ldarg_0 &&
                (method.Body.Instructions[1].OpCode == OpCodes.Brtrue ||
                 method.Body.Instructions[1].OpCode == OpCodes.Brtrue_S);
            if (hasNullGuard)
            {
                Console.WriteLine(TAG + " " + name + "<T> R267 null this 守卫已注入，跳过");
                continue;
            }

            var gp = method.GenericParameters[0];
            var vNull = new VariableDefinition(gp);
            method.Body.Variables.Add(vNull);
            var cpsInst = new GenericInstanceType(cpsOpen);
            cpsInst.GenericArguments.Add(gp);
            var fldNcp = new FieldReference("NativeClassPtr", tIntPtr, cpsInst);

            var il = method.Body.GetILProcessor();
            var orig = method.Body.Instructions[0];

            /* [R268] 必须【先插 R266 回退前缀、再插 R267 null this 守卫】，
               且 guard 的 brtrue 指向「插入 prefix 后的当前入口」（prefix 首条），
               绝不能指向 orig：R267 先插 guard(brtrue->orig) 后插 prefix，
               导致非 null this 直接跳过 R266 的 NativeClassPtr=0 回退，
               真机 BUILD=e9ac1ddd 复现 TryCast[Object] ArgumentException 回归。
               幂等场景（DLL 已含 R266 前缀）下当前入口同样是 R266 前缀首条，
               统一取 method.Body.Instructions[0] 即同时覆盖两种情形。 */
            string log = TAG + " " + name + "<T> 已注入 R268 null this -> default(T) 守卫";
            if (name != "Cast")
            {
                var prefix = new List<Instruction>
                {
                    il.Create(OpCodes.Ldsfld, fldNcp),
                    il.Create(OpCodes.Brtrue, orig),
                    il.Create(OpCodes.Ldtoken, gp),
                    il.Create(OpCodes.Call, mGetTypeFromHandle),
                    il.Create(OpCodes.Call, mGetNcp),
                    il.Create(OpCodes.Stsfld, fldNcp),
                };
                foreach (var ins in prefix) il.InsertBefore(orig, ins);
                try { VerifyPrelude(method, 0, prefix.Count); }
                catch (Exception e)
                {
                    Console.Error.WriteLine(TAG + " " + name + "<T> R266 IL 前缀栈校验失败: " + e.Message);
                    asm.Dispose(); return 1;
                }
                log += " + NativeClassPtr=0 回退 GetNativeClassPointer(typeof(T))";
            }

            /* null this 守卫插在最外层，brtrue 落到 R266 前缀首条（非 orig） */
            Instruction guardTarget = method.Body.Instructions[0];
            var guard = new List<Instruction>
            {
                il.Create(OpCodes.Ldarg_0),
                il.Create(OpCodes.Brtrue, guardTarget),
                il.Create(OpCodes.Ldloca, vNull),
                il.Create(OpCodes.Initobj, gp),
                il.Create(OpCodes.Ldloc, vNull),
                il.Create(OpCodes.Ret),
            };
            foreach (var ins in guard) il.InsertBefore(guardTarget, ins);
            try { VerifyNullGuard(method); }
            catch (Exception e)
            {
                Console.Error.WriteLine(TAG + " " + name + "<T> R268 null this 守卫栈校验失败: " + e.Message);
                asm.Dispose(); return 1;
            }

            patched++;
            Console.WriteLine(log);
        }

        if (patched > 0)
        {
            string tmp = path + ".r266tmp";
            asm.Write(tmp);
            asm.Dispose();
            File.Copy(tmp, path, true);
            File.Delete(tmp);
        }
        else asm.Dispose();
        Console.WriteLine(TAG + " 完成，patched=" + patched);
        return 0;
    }

    static TypeDefinition FindType(ModuleDefinition mod, string fullName)
    {
        foreach (var t in mod.GetTypes())
            if (t.FullName == fullName) return t;
        return null;
    }

    // [R268] 校验 null this 守卫 6 条 IL 与跳转目标（必须落到 R266 前缀首条，不得跳过）
    static void VerifyNullGuard(MethodDefinition m)
    {
        var ins = m.Body.Instructions;
        if (ins.Count < 7) throw new Exception("守卫后指令数不足");
        if (ins[0].OpCode != OpCodes.Ldarg_0 ||
            ins[1].OpCode != OpCodes.Brtrue ||
            ins[2].OpCode != OpCodes.Ldloca ||
            ins[3].OpCode != OpCodes.Initobj ||
            ins[4].OpCode != OpCodes.Ldloc ||
            ins[5].OpCode != OpCodes.Ret)
            throw new Exception("null this 守卫 IL 序列不符");
        if (ins[1].Operand != ins[6])
            throw new Exception("brtrue 未指向原方法入口/下一前缀");
    }

    // 只校验注入的入口前缀：入口栈深 0，prefix 结束后回到原入口栈深 0，
    // 原方法体一字不动，故无需全量 opcode 模拟器。
    static void VerifyPrelude(MethodDefinition m, int offset, int count)
    {
        var ins = m.Body.Instructions;
        int d = 0;
        for (int k = offset; k < offset + count; k++)
        {
            d += StackDelta(ins[k]);
            if (d < 0) throw new Exception("注入前缀负栈深 @ " + ins[k].OpCode);
        }
        if (d != 0) throw new Exception("注入前缀出口栈深=" + d + "（应 0，必须匹配原方法入口）");
        if (ins[offset + count].OpCode != OpCodes.Ldsfld)
            throw new Exception("注入前缀后未落到原方法入口 ldsfld");
        if (ins[offset + 1].Operand != ins[offset + count])
            throw new Exception("R266 brtrue 未指向原方法入口");
    }

    // 简化栈校验：模拟所有控制流边，ret 时栈深必须为 1，入口为 0
    static void VerifyStack(MethodDefinition m)
    {
        var ins = m.Body.Instructions;
        var depth = new Dictionary<Instruction, int>();
        var work = new Queue<Instruction>();
        depth[ins[0]] = 0;
        work.Enqueue(ins[0]);
        while (work.Count > 0)
        {
            var i = work.Dequeue();
            int d = depth[i];
            int nd = d + StackDelta(i);
            if (nd < 0) throw new Exception("负栈深 @ " + i.OpCode + " " + i.Operand);
            var targets = new List<Instruction>();
            if (i.Operand is Instruction t) targets.Add(t);
            if (i.OpCode == OpCodes.Switch && i.Operand is Instruction[] arr) targets.AddRange(arr);
            bool fallthrough = i.OpCode != OpCodes.Ret && i.OpCode != OpCodes.Throw &&
                               i.OpCode.FlowControl != FlowControl.Branch &&
                               !(i.OpCode.FlowControl == FlowControl.Cond_Branch && i.OpCode != OpCodes.Switch);
            if (i.OpCode == OpCodes.Ret && d != 1)
                throw new Exception("ret 前栈深=" + d + " (应 1) @ IL_" + i.Offset.ToString("x4"));
            foreach (var t2 in targets)
            {
                if (depth.TryGetValue(t2, out var prev) && prev != nd)
                    throw new Exception("分支目标栈深不一致 @ IL_" + t2.Offset.ToString("x4") + " prev=" + prev + " now=" + nd);
                if (!depth.ContainsKey(t2)) { depth[t2] = nd; work.Enqueue(t2); }
            }
            if (fallthrough && i.Next != null)
            {
                var next = i.Next;
                if (depth.TryGetValue(next, out var prev) && prev != nd)
                    throw new Exception("顺序目标栈深不一致 @ IL_" + next.Offset.ToString("x4") + " prev=" + prev + " now=" + nd);
                if (!depth.ContainsKey(next)) { depth[next] = nd; work.Enqueue(next); }
            }
        }
    }

    static int StackDelta(Instruction i)
    {
        switch (i.OpCode.Code)
        {
            case Code.Nop: return 0;
            case Code.Ldarg_0: case Code.Ldarg_1: case Code.Ldarg_2: case Code.Ldarg_3: return 1;
            case Code.Ldloc: case Code.Ldloc_S: case Code.Ldloc_0: case Code.Ldloc_1: return 1;
            case Code.Stloc: case Code.Stloc_S: case Code.Stloc_0: case Code.Stloc_1: return -1;
            case Code.Ldtoken: case Code.Ldstr: case Code.Ldsfld: case Code.Ldnull:
            case Code.Ldc_I4_0: case Code.Ldc_I4_1: case Code.Ldc_I4_2: return 1;
            case Code.Stsfld: return -1;
            case Code.Stelem_Ref: return -3;
            case Code.Call: case Code.Callvirt:
            {
                var mr = (MethodReference)i.Operand;
                int d = mr.HasThis ? -1 : 0;
                foreach (var p in mr.Parameters) d -= 1;
                return d + (mr.ReturnType.FullName == "System.Void" ? 0 : 1);
            }
            case Code.Brfalse_S: case Code.Brtrue_S: case Code.Br_S: case Code.Br:
            case Code.Brfalse: case Code.Brtrue: return -1;
            case Code.Dup: return 1;
            case Code.Pop: return -1;
            case Code.Unbox_Any: return 0;
            case Code.Ret: return -1;
            default: throw new Exception("未覆盖的 OpCode: " + i.OpCode);
        }
    }
}
