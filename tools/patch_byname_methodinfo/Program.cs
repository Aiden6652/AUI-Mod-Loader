// ============================================================================
// R233: 根治预生成 interop 烤死 token 在 iOS GameAssembly 里错位的系统性死链。
//
// 真机铁证链（R232 真机 BUILD=dabf1c6，W^X 死锁已修、PatchAll seq=339 ok=330 跑满后）：
//   Error loading [NebulaLoader]: NRE at DelegateSupport.ConvertDelegate[UnityAction`2]
//   -> UnityEngine.Events.UnityAction`2.op_Implicit -> Nebula.NebulaPlugin.LoadInternal
//   之后 UnityEngine.Time.get_time 在 native->managed trampoline 里 NRE。
// 根因（非新问题，是 R123/R125/R131 同族的系统性暴露）：
//   预生成 interop 的 cctor 用 IL2CPP.GetIl2CppMethodByToken(class, <烤死 token>) 解析
//   NativeMethodInfoPtr_*；token 在 iOS GameAssembly 里错位 -> 找不到 ->
//   GetMethodInfoForMissingMethod 假桩（非0野指针）或 R124a 后的 0 ->
//   il2cpp_runtime_invoke 被 R123/R125 守卫降级返回 0 -> 所有走 runtime_invoke 的
//   interop 方法（internal_from_handle/GetMethod/GetParameters/Time.get_time/...）
//   返回 null -> 下游 NRE。R131 只按名修了 MakeGenericType/get_TypeHandle 两个点。
// 系统性修法（真修复·非绕过·跨 AU 版本/设备/iOS 通用）：
//   把所有 interop dll 的 cctor 里 GetIl2CppMethodByToken 调用改写为按名解析：
//     [ldc.i4 <token>] [call GetIl2CppMethodByToken]  ->  [ldstr "<名>"] [ldc.i4 <参数个数>]
//                                                          [call il2cpp_class_get_method_from_name]
//   名字与参数个数来源（纯元数据驱动，不烤任何值）：
//     ① 紧随 call 的 stsfld 字段 F（NativeMethodInfoPtr_*）-> 同类型内读取 F 的方法 M
//        -> 名字 = M.Name（含 OriginalNameAttribute 时取其值），个数 = M.Parameters.Count。
//     ② F 无同类型读者时，从字段名反解：NativeMethodInfoPtr_<名>_<Vis>_<Static|Instance>
//        _<返回类型>[_<参数类型>... ]_<序号>，参数个数 = 段数-2。
//   il2cpp_class_get_method_from_name 是 il2cpp 官方 icall，按 名字+参数个数 匹配，
//   与 token 无关；找不到返回 0（与现状同坏度，绝不更差）。R123/R125 守卫保留兜底。
//   R127(internal_from_handle 直取)/R131(两方法按名) 与本工具正交共存（幂等）。
// 验收：不再 ConvertDelegate NRE / Time.get_time NRE，sceneLoaded += 成功进 NOS 大厅。
// ============================================================================
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Program
{
    static long s_calls = 0, s_meta = 0, s_parsed = 0, s_skipped = 0, s_table = 0, s_tableChanged = 0;
    static readonly Dictionary<string,int> exact = new Dictionary<string,int>();

    // [R243] PC GameAssembly.dll <-> iOS UnityFramework 精确 token 映射表
    static void LoadTokenMap(string path)
    {
        var b = File.ReadAllBytes(path);
        int p = 0;
        while (p < b.Length)
        {
            int pc = BitConverter.ToInt32(b, p); p += 4;
            int ios = BitConverter.ToInt32(b, p); p += 4;
            int len = BitConverter.ToUInt16(b, p); p += 2;
            string t = Encoding.UTF8.GetString(b, p, len); p += len;
            exact[t + "|" + pc] = ios;
        }
        Console.WriteLine($"[r243] 载入 PC->iOS token 映射 {exact.Count} 条");
    }

    static string Norm(string full)
    {
        if (full == null) return null;
        int lt = full.IndexOf('<');
        if (lt > 0) full = full.Substring(0, lt);
        if (full.StartsWith("Il2Cpp") && full.Length > 6 && char.IsUpper(full[6]))
            full = full.Substring(6);
        return full;
    }
    static IEnumerable<string> CompilerNames(string n)
    {
        var m = Regex.Match(n, @"^_([A-Za-z0-9_]+)_d__(\d+)$");
        if (m.Success) yield return "<" + m.Groups[1].Value + ">d__" + m.Groups[2].Value;
        if (n.StartsWith("__c")) yield return "<>" + n.Substring(2);
    }
    static IEnumerable<string> NormAll(string raw)
    {
        var n = Norm(raw);
        if (n == null) yield break;
        yield return n;
        foreach (var x in CompilerNames(n)) yield return x;
        int slash = n.LastIndexOf('/');
        if (slash >= 0)
        {
            var sh = n.Substring(slash + 1);
            yield return sh;
            foreach (var x in CompilerNames(sh)) yield return x;
        }
    }
    static IEnumerable<string> TypeCandidates(Mono.Collections.Generic.Collection<Instruction> ins, int callIdx)
    {
        for (int j = callIdx + 1; j < Math.Min(ins.Count, callIdx + 6); j++)
            if (ins[j].OpCode == OpCodes.Stsfld && ins[j].Operand is FieldReference fr)
                foreach (var n in NormAll(fr.DeclaringType.FullName)) yield return n;
        for (int j = callIdx - 1; j >= Math.Max(0, callIdx - 6); j--)
        {
            if (ins[j].OpCode != OpCodes.Ldsfld || !(ins[j].Operand is FieldReference f2)) continue;
            var dt = f2.DeclaringType;
            if (dt is GenericInstanceType git && git.GenericArguments.Count > 0)
                foreach (var n in NormAll(git.GenericArguments[0].FullName)) yield return n;
            foreach (var n in NormAll(dt.FullName)) yield return n;
        }
    }

    static readonly string[] VisMarkers = { "Public", "Private", "Protected", "Internal", "InternalCall" };

    static int Main(string[] args)
    {
        if (args.Length < 1)
        {
            Console.Error.WriteLine("用法: patch_byname_methodinfo <dll路径...>");
            return 2;
        }
        var mapFile = args.FirstOrDefault(a => a.EndsWith(".bin", StringComparison.OrdinalIgnoreCase));
        if (mapFile != null && File.Exists(mapFile)) LoadTokenMap(mapFile);
        int fail = 0;
        foreach (var path in args.Where(a => !a.EndsWith(".bin", StringComparison.OrdinalIgnoreCase)))
        {
            try { if (!ProcessDll(path)) fail++; }
            catch (Exception e)
            {
                Console.Error.WriteLine($"[r233] ✗ {Path.GetFileName(path)}: {e.GetType().Name} {e.Message}");
                fail++;
            }
        }
        Console.WriteLine($"[r233] 汇总: ByToken调用={s_calls} 查表精确={s_table}(换token={s_tableChanged}) 按名改写={s_meta + s_parsed} (元数据{s_meta}/字段名反解{s_parsed}) 跳过={s_skipped}");
        return fail == 0 ? 0 : 1;
    }

    record Edit(int TokenIdx, int CallIdx, string Name, int PCount, MethodReference ByToken);

    static bool ProcessDll(string path)
    {
        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(path)));
        var asm = AssemblyDefinition.ReadAssembly(path, new ReaderParameters
        {
            InMemory = true,
            AssemblyResolver = resolver,
        });
        var mod = asm.MainModule;
        long dllCalls = 0, dllRewritten = 0, r242Fallback = 0;

        foreach (var type in mod.GetTypes().ToList())
        {
            var cctor = type.Methods.FirstOrDefault(m => m.Name == ".cctor" && m.HasBody);
            if (cctor == null) continue;

            // 字段 F -> 同类型内读取 F 的方法（含 .ctor；排除 cctor 自身）
            var fieldUser = new Dictionary<string, MethodDefinition>();
            foreach (var m in type.Methods)
            {
                if (!m.HasBody || m.Name == ".cctor") continue;
                foreach (var i in m.Body.Instructions)
                    if (i.OpCode == OpCodes.Ldsfld && i.Operand is FieldReference fr &&
                        fr.Name != null && fr.Name.StartsWith("NativeMethodInfoPtr_"))
                        fieldUser[fr.Name] = m;
            }

            var instrs = cctor.Body.Instructions;
            // 模拟器先验原版：原版都模拟不过（如含 try/catch 桩类）-> 整类型跳过不写
            if (!VerifyCctorStack(cctor))
            {
                foreach (var i in instrs)
                    if (i.OpCode == OpCodes.Call && i.Operand is MethodReference mrx &&
                        mrx.Name == "GetIl2CppMethodByToken") s_skipped++;
                continue;
            }
            var edits = new List<Edit>();
            MethodReference newRefProto = null;
            for (int i = 0; i < instrs.Count - 1; i++)
            {
                var call = instrs[i];
                if (call.OpCode != OpCodes.Call || call.Operand is not MethodReference mr ||
                    mr.Name != "GetIl2CppMethodByToken")
                    continue;
                s_calls++; dllCalls++;
                newRefProto ??= mr;
                var st = instrs[i + 1];
                if (st.OpCode != OpCodes.Stsfld || st.Operand is not FieldReference fr2 ||
                    fr2.Name == null || !fr2.Name.StartsWith("NativeMethodInfoPtr_"))
                { s_skipped++; continue; }

                string mname; int pcount; bool fromMeta = false;
                if (fieldUser.TryGetValue(fr2.Name, out var user) && user.Parameters != null)
                {
                    mname = user.Name; pcount = user.Parameters.Count;
                    foreach (var a in user.CustomAttributes)
                        if (a.AttributeType.Name.Contains("OriginalName") && a.HasConstructorArguments &&
                            a.ConstructorArguments.Count > 0 && a.ConstructorArguments[0].Value is string on &&
                            !string.IsNullOrEmpty(on))
                        { mname = on; break; }
                    fromMeta = true;
                }
                else if (TryParseFieldName(fr2.Name, out mname, out pcount))
                {
                }
                else { s_skipped++; continue; }

                int tokenIdx = i - 1;
                if (tokenIdx < 0 || !instrs[tokenIdx].OpCode.Name.StartsWith("ldc.i4"))
                { s_skipped++; continue; }

                // [R243] 查表优先：命中则直接把烤死的 PC token 换成 iOS token，保留原生 GetIl2CppMethodByToken
                if (exact.Count > 0)
                {
                    int pcTok;
                    try { pcTok = Convert.ToInt32(instrs[tokenIdx].Operand); }
                    catch { pcTok = 0; }
                    int iosTok = 0;
                    if (pcTok != 0)
                        foreach (var tn in TypeCandidates(instrs, i))
                            if (exact.TryGetValue(tn + "|" + pcTok, out iosTok)) break;
                    if (iosTok != 0)
                    {
                        s_table++;
                        if (iosTok != pcTok)
                        {
                            instrs[tokenIdx].OpCode = OpCodes.Ldc_I4;
                            instrs[tokenIdx].Operand = iosTok;
                            s_tableChanged++;
                        }
                        continue;
                    }
                }

                if (fromMeta) s_meta++; else s_parsed++;
                edits.Add(new Edit(tokenIdx, i, mname, pcount, mr));
            }

            if (edits.Count == 0 || newRefProto == null) continue;

            // [R242] 构造 IIR::IL2CPP::R242_EnsureMethod 引用（scope 复用本模块已有 IIR 0.0.0.0）
            var ensureRef = new MethodReference("R242_EnsureMethod",
                mod.TypeSystem.IntPtr, newRefProto.DeclaringType) { HasThis = false };
            ensureRef.Parameters.Add(new ParameterDefinition("clazz", 0, mod.TypeSystem.IntPtr));
            ensureRef.Parameters.Add(new ParameterDefinition("name", 0, mod.TypeSystem.String));
            ensureRef.Parameters.Add(new ParameterDefinition("count", 0, mod.TypeSystem.Int32));
            ensureRef.Parameters.Add(new ParameterDefinition("orig", 0, mod.TypeSystem.IntPtr));

            // 倒序应用，保证索引有效
            foreach (var e in edits.AsEnumerable().Reverse())
            {
                var il = cctor.Body.GetILProcessor();
                var live = cctor.Body.Instructions;
                var oldToken = live[e.TokenIdx];
                var oldCall = live[e.CallIdx];
                var newRef = new MethodReference("il2cpp_class_get_method_from_name",
                    e.ByToken.ReturnType, e.ByToken.DeclaringType) { HasThis = false };
                newRef.Parameters.Add(new ParameterDefinition("clazz", 0, e.ByToken.Parameters[0].ParameterType));
                newRef.Parameters.Add(new ParameterDefinition("name", 0, mod.TypeSystem.String));
                newRef.Parameters.Add(new ParameterDefinition("count", 0, e.ByToken.Parameters[1].ParameterType));
                il.InsertBefore(oldCall, il.Create(OpCodes.Ldstr, e.Name));
                il.InsertBefore(oldCall, il.Create(OpCodes.Ldc_I4, e.PCount));
                var newCall = il.Create(OpCodes.Call, newRef);
                il.Replace(oldCall, newCall);
                il.Remove(oldToken);

                // [R242] 元数据遍历兜底：按名为 0 时用 il2cpp_class_get_methods 遍历匹配
                //   ldsfld F; brtrue done; ldsfld CPS; ldstr name; ldc.i4 count;
                //   ldsfld F; call R242_EnsureMethod; stsfld F; done: nop   (出口栈0)
                var st = newCall.Next;
                if (st != null && st.OpCode == OpCodes.Stsfld &&
                    newCall.Previous != null && newCall.Previous.Previous != null &&
                    newCall.Previous.Previous.Previous != null &&
                    newCall.Previous.Previous.Previous.OpCode == OpCodes.Ldsfld)
                {
                    var fieldRef = (FieldReference)st.Operand;
                    var cpsRef = (FieldReference)newCall.Previous.Previous.Previous.Operand;
                    var done = il.Create(OpCodes.Nop);
                    var seq = new[] {
                        il.Create(OpCodes.Ldsfld, fieldRef),
                        il.Create(OpCodes.Brtrue, done),
                        il.Create(OpCodes.Ldsfld, cpsRef),
                        il.Create(OpCodes.Ldstr, e.Name),
                        il.Create(OpCodes.Ldc_I4, e.PCount),
                        il.Create(OpCodes.Ldsfld, fieldRef),
                        il.Create(OpCodes.Call, ensureRef),
                        il.Create(OpCodes.Stsfld, fieldRef),
                        done
                    };
                    var anchor = st;
                    foreach (var x in seq) { il.InsertAfter(anchor, x); anchor = x; }
                    r242Fallback++;
                }
            }

            if (edits.Count > 0 && !VerifyCctorStack(cctor))
            {
                Console.Error.WriteLine($"[r233] ✗ {type.FullName} cctor 编辑后栈校验不过，拒绝整 dll（编辑前后应只差局部平衡替换，此为工具 bug）");
                return false;
            }
            dllRewritten += edits.Count;
        }

        if (dllCalls == 0)
        {
            Console.WriteLine($"[r233] {Path.GetFileName(path)}: 无 ByToken 调用（已补丁或不含），不写回");
            return true;
        }
        string tmp = path + ".r233tmp";
        asm.Write(tmp);
        asm.Dispose();
        File.Copy(tmp, path, true);
        File.Delete(tmp);
        Console.WriteLine($"[r233] {Path.GetFileName(path)}: ByToken={dllCalls} 按名改写={dllRewritten} 遍历兜底={r242Fallback} 跳过={dllCalls - dllRewritten}");
        return true;
    }

    // NativeMethodInfoPtr_<名>_<Vis>_<Static|Instance>_<Ret>[_<ParamType>...]_<序号>
    static bool TryParseFieldName(string fn, out string name, out int pcount)
    {
        name = null; pcount = -1;
        if (!fn.StartsWith("NativeMethodInfoPtr_")) return false;
        var rest = fn.Substring("NativeMethodInfoPtr_".Length);
        int us = rest.LastIndexOf('_');
        if (us < 0 || !int.TryParse(rest.Substring(us + 1), out _)) return false;
        var core = rest.Substring(0, us);
        int visPos = -1;
        foreach (var v in VisMarkers)
        {
            int p = core.LastIndexOf("_" + v + "_", StringComparison.Ordinal);
            if (p >= 0 && (visPos < 0 || p > visPos)) visPos = p;
        }
        if (visPos < 0) return false;
        name = core.Substring(0, visPos);
        if (name.EndsWith("_ctor")) name = name.Substring(0, name.Length - 5) + ".ctor";
        var afterVis = core.Substring(visPos + 1);
        var segs = afterVis.Split('_');
        if (segs.Length < 2) return false;
        pcount = Math.Max(0, segs.Length - 2);   // 去掉 Static|Instance 与返回类型两段
        return name.Length > 0;
    }

    // 简单栈深度模拟：汇合点栈深一致、ret 处栈深符合返回类型
    static bool VerifyCctorStack(MethodDefinition m)
    {
        var il = m.Body.Instructions;
        var index = new Dictionary<Instruction, int>();
        for (int i = 0; i < il.Count; i++) index[il[i]] = i;
        var depth = new int[il.Count];
        for (int i = 0; i < il.Count; i++) depth[i] = -1;
        var work = new Stack<int>();
        work.Push(0); depth[0] = 0;
        int expectRet = m.ReturnType.FullName == "System.Void" ? 0 : 1;
        try
        {
            while (work.Count > 0)
            {
                int idx = work.Pop();
                if (idx < 0 || idx >= il.Count) continue;
                int d = depth[idx];
                var ins = il[idx];
                if (ins.OpCode == OpCodes.Ret)
                {
                    if (d != expectRet) return false;
                    continue;
                }
                int nd = d + StackDelta(ins);
                if (nd < 0) return false;
                if (ins.OpCode.FlowControl == FlowControl.Branch && ins.Operand is Instruction tb)
                { Go(index[tb], nd); continue; }
                if (ins.OpCode.FlowControl == FlowControl.Cond_Branch && ins.Operand is Instruction tc)
                {
                    int pop = 0;
                    if (ins.OpCode == OpCodes.Brtrue || ins.OpCode == OpCodes.Brtrue_S ||
                        ins.OpCode == OpCodes.Brfalse || ins.OpCode == OpCodes.Brfalse_S) pop = 1;
                    else if (ins.OpCode == OpCodes.Beq || ins.OpCode == OpCodes.Bne_Un ||
                             ins.OpCode == OpCodes.Blt || ins.OpCode == OpCodes.Blt_S ||
                             ins.OpCode == OpCodes.Bgt || ins.OpCode == OpCodes.Bgt_S ||
                             ins.OpCode == OpCodes.Ble || ins.OpCode == OpCodes.Ble_S ||
                             ins.OpCode == OpCodes.Bge || ins.OpCode == OpCodes.Bge_S) pop = 2;
                    nd -= pop;
                    Go(index[tc], nd);
                }
                if (ins.OpCode.FlowControl != FlowControl.Branch && idx + 1 < il.Count) Go(idx + 1, nd);
            }
            return true;
        }
        catch (InvalidOperationException) { return false; }

        void Go(int target, int dd)
        {
            if (target < 0 || target >= depth.Length) return;
            if (depth[target] == -1) { depth[target] = dd; work.Push(target); }
            else if (depth[target] != dd) throw new InvalidOperationException($"栈深不一致 @{target}");
        }
    }

    static int StackDelta(Instruction ins)
    {
        var n = ins.OpCode.Name;
        switch (n)
        {
            case "dup": return 1;
            case "pop": return -1;
            case "add": case "sub": case "mul": case "div": case "div.un":
            case "and": case "or": case "xor": case "shl": case "shr":
            case "ceq": case "clt": case "clt.un": case "cgt": case "cgt.un":
            case "sub.ovf": case "add.ovf": return -1;
            case "ldobj": case "ldind.i1": case "ldind.u1": case "ldind.i2": case "ldind.u2":
            case "ldind.i4": case "ldind.u4": case "ldind.i8": case "ldind.r4": case "ldind.r8":
            case "ldind.ref": case "ldlen": return 0;   // 已在 ld 前缀里算过？保守 0
            case "newarr": return 0;                    // 弹 count 压 array
            case "localloc": return 0;                  // 弹 size 压 ptr
            case "stelem": case "stelem.i": case "stelem.i1": case "stelem.i2":
            case "stelem.i4": case "stelem.i8": case "stelem.r4": case "stelem.r8":
            case "stelem.ref": return -3;               // 弹 array/index/value
            case "ldelem": case "ldelem.i": case "ldelem.i1": case "ldelem.i2":
            case "ldelem.i4": case "ldelem.i8": case "ldelem.r4": case "ldelem.r8":
            case "ldelem.ref": return -1;               // 弹 array/index 压 value
        }
        if (n.StartsWith("conv.") || n == "neg" || n == "not" ||
            n == "box" || n == "unbox" || n == "unbox.any" ||
            n == "isinst" || n == "castclass") return 0;
        if (n == "throw") return -1;
        if (n.StartsWith("ldc.")) return 1;
        if (n.StartsWith("ldarg") || n.StartsWith("ldloc")) return 1;
        if (n.StartsWith("starg") || n.StartsWith("stloc")) return -1;
        if (n.StartsWith("stind") || n.StartsWith("stobj")) return -2;
        if (n.StartsWith("ld")) return 1;   /* ldstr/ldnull/ldtoken/ldsflda/sizeof 等 */
        if (n.StartsWith("ldsfld")) return 1;
        if (n.StartsWith("stsfld")) return -1;
        if (n == "ldflda" || n == "ldsflda") return 1;
        if (n.StartsWith("ldfld")) return 0;    // ldfld: 弹 obj 压值，净 0
        if (n.StartsWith("stfld")) return -2;
        if (n.StartsWith("call") || n.StartsWith("newobj"))
        {
            if (ins.Operand is MethodReference mr)
            {
                int d = (mr.HasThis && !mr.ExplicitThis) ? 1 : 0;
                foreach (var p in mr.Parameters) d--;
                if (mr.ReturnType.FullName != "System.Void") d++;
                if (n == "newobj") d = 1;   // newobj 消费参数产出对象引用
                return d;
            }
            return 0;
        }
        if (n.StartsWith("br") || n.StartsWith("leave") || n.StartsWith("nop") || n.StartsWith("ret")) return 0;
        return 0;
    }
}
