// R237 纯诊断插桩（0 行为改变）：钉死 ConvertDelegate<UnityAction`2> 的 getMethodInvoke=NULL 根因。
// PC 端对照结论：ConvertDelegate / Type.GetMethod(string) / GetIl2CppMethodByToken 方法体三端一字不差；
// 唯一差异在 Il2CppSystem.Type::.cctor 解析 native 方法指针：
//   PC   = GetIl2CppMethodByToken(CPS<Type>.NativeClassPtr, 100666245)
//   iOS  = il2cpp_class_get_method_from_name(CPS<Type>.NativeClassPtr, "GetMethod", 1)  [R233]
// 本工具打 4 个栈中立足点：
//   [R237-DIAG] System.Type.NativeClassPtr
//   [R237-DIAG] Type.GetMethod(string) nativePtr    <- 若 NULL，R233 按名解析对 System.Type 失效
//   [R237-DIAG] UnityAction2.NativeClassPtr + 类名  <- 若类名不是 UnityAction`2，R134/R230 给错 class
//   [R237-DIAG] ConvertDelegate.classPtr + 类名     <- 运行时实际传入 GetMethod("Invoke") 的 class
// 全部栈中立（入口栈顶 IntPtr，出口仍是同一 IntPtr），不调 Il2Cpp 对象 ToString，幂等 + 原子写回。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R237-DIAG]";
    const string MARK = "[R237-DIAG] Type.GetMethod(string) nativePtr";
    static MethodReference writeLine, concat, className;

    static void InitRefs(ModuleDefinition mod, ModuleDefinition iir)
    {
        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));
        concat = mod.ImportReference(typeof(string).GetMethod("Concat", new[] { typeof(string), typeof(string) }));
        IntPtrToString = mod.ImportReference(typeof(IntPtr).GetMethod("ToString", Type.EmptyTypes));
        var il2cpp = iir.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.IL2CPP");
        var getName = il2cpp?.Methods.FirstOrDefault(m => m.Name == "il2cpp_class_get_name_" &&
            m.Parameters.Count == 1 && m.ReturnType.MetadataType == MetadataType.String);
        if (getName != null) className = mod.ImportReference(getName);
    }

    // 栈中立块：入口栈顶为 IntPtr，出口栈顶仍为同一 IntPtr。
    // withName=true 时额外用 il2cpp_class_get_name_ 打印类真实名字（只在指针非0时调用）。
    static void Inject(ILProcessor il, Instruction anchor, string label, bool withName, bool after)
    {
        var ins = il.Body.Instructions;
        if (ins.Any(i => i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.Contains(TAG + " " + label)))
        { Console.WriteLine($"[R237] 已插过 {label}（幂等跳过）"); return; }

        var nopEnd = il.Create(OpCodes.Nop);
        var dup0 = il.Create(OpCodes.Dup);
        var brNonNull = il.Create(OpCodes.Brtrue, nopEnd);
        var ldNull = il.Create(OpCodes.Ldstr, TAG + " " + label + "=NULL");
        var wlNull = il.Create(OpCodes.Call, writeLine);
        var brEnd = il.Create(OpCodes.Br, nopEnd);
        var seq = new System.Collections.Generic.List<Instruction> { dup0, brNonNull, ldNull, wlNull, brEnd };

        if (withName && className != null)
        {
            var dup1 = il.Create(OpCodes.Dup);
            var prefix = il.Create(OpCodes.Ldstr, TAG + " " + label + " class=");
            var getNm = il.Create(OpCodes.Call, className);
            var cat = il.Create(OpCodes.Call, concat);
            var wlOk = il.Create(OpCodes.Call, writeLine);
            brNonNull.Operand = dup1;
            seq.Add(dup1); seq.Add(prefix); seq.Add(getNm); seq.Add(cat); seq.Add(wlOk);
        }
        else
        {
            var dup1 = il.Create(OpCodes.Dup);
            var prefix = il.Create(OpCodes.Ldstr, TAG + " " + label + "=");
            var ptrStr = il.Create(OpCodes.Call, IntPtrToString);
            var cat = il.Create(OpCodes.Call, concat);
            var wlOk = il.Create(OpCodes.Call, writeLine);
            brNonNull.Operand = dup1;
            seq.Add(dup1); seq.Add(prefix); seq.Add(ptrStr); seq.Add(cat); seq.Add(wlOk);
        }
        seq.Add(nopEnd);

        foreach (var x in seq)
        {
            if (after) { il.InsertAfter(anchor, x); anchor = x; }
            else il.InsertBefore(anchor, x);
        }
        Console.WriteLine($"[R237] + {label} ({seq.Count} 条, 栈中立)");
    }

    static ModuleDefinition mod;
    static MethodReference IntPtrToString;

    static void Save(ModuleDefinition m, string path)
    {
        string tmp = path + ".r237tmp";
        m.Write(tmp);
        m.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
    }

    static int Main(string[] args)
    {
        if (args.Length < 3)
        { Console.Error.WriteLine("用法: patch_diag_r237 <Il2CppInterop.Runtime.dll> <Il2Cppmscorlib.dll> <UnityEngine.CoreModule.dll>"); return 2; }
        var iir = ModuleDefinition.ReadModule(args[0], new ReaderParameters { InMemory = true });
        mod = iir;
        IntPtrToString = mod.ImportReference(typeof(IntPtr).GetMethod("ToString", Type.EmptyTypes));
        InitRefs(mod, iir);

        // 1) IIR: ConvertDelegate stloc.2 (classPtr)
        var ds = iir.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        var cd = ds?.Methods.FirstOrDefault(m => m.Name == "ConvertDelegate" && m.HasBody);
        if (cd == null) { Console.Error.WriteLine("[R237] x 找不到 ConvertDelegate"); return 3; }
        var st2 = cd.Body.Instructions.FirstOrDefault(i => i.OpCode == OpCodes.Stloc_2);
        if (st2 == null) { Console.Error.WriteLine("[R237] x 找不到 ConvertDelegate stloc.2"); return 3; }
        Inject(cd.Body.GetILProcessor(), st2, "ConvertDelegate.classPtr", true, true);
        Save(iir, args[0]);

        // 2) Il2Cppmscorlib: Il2CppSystem.Type::.cctor 两个 stsfld
        mod = ModuleDefinition.ReadModule(args[1], new ReaderParameters { InMemory = true });
        InitRefs(mod, iir);
        var ty = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppSystem.Type");
        var cctor = ty?.Methods.FirstOrDefault(m => m.Name == ".cctor" && m.HasBody);
        if (cctor == null) { Console.Error.WriteLine("[R237] x 找不到 Il2CppSystem.Type..cctor"); return 3; }
        var il = cctor.Body.GetILProcessor();
        var ins = cctor.Body.Instructions;
        var stNcp = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld && i.Operand is FieldReference fr1 &&
            fr1.Name == "NativeClassPtr" && fr1.DeclaringType != null &&
            fr1.DeclaringType.FullName.Contains("Il2CppClassPointerStore`1<Il2CppSystem.Type>"));
        if (stNcp != null) Inject(il, stNcp, "System.Type.NativeClassPtr", false, true);
        else Console.Error.WriteLine("[R237] !! 找不到 CPS<Il2CppSystem.Type> stsfld");
        // 重取（插入后 anchor 位置仍有效，按字段找）
        var stGm = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld && i.Operand is FieldReference fr2 &&
            fr2.Name == "NativeMethodInfoPtr_GetMethod_Public_Virtual_Final_New_MethodInfo_String_0");
        if (stGm != null) Inject(il, stGm, "Type.GetMethod(string) nativePtr", false, true);
        else Console.Error.WriteLine("[R237] !! 找不到 Type.GetMethod nativePtr stsfld");
        Save(mod, args[1]);

        // 3) UnityEngine.CoreModule: UnityAction`2::.cctor stsfld NativeClassPtr
        mod = ModuleDefinition.ReadModule(args[2], new ReaderParameters { InMemory = true });
        InitRefs(mod, iir);
        var ua = mod.GetTypes().FirstOrDefault(t => t.FullName == "UnityEngine.Events.UnityAction`2");
        var uacct = ua?.Methods.FirstOrDefault(m => m.Name == ".cctor" && m.HasBody);
        if (uacct == null) { Console.Error.WriteLine("[R237] x 找不到 UnityAction`2..cctor"); return 3; }
        var uast = uacct.Body.Instructions.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld &&
            i.Operand is FieldReference fr3 && fr3.Name == "NativeClassPtr");
        if (uast == null) { Console.Error.WriteLine("[R237] x 找不到 UnityAction`2 stsfld NativeClassPtr"); return 3; }
        Inject(uacct.Body.GetILProcessor(), uast, "UnityAction2.NativeClassPtr", true, true);
        Save(mod, args[2]);

        Console.WriteLine("[R237] √ 4 处诊断插桩完成（0 行为改变、幂等、原子写回）");
        return 0;
    }
}
