// ============================================================================
// R230: 修 R228 真机 ConvertMethodInfo NRE —— 递归注册 Il2CppSystem.Object 死链
//
// 真机 R228(BUILD=c1e4661)：R228 的 ourImagesMap Public 化生效，PatchAll 跑满
// seq=339 ok=330 down=0；但 ConvertDelegate<UnityAction`2> ->
// RegisterTypeInIl2Cpp<Il2CppToMonoDelegateReference> 仍 NRE at ConvertMethodInfo：
//   at ClassInjector.ConvertMethodInfo(MethodInfo, INativeClassStruct)
//   at ClassInjector.RegisterTypeInIl2Cpp(Type, RegisterTypeOptions)   ← 递归内层
//   at ClassInjector.RegisterTypeInIl2Cpp(Type, RegisterTypeOptions)   ← 外层
//   at ClassInjector.RegisterTypeInIl2Cpp[Il2CppToMonoDelegateReference]()
//   at DelegateSupport.ConvertDelegate[UnityAction`2](Delegate)
// 根因（真机日志闭环）：Il2CppToMonoDelegateReference 的基类是 Il2CppSystem.Object
//   （代理类）。R227 只对 managed System.Object 直取；代理类 CPS<Il2CppSystem.Object>
//   因 R197 SKIP 其 cctor 恒 0 -> RegisterTypeInIl2Cpp 主体 Wrap(GetNativeClassPointer(
//   baseType))==null -> 递归 RegisterTypeInIl2Cpp(Il2CppSystem.Object)（真机两帧
//   RegisterTypeInIl2Cpp 重叠 + 日志无 Registered mono type Il2CppSystem.Object 铁证）
//   -> 其代理方法 ToString/Equals 在 ConvertMethodInfo 里 NRE。
// 修法：GetNativeClassPointer 特判扩展 —— type.FullName == "Il2CppSystem.Object" /
//   "UnityEngine.Object"（R197 SKIP 的两个代理类）同样注入静态辅助
//   GetInjectedBaseClassPtr(ns, name) 遍历 ourImagesMap 直取 il2cpp 原生 class。
//   代理类拿到真指针后 Wrap 非 null，递归注册整条链消失。不碰 R197、不注册假类、
//   非 3 个目标类型一字不动（PC 零变化）。0 降级，红线内。
// ============================================================================
//
// R228: 修 R227 真机 FieldAccessException（ourImagesMap 私有不可访问）
//
// 真机 R227(BUILD=cce3076)：NebulaManualExecute 在 NebulaVersionCompat.Install()
// -> HarmonySupport.TryResolve -> Il2CppType.From -> GetNativeClassPointer 抛
//   System.FieldAccessException: Field `Il2CppInterop.Runtime.IL2CPP:ourImagesMap'
//   is inaccessible from method
//   `Il2CppInterop.Runtime.Il2CppClassPointerStore:GetNativeClassPointer(System.Type)'
// PatchAll 全灭 seq=0 ok=0，游戏进原版。
// 根因：Cecil 注入 IL 不做可见性检查，但 Mono JIT 编译 GetNativeClassPointer 时
//   严格执行字段可见性校验；ourImagesMap 元数据为 Private|Static|InitOnly，
//   从另一个类 ldsfld 必抛 FieldAccessException（il2cpp_class_from_name 本身 Public）。
// 修法：仅把 IL2CPP.ourImagesMap 的字段访问位改成 Public，保留 Static|InitOnly，
//   不动字段类型/值/初始化/其他任何成员；与 R227 注入幂等共存（先自愈可见性，
//   再判是否已注入），R227 已打过的包重跑本工具即可自愈。0 降级，红线内。
// ============================================================================
//
// R227: 修 "Class System.Object does not inherit from a class registered in il2cpp"
//
// 真机 R226(BUILD=4162c43)：R226 修好 R219 坏 IL 后，PatchAll 首次跑满
// seq=339 ok=330 down=0、[R134-CLOSED] closedClass=NONZERO、0 取指 SIGBUS，
// 但 NebulaPlugin.LoadInternal 最后一步 sceneLoaded += 崩于：
//   UnityAction`2.op_Implicit(Action`2)
//     -> DelegateSupport.ConvertDelegate<UnityAction`2>
//     -> ClassInjector.RegisterTypeInIl2Cpp<Il2CppToMonoDelegateReference>
//     -> System.ArgumentException: Class System.Object does not inherit from a
//        class registered in il2cpp
//
// 反编译硬证据（Il2CppInterop.Runtime.dll）：
//   RegisterTypeInIl2Cpp(Type, options) 沿 BaseType 递归到顶，要求
//   Il2CppClassPointerStore::GetNativeClassPointer(System.Object) != IntPtr.Zero；
//   R197 在 object.c class_init_full 层 SKIP 了 Il2CppSystem.Object / UnityEngine.Object
//   cctor（放行会拉出 R195 的 15/94/168 次活锁坏链），导致 CPS<System.Object>.NativeClassPtr
//   恒为 0，递归到顶必抛该 ArgumentException。
//
// 修法（0 降级·只改 interop dll·不动 R197/不动 cctor 策略/不动模组 dll/IPA）：
//   在 Il2CppClassPointerStore::GetNativeClassPointer(Type) 入口加
//   type == typeof(System.Object) 特判：直接遍历 IL2CPP.ourImagesMap 所有 image，
//   调 il2cpp_class_from_name(img, "System", "Object") 取第一个非 0 的原生
//   Il2CppClass* 返回。不依赖任何 cctor / NativeClassPtr 静态字段，跨 AU 版本/设备
//   通用；非 System.Object 路径一字不动（PC 零变化）。
// ============================================================================

using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    static int Main(string[] args)
    {
        if (args.Length != 1)
        {
            Console.Error.WriteLine("usage: patch_object_classptr <Il2CppInterop.Runtime.dll>");
            return 2;
        }
        string path = args[0];
        if (!File.Exists(path)) { Console.Error.WriteLine("file not found: " + path); return 2; }

        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var asm = AssemblyDefinition.ReadAssembly(path, new ReaderParameters { AssemblyResolver = resolver, ReadingMode = ReadingMode.Immediate, InMemory = true });
        var mod = asm.MainModule;

        TypeDefinition store = null, il2cpp = null;
        foreach (var t in mod.GetTypes())
        {
            if (t.FullName == "Il2CppInterop.Runtime.Il2CppClassPointerStore") store = t;
            else if (t.FullName == "Il2CppInterop.Runtime.IL2CPP") il2cpp = t;
        }
        if (store == null || il2cpp == null)
        {
            Console.Error.WriteLine("[r227] 找不到 Il2CppClassPointerStore 或 IL2CPP 类型");
            asm.Dispose(); return 1;
        }
        MethodDefinition m = null;
        foreach (var mm in store.Methods)
            if (mm.Name == "GetNativeClassPointer" && mm.Parameters.Count == 1 &&
                mm.Parameters[0].ParameterType.FullName == "System.Type" &&
                mm.ReturnType.FullName == "System.IntPtr") { m = mm; break; }
        if (m == null || !m.HasBody)
        {
            Console.Error.WriteLine("[r227] 找不到 GetNativeClassPointer(Type)->IntPtr");
            asm.Dispose(); return 1;
        }

        // [R228] 先自愈字段可见性：ourImagesMap 原为 Private|Static|InitOnly，
        // Cecil 注入的 ldsfld 从 GetNativeClassPointer 访问会在 Mono JIT 编译期
        // 抛 FieldAccessException。IsPublic 只改 FieldAccessMask，保留 Static|InitOnly。
        var imagesMap = null as FieldDefinition;
        foreach (var f in il2cpp.Fields)
            if (f.Name == "ourImagesMap") { imagesMap = f; break; }
        if (imagesMap == null)
        {
            Console.Error.WriteLine("[r227] 找不到 IL2CPP.ourImagesMap");
            asm.Dispose(); return 1;
        }
        bool visFixed = !imagesMap.IsPublic;
        imagesMap.IsPublic = true;
        if (!imagesMap.IsPublic || !imagesMap.IsStatic)
        {
            Console.Error.WriteLine("[r228] ourImagesMap 可见性自愈失败");
            asm.Dispose(); return 1;
        }

        // 幂等：GetNativeClassPointer 已引用 R230 helper（或旧 R227 ldstr "Object"）
        bool injected = false;
        foreach (var mm in store.Methods)
            if (mm.Name == "GetInjectedBaseClassPtr") { injected = true; break; }
        if (!injected)
            foreach (var i in m.Body.Instructions)
                if (i.OpCode == OpCodes.Ldstr && (string)i.Operand == "Object") { injected = true; break; }
        if (injected)
        {
            Console.WriteLine(visFixed
                ? "[r230] 已注入 R230 直取分支，但 ourImagesMap 原为 Private -> 已改 Public 自愈"
                : "[r230] 已注入（GetNativeClassPointer 含 3 类直取 + helper），跳过");
            if (visFixed)
            {
                string tmpId = path + ".r228tmp";
                asm.Write(tmpId);
                asm.Dispose();
                File.Copy(tmpId, path, true);
                File.Delete(tmpId);
            }
            else asm.Dispose();
            return 0;
        }
        MethodDefinition fromName = null;
        foreach (var mm in il2cpp.Methods)
            if (mm.Name == "il2cpp_class_from_name" && mm.IsStatic && mm.Parameters.Count == 3) { fromName = mm; break; }
        if (fromName == null)
        {
            Console.Error.WriteLine("[r227] 找不到 IL2CPP.il2cpp_class_from_name");
            asm.Dispose(); return 1;
        }

        // 解析所有 BCL 引用
        var tObject = mod.ImportReference(typeof(object));
        var tType = mod.ImportReference(typeof(Type));
        var tIntPtr = mod.ImportReference(typeof(IntPtr));
        var tIEnum = mod.ImportReference(typeof(IEnumerable));
        var tIEnumr = mod.ImportReference(typeof(IEnumerator));

        var mGetTypeFromHandle = mod.ImportReference(typeof(Type).GetMethod("GetTypeFromHandle",
            new[] { typeof(System.RuntimeTypeHandle) }));
        var mTypeEq = mod.ImportReference(typeof(Type).GetMethod("op_Equality",
            new[] { typeof(Type), typeof(Type) }));
        var mGetValues = mod.ImportReference(typeof(Dictionary<string, IntPtr>).GetMethod("get_Values"));
        var mGetEnumerator = mod.ImportReference(typeof(IEnumerable).GetMethod("GetEnumerator"));
        var mMoveNext = mod.ImportReference(typeof(IEnumerator).GetMethod("MoveNext"));
        var mGetCurrent = mod.ImportReference(typeof(IEnumerator).GetMethod("get_Current"));
        var mIntPtrZero = mod.ImportReference(typeof(IntPtr).GetField("Zero"));
        var mIntPtrNe = mod.ImportReference(typeof(IntPtr).GetMethod("op_Inequality",
            new[] { typeof(IntPtr), typeof(IntPtr) }));
        var mFromName = mod.ImportReference(fromName);

        var il = m.Body.GetILProcessor();
        var orig = m.Body.Instructions[0];

        // [R230] 注入静态辅助方法：GetInjectedBaseClassPtr(ns, name) —— 遍历 ourImagesMap
        // 直取指定 il2cpp 类的原生指针。R227 只特判了 managed System.Object；但
        // Il2CppToMonoDelegateReference 的基类是 Il2CppSystem.Object（代理类，其 cctor 被
        // R197 SKIP -> CPS 恒 0），Wrap(GetNativeClassPointer(baseType))==null 触发
        // RegisterTypeInIl2Cpp 递归注册整个 Il2CppSystem.Object，其代理方法在
        // ConvertMethodInfo 里 NRE（真机 R228 堆栈两帧 RegisterTypeInIl2Cpp 重叠铁证）。
        // 对 Il2CppSystem.Object / UnityEngine.Object 代理类同样直取后，Wrap 非 null，
        // 递归注册整条链消失。不碰 R197、不注册假类、正常类型零变化。
        var tString = mod.ImportReference(typeof(string));
        var mTypeFullName = mod.ImportReference(typeof(Type).GetProperty("FullName").GetGetMethod());
        var mStringEq = mod.ImportReference(typeof(string).GetMethod("op_Equality",
            new[] { typeof(string), typeof(string) }));

        var helper = new MethodDefinition("GetInjectedBaseClassPtr",
            MethodAttributes.Public | MethodAttributes.Static | MethodAttributes.HideBySig, tIntPtr);
        helper.Parameters.Add(new ParameterDefinition("ns", ParameterAttributes.None, tString));
        helper.Parameters.Add(new ParameterDefinition("name", ParameterAttributes.None, tString));
        helper.Body = new MethodBody(helper) { InitLocals = true };
        var hIt = new VariableDefinition(tIEnumr);
        helper.Body.Variables.Add(hIt);
        var hil = helper.Body.GetILProcessor();

        var hLoop = hil.Create(OpCodes.Ldloc, hIt);
        var hFail = hil.Create(OpCodes.Ldsfld, mIntPtrZero);
        var hRet = hil.Create(OpCodes.Ret);
        var hBrFound = hil.Create(OpCodes.Brtrue, hRet);
        var hBrLoop = hil.Create(OpCodes.Br, hLoop);
        var hBrFail = hil.Create(OpCodes.Brfalse, hFail);
        foreach (var ins in new[]
        {
            hil.Create(OpCodes.Ldsfld, imagesMap),
            hil.Create(OpCodes.Callvirt, mGetValues),
            hil.Create(OpCodes.Callvirt, mGetEnumerator),
            hil.Create(OpCodes.Stloc, hIt),
            hLoop,
            hil.Create(OpCodes.Callvirt, mMoveNext),
            hBrFail,
            hil.Create(OpCodes.Ldloc, hIt),
            hil.Create(OpCodes.Callvirt, mGetCurrent),
            hil.Create(OpCodes.Unbox_Any, tIntPtr),
            hil.Create(OpCodes.Ldarg_0),
            hil.Create(OpCodes.Ldarg_1),
            hil.Create(OpCodes.Call, mFromName),
            hil.Create(OpCodes.Dup),
            hil.Create(OpCodes.Ldsfld, mIntPtrZero),
            hil.Create(OpCodes.Call, mIntPtrNe),
            hBrFound,
            hil.Create(OpCodes.Pop),
            hBrLoop,
            hFail,
            hRet,
        }) hil.Append(ins);

        // helper 栈自检
        try { VerifyStack(helper); }
        catch (Exception e)
        {
            Console.Error.WriteLine("[r230] helper IL 栈校验失败: " + e.Message);
            return 1;
        }
        store.Methods.Add(helper);
        var mHelper = mod.ImportReference(helper);

        // 入口特判：managed System.Object / 代理 Il2CppSystem.Object / UnityEngine.Object
        // 命中 → call helper 直取；未命中 → fallthrough 原逻辑一字不动
        var directSO = new List<Instruction>
        {
            il.Create(OpCodes.Ldstr, "System"),
            il.Create(OpCodes.Ldstr, "Object"),
            il.Create(OpCodes.Call, mHelper),
            il.Create(OpCodes.Ret),
        };
        var directUO = new List<Instruction>
        {
            il.Create(OpCodes.Ldstr, "UnityEngine"),
            il.Create(OpCodes.Ldstr, "Object"),
            il.Create(OpCodes.Call, mHelper),
            il.Create(OpCodes.Ret),
        };
        var brDirectSO1 = il.Create(OpCodes.Brtrue, directSO[0]);
        var brDirectSO2 = il.Create(OpCodes.Brtrue, directSO[0]);
        var brDirectUO = il.Create(OpCodes.Brtrue, directUO[0]);

        var prefix = new List<Instruction>
        {
            // 特判1: type == typeof(System.Object)（managed）
            il.Create(OpCodes.Ldarg_0),
            il.Create(OpCodes.Ldtoken, tObject),
            il.Create(OpCodes.Call, mGetTypeFromHandle),
            il.Create(OpCodes.Call, mTypeEq),
            brDirectSO1,
            // 特判2: type.FullName == "Il2CppSystem.Object"（代理）
            il.Create(OpCodes.Ldarg_0),
            il.Create(OpCodes.Callvirt, mTypeFullName),
            il.Create(OpCodes.Ldstr, "Il2CppSystem.Object"),
            il.Create(OpCodes.Call, mStringEq),
            brDirectSO2,
            // 特判3: type.FullName == "UnityEngine.Object"（代理）
            il.Create(OpCodes.Ldarg_0),
            il.Create(OpCodes.Callvirt, mTypeFullName),
            il.Create(OpCodes.Ldstr, "UnityEngine.Object"),
            il.Create(OpCodes.Call, mStringEq),
            brDirectUO,
        };

        foreach (var ins in prefix) il.InsertBefore(orig, ins);
        foreach (var ins in directSO) il.InsertBefore(orig, ins);
        foreach (var ins in directUO) il.InsertBefore(orig, ins);

        // 栈深度自检：模拟该方法的控制流栈深（线性 + 分支目标）
        try { VerifyStack(m); }
        catch (Exception e)
        {
            Console.Error.WriteLine("[r227] IL 栈校验失败: " + e.Message);
            return 1;
        }

        string tmp = path + ".r227tmp";
        asm.Write(tmp);
        asm.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
        Console.WriteLine(visFixed
            ? "[r230] 已注入 3 类直取（System.Object/Il2CppSystem.Object/UnityEngine.Object）+ ourImagesMap Private->Public"
            : "[r230] 已注入 GetNativeClassPointer 3 类直取 + helper GetInjectedBaseClassPtr");
        return 0;
    }

    // 简化栈校验：逐条模拟，所有分支目标栈深必须一致，ret 时栈深必须为 1，入口为 0。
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
                               !(i.OpCode.FlowControl == FlowControl.Branch) &&
                               !(i.OpCode.FlowControl == FlowControl.Cond_Branch && targets.Count > 0 && i.OpCode != OpCodes.Switch);
            if (i.OpCode == OpCodes.Ret && d != 1)
                throw new Exception("ret 前栈深=" + d + " (应 1) @ " + i.Offset.ToString("x4"));
            foreach (var t2 in targets)
            {
                if (depth.TryGetValue(t2, out var prev) && prev != nd)
                    throw new Exception("分支目标栈深不一致 @ IL_" + t2.Offset.ToString("x4") + " prev=" + prev + " now=" + nd);
                if (!depth.ContainsKey(t2)) { depth[t2] = nd; work.Enqueue(t2); }
            }
            if (fallthrough)
            {
                var next = i.Next;
                if (next != null)
                {
                    if (depth.TryGetValue(next, out var prev) && prev != nd)
                        throw new Exception("顺序目标栈深不一致 @ IL_" + next.Offset.ToString("x4") + " prev=" + prev + " now=" + nd);
                    if (!depth.ContainsKey(next)) { depth[next] = nd; work.Enqueue(next); }
                }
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
            case Code.Newarr: return 0;   // pop count, push array
            case Code.Stelem_Ref: return -3;
            case Code.Call: case Code.Callvirt:
            {
                var mr = (MethodReference)i.Operand;
                int d = mr.HasThis ? -1 : 0;
                foreach (var p in mr.Parameters) d -= 1; // 简化：所有参数按 1 槽计（本方法无 long/double）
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
