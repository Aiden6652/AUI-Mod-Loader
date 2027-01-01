// R283 纯诊断插桩（0 行为改变）：钉死 NOS 加载协程到底有没有被 Unity 驱动。
// 真机 R282 铁证：
//   - NebulaLog.txt 只有 37 字节文件头，NOS 自身日志一行未写；
//   - [R277] 已出现 CollectionExtensions.WrapToIl2Cpp -> Il2CppManagedEnumerator 注册，
//     说明 LoadPatch.Prefix 执行到了 StartCoroutine(WrapToIl2Cpp(CoLoadNebula(...)))；
//   - [R282] pause:false 已真调、_displayLink paused=0、vsync 120Hz 到主线程，
//     但 [R278] t0 仍 107/125 次停在 mach_msg2_trap；
//   - LoadPatch.cs 的 CoLoadNebula state=0 创建 NebulaLogo 后按 Time.deltaTime 淡入，
//     第一帧 p=1 -> alpha=0（全黑）；要到 IL_0614 才 MoveNext PreloadManager.CoLoad()
//     并写 NOS 日志。若 Unity 不驱动协程，画面必黑且 NebulaLog.txt 必只有文件头。
// 本工具只在 BepInEx.Unity.IL2CPP.dll 的 4 个托管立足点插纯标签 Console.WriteLine，
// 不改任何控制流/参数/返回值，全部栈中立（入口栈 0 -> 出口栈 0；MoveNext 出口保留 bool）。
// 与 R237 已真机验证的 [R237-DIAG] 同一引用 scope 与落盘通道（[mono-out] -> nebula_host.txt）。
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    const string TAG = "[R283-M]";
    static MethodReference writeLine;

    static bool Already(MethodDefinition m)
    {
        return m.HasBody && m.Body.Instructions.Any(i =>
            i.OpCode == OpCodes.Ldstr && i.Operand is string s && s.StartsWith(TAG + " "));
    }

    // 入口栈空 -> 出口栈空：ldstr / call Console.WriteLine(string) / pop
    static void InjectEntry(ILProcessor il, string label)
    {
        var first = il.Body.Instructions[0];
        il.InsertBefore(first, il.Create(OpCodes.Ldstr, TAG + " " + label));
        il.InsertBefore(first, il.Create(OpCodes.Call, writeLine));
        il.InsertBefore(first, il.Create(OpCodes.Pop));
        Console.WriteLine("[R283] + 入口 " + label + "（栈中立 0->0）");
    }

    // MoveNext 的 ret 前：栈顶是 bool。dup + brtrue + 纯标签 + pop 两分支，出口栈仍是原 bool。
    static void InjectRetBool(ILProcessor il)
    {
        var ret = il.Body.Instructions.Last(i => i.OpCode == OpCodes.Ret);
        var nopEnd = il.Create(OpCodes.Nop);
        var dup = il.Create(OpCodes.Dup);
        var brTrue = il.Create(OpCodes.Brtrue, nopEnd);
        var ld0 = il.Create(OpCodes.Ldstr, TAG + " MoveNext RET=0");
        var wl0 = il.Create(OpCodes.Call, writeLine);
        var pop0 = il.Create(OpCodes.Pop);
        var brEnd = il.Create(OpCodes.Br, nopEnd);
        var ld1 = il.Create(OpCodes.Ldstr, TAG + " MoveNext RET=1");
        var wl1 = il.Create(OpCodes.Call, writeLine);
        var pop1 = il.Create(OpCodes.Pop);
        brTrue.Operand = ld1;
        foreach (var x in new[] { dup, brTrue, ld0, wl0, pop0, brEnd, ld1, wl1, pop1, nopEnd })
            il.InsertBefore(ret, x);
        Console.WriteLine("[R283] + MoveNext RET=1/0（栈中立 bool->bool）");
    }

    static int Main(string[] args)
    {
        if (args.Length < 1)
        { Console.Error.WriteLine("用法: patch_diag_r283 <BepInEx.Unity.IL2CPP.dll>"); return 2; }
        string path = args[0];
        if (!File.Exists(path)) { Console.Error.WriteLine("[R283] 找不到 " + path); return 3; }

        var mod = ModuleDefinition.ReadModule(path, new ReaderParameters { InMemory = true });
        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));

        var ce = mod.GetTypes().FirstOrDefault(t => t.FullName ==
            "BepInEx.Unity.IL2CPP.Utils.Collections.CollectionExtensions");
        var wrap = ce?.Methods.FirstOrDefault(m => m.Name == "WrapToIl2Cpp" &&
            m.Parameters.Count == 1 &&
            m.Parameters[0].ParameterType.FullName == "System.Collections.IEnumerator" &&
            m.HasBody);
        if (wrap == null) { Console.Error.WriteLine("[R283] x 找不到 WrapToIl2Cpp(IEnumerator)"); return 4; }
        if (!Already(wrap)) InjectEntry(wrap.Body.GetILProcessor(), "WrapToIl2Cpp ENTER");
        else Console.WriteLine("[R283] WrapToIl2Cpp 已插过（幂等）");

        var ime = mod.GetTypes().FirstOrDefault(t => t.FullName ==
            "BepInEx.Unity.IL2CPP.Utils.Collections.Il2CppManagedEnumerator");
        if (ime == null) { Console.Error.WriteLine("[R283] x 找不到 Il2CppManagedEnumerator"); return 5; }

        var ctor = ime.Methods.FirstOrDefault(m => m.Name == ".ctor" && m.Parameters.Count == 1 &&
            m.Parameters[0].ParameterType.FullName == "System.Collections.IEnumerator" && m.HasBody);
        if (ctor == null) { Console.Error.WriteLine("[R283] x 找不到 IME..ctor(IEnumerator)"); return 6; }
        if (!Already(ctor)) InjectEntry(ctor.Body.GetILProcessor(), "IME ctor ENTER");
        else Console.WriteLine("[R283] IME ctor 已插过（幂等）");

        var mn = ime.Methods.FirstOrDefault(m => m.Name == "MoveNext" && m.HasBody);
        if (mn == null) { Console.Error.WriteLine("[R283] x 找不到 IME::MoveNext"); return 7; }
        if (!Already(mn))
        {
            var il = mn.Body.GetILProcessor();
            InjectEntry(il, "MoveNext ENTER");
            InjectRetBool(il);
        }
        else Console.WriteLine("[R283] IME::MoveNext 已插过（幂等）");

        string tmp = path + ".r283tmp";
        mod.Write(tmp);
        mod.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
        Console.WriteLine("[R283] √ 协程驱动诊断插桩完成（0 行为改变、幂等、原子写回）");
        return 0;
    }
}
