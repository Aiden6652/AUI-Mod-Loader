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
        tIntPtrMod = mod.ImportReference(typeof(IntPtr));
        concatObj = mod.ImportReference(typeof(string).GetMethod("Concat", new[] { typeof(object), typeof(object) }));
        var il2cpp = iir.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.IL2CPP");
        var getName = il2cpp?.Methods.FirstOrDefault(m => m.Name == "il2cpp_class_get_name_" &&
            m.Parameters.Count == 1 && m.ReturnType.MetadataType == MetadataType.String);
        if (getName != null) className = mod.ImportReference(getName);
    }

    // [R240] 空栈版打点块（修复 R239 真机 TypeInitializationException）：
    // 原版在 stloc/stsfld 之后插 dup 开头的块 —— stloc/stsfld 已把栈弹空，dup 弹空栈，
    // mono JIT 判 InvalidProgramException: IL_0019: dup（Type::.cctor 第一次真执行即崩，
    // PatchAll seq=0 全灭）。新块：入口栈 0，重新取值（ldloc/ldsfld）后打印，出口栈 0：
    //   ldV→1, dup→2, brtrue L1→1 | ldstr NULL→2, wl→1, br L2(0)
    //   L1: dup→2, ldstr prefix→3, (getName|ptrStr)→3, concat→2, wl→1, pop→0
    //   L2: nop (0) ✓
    static void Inject(ILProcessor il, Instruction anchor, string label, bool withName,
        Func<ILProcessor, Instruction> mkLoad)
    {
        var ins = il.Body.Instructions;
        if (ins.Any(i => i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.Contains(TAG + " " + label)))
        { Console.WriteLine($"[R237] 已插过 {label}（幂等跳过）"); return; }

        var ldV = mkLoad(il);
        var nopEnd = il.Create(OpCodes.Nop);
        var dup0 = il.Create(OpCodes.Dup);
        var brNonNull = il.Create(OpCodes.Brtrue, nopEnd);
        var ldNull = il.Create(OpCodes.Ldstr, TAG + " " + label + "=NULL");
        var wlNull = il.Create(OpCodes.Call, writeLine);
        var popNull = il.Create(OpCodes.Pop);   // 弹掉 ldV 残值，NULL 分支出口栈 0
        var brEnd = il.Create(OpCodes.Br, nopEnd);
        bool useName = withName && className != null;
        Instruction[] seq;
        if (useName)
        {
            // 类名版：栈顶 IntPtr 直接作参数（call 静态方法，值类型参数压栈合法）
            var dup1 = il.Create(OpCodes.Dup);
            var prefix = il.Create(OpCodes.Ldstr, TAG + " " + label + " class=");
            var conv = il.Create(OpCodes.Call, className);
            var cat = il.Create(OpCodes.Call, concat);
            var wlOk = il.Create(OpCodes.Call, writeLine);
            var pop0 = il.Create(OpCodes.Pop);
            brNonNull.Operand = dup1;
            seq = new[] { ldV, dup0, brNonNull, ldNull, wlNull, popNull, brEnd,
                          dup1, prefix, conv, cat, wlOk, pop0, nopEnd };
        }
        else
        {
            // 指针版：IntPtr 是值类型，栈上值不能直接 call 实例 ToString()（ECMA 要求
            // this 为 managed pointer；mono 宽松、CoreCLR 严格——R240 分解实验定位）。
            // 改用局部变量 + box + string.Concat(object, object)。
            var body = il.Body;
            var vPtr = new VariableDefinition(tIntPtrMod);
            body.Variables.Add(vPtr);
            var stV = il.Create(OpCodes.Stloc, vPtr);
            var prefix = il.Create(OpCodes.Ldstr, TAG + " " + label + "=");
            var ldV2 = il.Create(OpCodes.Ldloc, vPtr);
            var boxV = il.Create(OpCodes.Box, tIntPtrMod);
            var catObj = il.Create(OpCodes.Call, concatObj);
            var wlOk = il.Create(OpCodes.Call, writeLine);
            brNonNull.Operand = stV;
            seq = new[] { ldV, dup0, brNonNull, ldNull, wlNull, popNull, brEnd,
                          stV, prefix, ldV2, boxV, catObj, wlOk, nopEnd };
            // 栈：L1(stV)→0, prefix→1, ldV2→2, box→2, concatObj→1, wl→0 ✓
        }
        foreach (var x in seq)
        {
            il.InsertAfter(anchor, x);
            anchor = x;
        }
        Console.WriteLine($"[R237] + {label} ({seq.Length} 条, 空栈版·出口栈0)");
    }

    static ModuleDefinition mod;
    static MethodReference IntPtrToString, concatObj;
    static TypeReference tIntPtrMod;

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
        tIntPtrMod = mod.ImportReference(typeof(IntPtr));
        concatObj = mod.ImportReference(typeof(string).GetMethod("Concat", new[] { typeof(object), typeof(object) }));
        InitRefs(mod, iir);

        var only = Environment.GetEnvironmentVariable("R237_ONLY");
        // 1) IIR: ConvertDelegate stloc.2 (classPtr)
        var ds = iir.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        var cd = ds?.Methods.FirstOrDefault(m => m.Name == "ConvertDelegate" && m.HasBody);
        if (cd == null) { Console.Error.WriteLine("[R237] x 找不到 ConvertDelegate"); return 3; }
        var st2 = cd.Body.Instructions.FirstOrDefault(i => i.OpCode == OpCodes.Stloc_2);
        if (st2 == null) { Console.Error.WriteLine("[R237] x 找不到 ConvertDelegate stloc.2"); return 3; }
        // [R240] stloc.2 之后栈空：重新 ldloc.2 取值打印（v2 = classPtr）
        var v2 = cd.Body.Variables.FirstOrDefault(v => v.Index == 2);
        if (v2 == null) { Console.Error.WriteLine("[R237] x ConvertDelegate 无变量 #2"); return 3; }
        if (only == null || only == "iir")
            Inject(cd.Body.GetILProcessor(), st2, "ConvertDelegate.classPtr", true,
                il2 => il2.Create(OpCodes.Ldloc, (VariableDefinition)v2));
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
        if ((only == null || only == "cctor1") && stNcp != null)
            Inject(il, stNcp, "System.Type.NativeClassPtr", false,
                il2 => il2.Create(OpCodes.Ldsfld, (FieldReference)stNcp.Operand));
        else Console.Error.WriteLine("[R237] !! 找不到 CPS<Il2CppSystem.Type> stsfld");
        // 重取（插入后 anchor 位置仍有效，按字段找）
        var stGm = ins.FirstOrDefault(i => i.OpCode == OpCodes.Stsfld && i.Operand is FieldReference fr2 &&
            fr2.Name == "NativeMethodInfoPtr_GetMethod_Public_Virtual_Final_New_MethodInfo_String_0");
        if ((only == null || only == "cctor2") && stGm != null)
            Inject(il, stGm, "Type.GetMethod(string) nativePtr", false,
                il2 => il2.Create(OpCodes.Ldsfld, (FieldReference)stGm.Operand));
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
        if ((only == null || only == "ua") && uast != null)
            Inject(uacct.Body.GetILProcessor(), uast, "UnityAction2.NativeClassPtr", true,
                il2 => il2.Create(OpCodes.Ldsfld, (FieldReference)uast.Operand));
        else { Console.Error.WriteLine("[R237] x 找不到 UnityAction`2 stsfld NativeClassPtr"); return 3; }
        Save(mod, args[2]);

        Console.WriteLine("[R237] √ 4 处诊断插桩完成（0 行为改变、幂等、原子写回）");

        // [R240] JIT 探针：加载 patched dll，RunClassConstructor 强制 JIT 编译 .cctor。
        // InvalidProgramException = 坏 IL（R239 真机 dup 空栈事故）→ FAIL；
        // 缺 native/其他执行期异常 = IL 编译通过 → PASS。
        if (only == null) JitProbe(args[0], args[1], args[2]);
        return 0;
    }

    static void JitProbe(string iirPath, string mscPath, string uemPath)
    {
        var alc = System.Runtime.Loader.AssemblyLoadContext.Default;
        var msc = alc.LoadFromAssemblyPath(Path.GetFullPath(mscPath));
        var iir = alc.LoadFromAssemblyPath(Path.GetFullPath(iirPath));
        void Try(Type t, string tag)
        {
            if (t == null) { Console.WriteLine($"[R237-JIT] {tag} SKIP(类型未找到)"); return; }
            try
            {
                System.Runtime.CompilerServices.RuntimeHelpers.RunClassConstructor(t.TypeHandle);
                Console.WriteLine($"[R237-JIT] {tag} cctor 编译+执行通过 PASS");
            }
            catch (TypeInitializationException tie)
            {
                var inner = tie.InnerException;
                if (inner is InvalidProgramException)
                    throw new Exception($"[R237-JIT] {tag} cctor IL 无效 FAIL: {inner.Message}");
                Console.WriteLine($"[R237-JIT] {tag} cctor IL 编译通过（执行缺依赖预期 {inner.GetType().Name}: {inner.Message.Split('\n')[0]}）PASS");
            }
        }
        Try(msc.GetType("Il2CppSystem.Type"), "Il2CppSystem.Type");
        Try(uemPath != null && File.Exists(uemPath)
            ? alc.LoadFromAssemblyPath(Path.GetFullPath(uemPath)).GetType("UnityEngine.Events.UnityAction`2")
            : null, "UnityAction`2");
        Try(iir.GetType("Il2CppInterop.Runtime.DelegateSupport"), "DelegateSupport");
    }
}
