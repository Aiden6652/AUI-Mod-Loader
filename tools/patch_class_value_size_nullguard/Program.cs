// [R219] il2cpp_class_value_size(IntPtr klass=null) 源头 null 守卫（detour 阶段野 class SIGSEGV 治本）。
//
// 真机 R218(BUILD=de3f247/d660e1f)：自写 11 条全 VERIFY OK、全程 0 brk（写页完全正常），
// 但 PatchAll 仍崩在 seq=83 ok=81（正常应>=150）：
//   Harmony.PatchAll -> UpdateWrapper -> Il2CppDetourMethodPatcher:DetourTo
//     -> GenerateNativeToManagedTrampoline -> IL2CPP:il2cpp_class_value_size(klass=0)
//   native: SIGSEGV fault 页 0x0，x0=0（klass 为 null）。
// 与 R211 get_TypeHandle / R215 Class_FromIl2CppType null guard 同一条坏链下一环：
//   放行 Il2CppSystem.Type cctor 污染元数据（r130 铁证），到 detour 阶段拿到的 class 为 null，
//   裸 P/Invoke 把 null 传进 libil2cpp -> 解引用 klass+0x288 -> SIGSEGV。
//
// 反编译实证 Il2CppInterop.Runtime.dll 的签名：
//   int il2cpp_class_value_size(IntPtr klass, ref uint align)  —— P/Invoke, EntryPoint=il2cpp_class_value_size, module=GameAssembly
//   同模块 3 处调用：Il2CppReferenceArray`1..cctor / ClassInjector.RegisterTypeInIl2Cpp / TrampolineHelpers.NativeType
//
// 修法（真修复·参数有效性守卫·非绕过，与 R122/R123 同款）：
//   把 IL2CPP.il2cpp_class_value_size 的 P/Invoke 改名 _Raw 并保留 native EntryPoint；
//   新建同名托管 wrapper：klass==IntPtr.Zero 时把 align(ref uint) 置 0 并返回 0（no-op），
//   否则原样调 _Raw(klass, ref align) 透传。
//   语义正确：klass==0 表示 IL2CPP 侧没有合法类型可取 value_size，返回 0 让上层 trampoline
//   生成走其自带空分支（不产生有效 native 代码，但不再解引用 null 崩 process）。
//   正常路径 klass!=0 时一字不动透传，任何 AU 版本/设备/iOS 版本行为一致。
//   3 处同模块调用点重定向到 wrapper；跨程序集按名字自动绑 wrapper，设备 DLL 零改动。
// 幂等：已有 _Raw + 同名 wrapper 且无残留同名 P/Invoke 则跳过；状态不全拒绝修改；原子写回。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class PatchClassValueSizeNullGuard
{
    const string TYPE = "Il2CppInterop.Runtime.IL2CPP";
    const string METHOD = "il2cpp_class_value_size";
    const string RAW = METHOD + "_Raw";
    static int patched = 0, skipped = 0;

    static AssemblyDefinition Load(string path) => AssemblyDefinition.ReadAssembly(path,
        new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                               AssemblyResolver = new DefaultAssemblyResolver() });

    // 把 module 内所有 operand 指向 m 的 call/callvirt 重定向到 wrapper（跳过 wrapper 自身）
    static void RedirectCalls(ModuleDefinition module, MethodDefinition m, MethodDefinition wrapper)
    {
        int n = 0;
        foreach (var t in module.GetTypes())
            foreach (var mm in t.Methods)
            {
                if (mm.Body == null || mm == wrapper) continue;
                foreach (var ins in mm.Body.Instructions)
                {
                    if ((ins.OpCode == OpCodes.Call || ins.OpCode == OpCodes.Callvirt)
                        && ins.Operand == m) { ins.Operand = wrapper; n++; }
                }
            }
        if (n > 0) Console.WriteLine("[r219]   同模块调用点重定向 " + n + " 处 -> wrapper");
    }

    static void PatchOne(ModuleDefinition mod, TypeDefinition type, MethodDefinition m)
    {
        // 期望签名: int il2cpp_class_value_size(IntPtr klass, ref uint align)
        if (m.ReturnType.MetadataType != MetadataType.Int32) {
            Console.WriteLine("[r219] !! 返回类型非 Int32，跳过: " + m.FullName);
            skipped++; return;
        }
        if (m.Parameters.Count != 2) {
            Console.WriteLine("[r219] !! 参数数量非 2，跳过: " + m.FullName);
            skipped++; return;
        }
        if (m.Parameters[0].ParameterType.MetadataType != MetadataType.IntPtr) {
            Console.WriteLine("[r219] !! 第一参数非 IntPtr，跳过: " + m.FullName);
            skipped++; return;
        }
        if (!m.Parameters[1].ParameterType.IsByReference) {
            Console.WriteLine("[r219] !! 第二参数非 byref，跳过: " + m.FullName);
            skipped++; return;
        }
        if (!m.IsPInvokeImpl) {
            Console.WriteLine("[r219] !! 非 P/Invoke，跳过: " + m.FullName);
            skipped++; return;
        }

        // 1) 原 P/Invoke 改名 _Raw，保留 native 导出名（关键：否则 dlsym 找不到）
        string nativeEntry = m.PInvokeInfo != null && !string.IsNullOrEmpty(m.PInvokeInfo.EntryPoint)
            ? m.PInvokeInfo.EntryPoint : METHOD;
        m.Name = RAW;
        if (m.PInvokeInfo != null) m.PInvokeInfo.EntryPoint = nativeEntry;

        // 2) 新建同名 wrapper：if (klass==0) { align=0; return 0; } else return _Raw(klass, ref align);
        var w = new MethodDefinition(METHOD,
            MethodAttributes.Public | MethodAttributes.Static | MethodAttributes.HideBySig,
            mod.TypeSystem.Int32);
        foreach (var p in m.Parameters)
            w.Parameters.Add(new ParameterDefinition(p.ParameterType));

        var body = new MethodBody(w) { InitLocals = false };
        w.Body = body;
        var il = body.GetILProcessor();

        var retNull = il.Create(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Brfalse_S, retNull);   // klass == 0 -> no-op
        il.Emit(OpCodes.Ldarg_0);              // 重新压 klass（brfalse 已弹栈）
        il.Emit(OpCodes.Ldarg_1);              // ref uint align
        il.Emit(OpCodes.Call, m);              // 调 _Raw
        il.Emit(OpCodes.Ret);
        il.Append(retNull);
        // klass==0: 先把 align(ref uint) 置 0，再 return 0（栈中立：ldarg.1 压地址，ldc.i4.0 压值，stind.i4 弹两个）
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Stind_I4);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Ret);

        type.Methods.Add(w);

        // 3) 同模块内调用点重定向
        RedirectCalls(mod, m, w);

        patched++;
        Console.WriteLine("[r219] il2cpp_class_value_size(klass,ref align) -> null-klass 守卫 wrapper（native EntryPoint=" + nativeEntry + "）");
    }

    static int Main(string[] argv)
    {
        if (argv.Length < 1) { Console.Error.WriteLine("usage: patch_class_value_size_nullguard <Il2CppInterop.Runtime.dll>"); return 2; }
        string path = argv[0];
        if (!File.Exists(path)) { Console.Error.WriteLine("[r219] 文件不存在: " + path); return 2; }
        try
        {
            var asm = Load(path);
            var mod = asm.MainModule;
            var t = mod.GetTypes().FirstOrDefault(x => x.FullName == TYPE);
            if (t == null) throw new Exception("找不到 " + TYPE);

            var raw = t.Methods.FirstOrDefault(x => x.Name == RAW);
            var wrapper = t.Methods.FirstOrDefault(x => x.Name == METHOD && !x.IsPInvokeImpl && x.HasBody);
            var orig = t.Methods.FirstOrDefault(x => x.Name == METHOD && x.IsPInvokeImpl && x.IsStatic
                && x.ReturnType.MetadataType == MetadataType.Int32
                && x.Parameters.Count == 2
                && x.Parameters[0].ParameterType.MetadataType == MetadataType.IntPtr);
            // 幂等：wrapper + _Raw 都在、且无残留同名 P/Invoke = 已注入
            if (raw != null && wrapper != null && orig == null) {
                Console.WriteLine("[r219] 已注入（存在 " + RAW + " 与同名 wrapper），跳过");
                asm.Dispose();
                return 0;
            }
            if (orig == null) throw new Exception("找不到 " + METHOD + "(IntPtr,ref uint)->Int32 P/Invoke，且未注入");
            if (raw != null || wrapper != null) {
                Console.WriteLine("[r219] !! 部分注入状态（raw=" + (raw!=null) + " wrapper=" + (wrapper!=null) + "），拒绝修改");
                asm.Dispose(); return 1;
            }

            PatchOne(mod, t, orig);

            string tmp = path + ".r219tmp";
            asm.Write(tmp);
            asm.Dispose();
            File.Copy(tmp, path, true);
            File.Delete(tmp);
            Console.WriteLine("[r219] 完成，改写 " + patched + " 个方法，跳过 " + skipped + " 个");
            return 0;
        }
        catch (Exception e) { Console.Error.WriteLine("[r219] !! 补丁失败: " + e); return 1; }
    }
}
