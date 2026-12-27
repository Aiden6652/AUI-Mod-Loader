using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// [R246] R245 真机证伪「虚解析返回 0」：[R245-DIAG] GetParameters.vm=NONNULL，
// 但 [R235-DIAG] getParameters=NULL —— iOS 上 il2cpp_runtime_invoke(vm, obj, ...) 对
// RuntimeMethodInfo::GetParameters 返回 NULL（stripped icall / methodPointer 未绑定），
// 而 Il2CppInterop.Runtime.DelegateSupport.ConvertDelegate<T> 直接对结果 get_Count() -> NRE。
//
// 真修：绕开 il2cpp_runtime_invoke 反射坏链，用 IL2CPP 标准 metadata C API 直接构造
// 等价的 Il2CppReferenceArray<ParameterInfo>（与 GetParameters() 返回类型完全一致）：
//   il2cpp_class_get_method_from_name(classPtr, "Invoke", managedCount)
//   -> il2cpp_method_get_param_count / il2cpp_method_get_param / il2cpp_type_get_object
//   -> il2cpp_object_new(ParameterInfo) + il2cpp_field_set_value_object(field "ClassImpl")
//   -> il2cpp_array_new(ParameterInfo, n) + 写 Il2CppArray 元素区 (header 0x20 on arm64)
//   -> Il2CppObjectPool.Get<Il2CppReferenceArray<ParameterInfo>>(IntPtr)
// 不改参数/返回值/分支语义，不改 IPA/模组 dll，仅改 interop dll；带 [R246-DIAG] 纯标签诊断。
class PatchR246
{
    static readonly string TAG = "[R246-DIAG]";
    static ModuleDefinition mod;
    static TypeReference iirType, tIntPtr, tUInt32, tVoid, tString, retArrayType;
    static MethodReference mGetMethodByName, mGetParamCount, mGetParam, mTypeGetObject;
    static MethodReference mGetIl2CppClass, mArrayNew, mObjectNew, mFieldFromName, mFieldSetValueObject;
    // [R252] iOS 上 il2cpp_class_get_field_from_name 返回 0 时的 metadata 遍历兜底
    static MethodReference mClassGetFields, mClassNumFields, mClassName_, mFieldGetName_, mFieldGetOffset;
    static MethodReference mStrEq, writeLineObj;
    static MethodReference poolGetGeneric;
    static MethodReference writeLine;
    static int s_patched;

    static MethodReference MkRef(TypeReference decl, string name, TypeReference ret, params TypeReference[] ps)
    {
        var mr = new MethodReference(name, ret, decl);
        mr.HasThis = false;
        foreach (var p in ps) mr.Parameters.Add(new ParameterDefinition(p));
        return mr;
    }

    static MethodDefinition FindMethod(string typeName, string name, int paramCount)
    {
        var t = mod.GetTypes().FirstOrDefault(x => x.FullName == typeName);
        if (t == null) throw new Exception("找不到类型 " + typeName);
        var m = t.Methods.FirstOrDefault(x => x.Name == name && x.Parameters.Count == paramCount &&
                                              x.ReturnType.FullName != "System.Void");
        if (m == null) throw new Exception($"找不到方法 {typeName}::{name}({paramCount})");
        return m;
    }

    static void InitRefs()
    {
        tIntPtr = mod.TypeSystem.IntPtr;
        tUInt32 = mod.TypeSystem.UInt32;
        tVoid = mod.TypeSystem.Void;
        tString = mod.TypeSystem.String;
        var iirDef = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.IL2CPP");
        if (iirDef == null) throw new Exception("模块无 IL2CPP 类");
        iirType = iirDef;

        Func<string, int, MethodDefinition> api = (n, c) =>
            iirDef.Methods.FirstOrDefault(m => m.Name == n && m.Parameters.Count == c)
            ?? throw new Exception("IL2CPP 缺 API: " + n + "(" + c + ")");

        mGetMethodByName = api("il2cpp_class_get_method_from_name", 3);
        mGetParamCount = api("il2cpp_method_get_param_count", 1);
        mGetParam = api("il2cpp_method_get_param", 2);
        mTypeGetObject = api("il2cpp_type_get_object", 1);
        mGetIl2CppClass = api("GetIl2CppClass", 3);
        mArrayNew = api("il2cpp_array_new", 2);
        mObjectNew = api("il2cpp_object_new", 1);
        mFieldFromName = api("il2cpp_class_get_field_from_name", 2);
        mFieldSetValueObject = api("il2cpp_field_set_value_object", 3);
        mClassGetFields = api("il2cpp_class_get_fields", 2);
        mClassNumFields = api("il2cpp_class_num_fields", 1);
        mClassName_ = api("il2cpp_class_get_name_", 1);
        mFieldGetName_ = api("il2cpp_field_get_name_", 1);
        mFieldGetOffset = api("il2cpp_field_get_offset", 1);
        mStrEq = mod.ImportReference(typeof(string).GetMethod("op_Equality", new[] { typeof(string), typeof(string) }));
        writeLineObj = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(object) }));

        var pool = mod.GetTypes().FirstOrDefault(t => t.FullName == "Il2CppInterop.Runtime.Runtime.Il2CppObjectPool");
        var getDef = pool?.Methods.FirstOrDefault(m => m.Name == "Get" && m.HasGenericParameters && m.Parameters.Count == 1);
        if (getDef == null) throw new Exception("找不到 Il2CppObjectPool::Get<T>");
        poolGetGeneric = getDef;
        writeLine = mod.ImportReference(typeof(Console).GetMethod("WriteLine", new[] { typeof(string) }));
    }

    static void VerifyStack(MethodBody body)
    {
        var ins = body.Instructions;
        int[] depth = new int[ins.Count];
        for (int i = 0; i < ins.Count; i++) depth[i] = -9999;
        depth[0] = 0;
        var queue = new System.Collections.Generic.Queue<int>();
        queue.Enqueue(0);
        while (queue.Count > 0)
        {
            int i = queue.Dequeue();
            var c = ins[i];
            int d = depth[i]; if (d == -9999) throw new Exception("不可达指令 @" + c);
            int pop = 0, push = 0;
            switch (c.OpCode.Code)
            {
                case Code.Nop: case Code.Break: case Code.Br: case Code.Br_S: break;
                case Code.Ldarg_0: case Code.Ldarg_1: case Code.Ldarg_2: case Code.Ldarg_3:
                case Code.Ldc_I4_M1: case Code.Ldc_I4_0: case Code.Ldc_I4_1: case Code.Ldc_I4_2:
                case Code.Ldc_I4_3: case Code.Ldc_I4_4: case Code.Ldc_I4_5: case Code.Ldc_I4_6:
                case Code.Ldc_I4_7: case Code.Ldc_I4_8: case Code.Ldnull: push = 1; break;
                case Code.Ldc_I4: case Code.Ldc_I4_S: case Code.Ldc_I8: case Code.Ldc_R4:
                case Code.Ldc_R8: case Code.Ldstr: case Code.Ldarg: case Code.Ldarg_S:
                case Code.Ldloc: case Code.Ldloc_S: case Code.Ldloc_0: case Code.Ldloc_1:
                case Code.Ldloc_2: case Code.Ldloc_3: case Code.Ldsfld:
                case Code.Ldloca: case Code.Ldloca_S: case Code.Ldtoken: push = 1; break;
                case Code.Dup: pop = 0; push = 1; break;
                case Code.Conv_I: case Code.Conv_U: case Code.Conv_U8: case Code.Conv_I4:
                case Code.Conv_I8: case Code.Conv_U1: case Code.Conv_U2: case Code.Conv_I1:
                case Code.Conv_I2: case Code.Conv_R_Un:
                case Code.Ldobj: case Code.Unbox: case Code.Unbox_Any: case Code.Box:
                case Code.Ldfld: case Code.Ldflda: case Code.Ldind_I4: case Code.Ldind_R4:
                case Code.Ldind_Ref: case Code.Ldind_I: case Code.Conv_R4: case Code.Conv_R8:
                case Code.Ldlen: case Code.Neg: case Code.Not: case Code.Newarr:
                case Code.Ldind_I1: case Code.Ldind_U1: case Code.Ldind_I2: case Code.Ldind_U2:
                case Code.Ldind_I8: case Code.Ldind_U4: case Code.Ldind_R8:
                    pop = 1; push = 1; break;
                case Code.Stind_Ref: case Code.Stind_I4: case Code.Stind_R4: case Code.Stind_I:
                case Code.Stind_I1: case Code.Stind_I2: case Code.Stind_I8: case Code.Stind_R8:
                case Code.Stfld: case Code.Cpobj: case Code.Stobj:
                    pop = 2; push = 0; break;
                case Code.Stelem_Ref: case Code.Stelem_I4: case Code.Stelem_Any:
                    pop = 3; push = 0; break;
                case Code.Initobj: pop = 1; break;
                case Code.Shl: case Code.Add: case Code.Sub: case Code.Mul: case Code.Div:
                case Code.And: case Code.Or: case Code.Xor:
                case Code.Ldelem_Ref: case Code.Ldelem_I4: case Code.Ldelem_Any:
                    pop = 2; push = 1; break;
                case Code.Newobj:
                {
                    var mr = (MethodReference)c.Operand;
                    pop = mr.Parameters.Count; push = 1; break;
                }
                case Code.Throw: case Code.Rethrow: continue;
                case Code.Brtrue: case Code.Brtrue_S: case Code.Brfalse: case Code.Brfalse_S: pop = 1; break;
                case Code.Bge_Un: case Code.Bge_Un_S: case Code.Blt_Un: case Code.Blt_Un_S:
                case Code.Beq: case Code.Beq_S: case Code.Bne_Un: case Code.Bne_Un_S:
                case Code.Bge: case Code.Bge_S: case Code.Blt: case Code.Blt_S:
                case Code.Bgt: case Code.Bgt_S: case Code.Ble: case Code.Ble_S:
                case Code.Bgt_Un: case Code.Bgt_Un_S: case Code.Ble_Un: case Code.Ble_Un_S:
                    pop = 2; break;
                case Code.Pop: case Code.Stloc: case Code.Stloc_S: case Code.Stloc_0:
                case Code.Stloc_1: case Code.Stloc_2: case Code.Stloc_3: case Code.Stsfld: pop = 1; break;
                case Code.Call: case Code.Callvirt:
                {
                    var mr = (MethodReference)c.Operand;
                    pop = mr.Parameters.Count + (mr.HasThis ? 1 : 0);
                    push = mr.ReturnType.FullName == "System.Void" ? 0 : 1;
                    break;
                }
                case Code.Calli:
                {
                    var cs = (CallSite)c.Operand;
                    pop = cs.Parameters.Count + (cs.HasThis ? 1 : 0) + 1;
                    push = cs.ReturnType.FullName == "System.Void" ? 0 : 1;
                    break;
                }
                case Code.Ret:
                {
                    if (body.Method.ReturnType.FullName != "System.Void" && d != 1)
                        throw new Exception("ret 栈深 != 1 @ " + c);
                    // [R248] 防回归：ldnull 是对象引用，不能作为值类型(如 IntPtr)返回值，
                    // 否则 mono JIT 校验器抛 InvalidProgramException(at ret)。
                    if (c.Previous != null && c.Previous.OpCode == OpCodes.Ldnull &&
                        body.Method.ReturnType.IsValueType)
                        throw new Exception("ret 前 ldnull 不能返回值类型 " +
                                            body.Method.ReturnType.FullName + " @ " + c);
                    continue;
                }
                default: throw new Exception("栈校验未覆盖 opcode: " + c.OpCode + " @ " + c);
            }
            int next = d - pop + push;
            if (Environment.GetEnvironmentVariable("R246_TRACE") == "1")
                Console.WriteLine($"  T i={i} d={d} pop={pop} push={push} next={next} :: {c}");
            if (next < 0) throw new Exception("栈下溢 @ " + c);
            if (c.OpCode == OpCodes.Br || c.OpCode == OpCodes.Br_S)
            {
                int t = ins.IndexOf((Instruction)c.Operand);
                if (depth[t] != -9999 && depth[t] != next) throw new Exception("分支栈冲突 @" + c);
                if (depth[t] == -9999) { depth[t] = next; queue.Enqueue(t); }
            }
            else if (c.OpCode.FlowControl == FlowControl.Cond_Branch)
            {
                int t = ins.IndexOf((Instruction)c.Operand);
                if (depth[t] != -9999 && depth[t] != next) throw new Exception("条件分支栈冲突 @" + c + " target=" + ins[t] + " depth[t]=" + depth[t] + " next=" + next + " d=" + d);
                if (depth[t] == -9999) { depth[t] = next; queue.Enqueue(t); }
                int nx = i + 1;
                if (nx < ins.Count)
                {
                    if (depth[nx] != -9999 && depth[nx] != next) throw new Exception("落空分支栈冲突 @" + c);
                    if (depth[nx] == -9999) { depth[nx] = next; queue.Enqueue(nx); }
                }
            }
            else if (i + 1 < ins.Count)
            {
                if (depth[i + 1] != -9999 && depth[i + 1] != next) throw new Exception("顺序栈冲突 @" + c);
                if (depth[i + 1] == -9999) { depth[i + 1] = next; queue.Enqueue(i + 1); }
            }
        }
    }

    static void Diag(ILProcessor il, string msg)
    {
        il.Emit(OpCodes.Ldstr, TAG + " " + msg);
        il.Emit(OpCodes.Call, writeLine);
    }

    static MethodDefinition BuildHelper(TypeReference retArray)
    {
        var ds = mod.GetTypes().First(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        var helper = new MethodDefinition("R246_BuildParameters",
            MethodAttributes.Private | MethodAttributes.Static | MethodAttributes.HideBySig, tIntPtr);
        helper.Parameters.Add(new ParameterDefinition(tIntPtr));   // classPtr
        helper.Parameters.Add(new ParameterDefinition(mod.TypeSystem.Int32)); // managedParamCount
        helper.Body.InitLocals = true;
        var vM = new VariableDefinition(tIntPtr);
        var vN = new VariableDefinition(tUInt32);
        var vCls = new VariableDefinition(tIntPtr);
        var vArr = new VariableDefinition(tIntPtr);
        var vData = new VariableDefinition(tIntPtr);
        var vI = new VariableDefinition(tUInt32);
        var vPt = new VariableDefinition(tIntPtr);
        var vTypeObj = new VariableDefinition(tIntPtr);
        var vPInfo = new VariableDefinition(tIntPtr);
        var vField = new VariableDefinition(tIntPtr);
        // [R252] metadata 遍历兜底 locals
        var vIter = new VariableDefinition(tIntPtr);
        var vField2 = new VariableDefinition(tIntPtr);
        var vFName = new VariableDefinition(mod.TypeSystem.String);
        var vClsName = new VariableDefinition(mod.TypeSystem.String);
        var vNumFields = new VariableDefinition(tUInt32);
        var vOff = new VariableDefinition(tUInt32);
        foreach (var v in new[] { vM, vN, vCls, vArr, vData, vI, vPt, vTypeObj, vPInfo, vField,
                                  vIter, vField2, vFName, vClsName, vNumFields, vOff })
            helper.Body.Variables.Add(v);

        var il = helper.Body.GetILProcessor();
        var mOk = il.Create(OpCodes.Nop);
        var clsOk = il.Create(OpCodes.Nop);
        var arrOk = il.Create(OpCodes.Nop);
        var loop = il.Create(OpCodes.Nop);
        var ptOk = il.Create(OpCodes.Nop);
        var toOk = il.Create(OpCodes.Nop);
        var fldOk = il.Create(OpCodes.Nop);
        var fldLoop = il.Create(OpCodes.Nop);
        var fldFound = il.Create(OpCodes.Nop);
        var fldFallback = il.Create(OpCodes.Nop);
        var writeElem = il.Create(OpCodes.Nop);
        var next = il.Create(OpCodes.Nop);
        var done = il.Create(OpCodes.Nop);
        var retNull = il.Create(OpCodes.Nop);

        // m = il2cpp_class_get_method_from_name(classPtr, "Invoke", managedParamCount)
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldstr, "Invoke");
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Call, mGetMethodByName);
        il.Emit(OpCodes.Stloc, vM);
        il.Emit(OpCodes.Ldloc, vM);
        il.Emit(OpCodes.Brtrue, mOk);
        Diag(il, "Invoke.m=NULL");
        il.Emit(OpCodes.Br, retNull);

        il.Append(mOk);
        il.Emit(OpCodes.Ldloc, vM);
        il.Emit(OpCodes.Call, mGetParamCount);
        il.Emit(OpCodes.Stloc, vN);

        // pInfoClass = GetIl2CppClass("mscorlib.dll", "System.Reflection", "ParameterInfo")
        il.Emit(OpCodes.Ldstr, "mscorlib.dll");
        il.Emit(OpCodes.Ldstr, "System.Reflection");
        il.Emit(OpCodes.Ldstr, "ParameterInfo");
        il.Emit(OpCodes.Call, mGetIl2CppClass);
        il.Emit(OpCodes.Stloc, vCls);
        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Brtrue, clsOk);
        Diag(il, "ParameterInfo.class=NULL");
        il.Emit(OpCodes.Br, retNull);

        // arr = il2cpp_array_new(pInfoClass, (ulong)n)
        il.Append(clsOk);
        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Ldloc, vN);
        il.Emit(OpCodes.Conv_U8);
        il.Emit(OpCodes.Call, mArrayNew);
        il.Emit(OpCodes.Stloc, vArr);
        il.Emit(OpCodes.Ldloc, vArr);
        il.Emit(OpCodes.Brtrue, arrOk);
        Diag(il, "arr=NULL");
        il.Emit(OpCodes.Br, retNull);

        // dataPtr = arr + 0x20 (Il2CppArray 64-bit header), i = 0
        il.Append(arrOk);
        il.Emit(OpCodes.Ldloc, vArr);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Ldc_I4, 0x20);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Stloc, vData);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Stloc, vI);

        il.Append(loop);
        il.Emit(OpCodes.Ldloc, vI);
        il.Emit(OpCodes.Ldloc, vN);
        il.Emit(OpCodes.Bge_Un, done);

        il.Emit(OpCodes.Ldloc, vM);
        il.Emit(OpCodes.Ldloc, vI);
        il.Emit(OpCodes.Call, mGetParam);
        il.Emit(OpCodes.Stloc, vPt);
        il.Emit(OpCodes.Ldloc, vPt);
        il.Emit(OpCodes.Brtrue, ptOk);
        Diag(il, "param=NULL");
        il.Emit(OpCodes.Br, next);
        il.Append(ptOk);

        il.Emit(OpCodes.Ldloc, vPt);
        il.Emit(OpCodes.Call, mTypeGetObject);
        il.Emit(OpCodes.Stloc, vTypeObj);
        il.Emit(OpCodes.Ldloc, vTypeObj);
        il.Emit(OpCodes.Brtrue, toOk);
        Diag(il, "typeObj=NULL");
        il.Emit(OpCodes.Br, next);
        il.Append(toOk);

        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Call, mObjectNew);
        il.Emit(OpCodes.Stloc, vPInfo);
        // [R252] R251 真机 [R246-DIAG] ClassImpl=NULL -> 数组元素全 null ->
        // ConvertDelegate IL_022f get_ParameterType() NRE。iOS 上
        // il2cpp_class_get_field_from_name 返回 0，改走 il2cpp_class_get_fields
        // 元数据遍历按名匹配(ClassImpl)，再用真实 field 偏移写入；仍拿不到则
        // 硬写 arm64 IL2CPP ParameterInfo 首引用字段偏移 0x18 兜底并打全诊断。
        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Ldstr, "ClassImpl");
        il.Emit(OpCodes.Call, mFieldFromName);
        il.Emit(OpCodes.Stloc, vField);
        il.Emit(OpCodes.Ldloc, vField);
        il.Emit(OpCodes.Brtrue, fldOk);
        Diag(il, "ClassImpl=NULL -> [R252] fields fallback");
        // 打真实类名与字段数，一次定死是类名错还是字段被 strip
        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Call, mClassName_);
        il.Emit(OpCodes.Stloc, vClsName);
        il.Emit(OpCodes.Ldloc, vClsName);
        il.Emit(OpCodes.Call, writeLine);
        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Call, mClassNumFields);
        il.Emit(OpCodes.Stloc, vNumFields);
        il.Emit(OpCodes.Ldloc, vNumFields);
        il.Emit(OpCodes.Box, tUInt32);
        il.Emit(OpCodes.Call, writeLineObj);
        // iter = 0; while ((f = il2cpp_class_get_fields(cls, ref iter)) != 0) ...
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Stloc, vIter);
        il.Append(fldLoop);
        il.Emit(OpCodes.Ldloc, vCls);
        il.Emit(OpCodes.Ldloca, vIter);
        il.Emit(OpCodes.Call, mClassGetFields);
        il.Emit(OpCodes.Stloc, vField2);
        il.Emit(OpCodes.Ldloc, vField2);
        il.Emit(OpCodes.Brfalse, fldFallback);
        il.Emit(OpCodes.Ldloc, vField2);
        il.Emit(OpCodes.Call, mFieldGetName_);
        il.Emit(OpCodes.Stloc, vFName);
        il.Emit(OpCodes.Ldloc, vFName);
        il.Emit(OpCodes.Ldstr, "ClassImpl");
        il.Emit(OpCodes.Call, mStrEq);
        il.Emit(OpCodes.Brtrue, fldFound);
        il.Emit(OpCodes.Br, fldLoop);

        il.Append(fldFound);
        il.Emit(OpCodes.Ldloc, vField2);
        il.Emit(OpCodes.Call, mFieldGetOffset);
        il.Emit(OpCodes.Stloc, vOff);
        il.Emit(OpCodes.Ldloc, vOff);
        il.Emit(OpCodes.Box, tUInt32);
        il.Emit(OpCodes.Call, writeLineObj);
        il.Emit(OpCodes.Ldloc, vField2);
        il.Emit(OpCodes.Ldloc, vPInfo);
        il.Emit(OpCodes.Ldloc, vTypeObj);
        il.Emit(OpCodes.Call, mFieldSetValueObject);
        il.Emit(OpCodes.Br, writeElem);

        il.Append(fldFallback);
        Diag(il, "[R252] fields=NULL -> direct write off=0x18");
        il.Emit(OpCodes.Ldloc, vPInfo);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Ldc_I4, 0x18);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Ldloc, vTypeObj);
        il.Emit(OpCodes.Stind_I);
        il.Emit(OpCodes.Br, writeElem);

        il.Append(fldOk);
        il.Emit(OpCodes.Ldloc, vField);
        il.Emit(OpCodes.Ldloc, vPInfo);
        il.Emit(OpCodes.Ldloc, vTypeObj);
        il.Emit(OpCodes.Call, mFieldSetValueObject);

        il.Append(writeElem);
        // *(IntPtr*)(dataPtr + (i << 3)) = pInfo
        il.Emit(OpCodes.Ldloc, vData);
        il.Emit(OpCodes.Ldloc, vI);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Ldc_I4_3);
        il.Emit(OpCodes.Shl);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Ldloc, vPInfo);
        il.Emit(OpCodes.Stind_I);

        il.Append(next);
        il.Emit(OpCodes.Ldloc, vI);
        il.Emit(OpCodes.Ldc_I4_1);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Stloc, vI);
        il.Emit(OpCodes.Br, loop);

        il.Append(done);
        il.Emit(OpCodes.Ldloc, vArr);
        il.Emit(OpCodes.Ret);
        il.Append(retNull);
        // [R248] 返回类型是 IntPtr(值类型/native int)，不能 ldnull(对象引用)：
        // mono JIT 校验器会在 ret 抛 InvalidProgramException(实测 IL_0176: ret)。
        // 纯 IL 压 native int 0，零跨程序集引用，与正常分支栈类型一致。
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Ret);

        ds.Methods.Add(helper);
        VerifyStack(helper.Body);
        return helper;
    }

    static int Main(string[] argv)
    {
        if (argv.Length < 1) { Console.Error.WriteLine("usage: patch_r246 <Il2CppInterop.Runtime.dll>"); return 2; }
        string path = argv[0];
        var asm = AssemblyDefinition.ReadAssembly(path,
            new ReaderParameters { ReadingMode = ReadingMode.Immediate, InMemory = true,
                                   AssemblyResolver = new DefaultAssemblyResolver() });
        mod = asm.MainModule;
        InitRefs();
        var ds = mod.GetTypes().First(t => t.FullName == "Il2CppInterop.Runtime.DelegateSupport");
        var cd = ds.Methods.First(m => m.Name == "ConvertDelegate" && m.HasBody);
        if (ds.Methods.Any(m => m.Name == "R246_BuildParameters"))
        {
            Console.WriteLine("[R246] 已补丁，跳过");
            asm.Dispose();
            return 0;
        }
        // 找 IL_01b8: callvirt Il2CppSystem.Reflection.MethodBase::GetParameters()
        var call = cd.Body.Instructions.FirstOrDefault(i => i.OpCode == OpCodes.Callvirt &&
            i.Operand is MethodReference mr && mr.Name == "GetParameters" &&
            mr.ReturnType.FullName.StartsWith("Il2CppInterop.Runtime.InteropTypes.Arrays.Il2CppReferenceArray"));
        if (call == null) throw new Exception("找不到 Il2CppSystem.Reflection.MethodBase::GetParameters 调用");
        retArrayType = ((MethodReference)call.Operand).ReturnType;

        var helper = BuildHelper(retArrayType);
        var gGet = new GenericInstanceMethod(poolGetGeneric);
        gGet.GenericArguments.Add(retArrayType);
        var il = cd.Body.GetILProcessor();
        var seq = new[] {
            il.Create(OpCodes.Ldloc_2),
            il.Create(OpCodes.Ldloc_1),
            il.Create(OpCodes.Ldlen),
            il.Create(OpCodes.Conv_I4),
            il.Create(OpCodes.Call, helper),
            il.Create(OpCodes.Call, gGet)
        };
        // 原 IL_01b7: ldloc.3 只为 callvirt 提供 this，替换后不再需要，须移除以免栈残留
        var prev = call.Previous;
        if (prev == null || prev.OpCode != OpCodes.Ldloc_3)
            throw new Exception("GetParameters 调用前不是 ldloc.3，拒绝补丁");
        var anchor = call;
        foreach (var x in seq) { il.InsertBefore(anchor, x); }
        il.Remove(prev);
        il.Remove(call);
        VerifyStack(cd.Body);
        s_patched++;

        var tmp = path + ".r246.tmp";
        asm.Write(tmp); asm.Dispose();
        File.Replace(tmp, path, null);
        Console.WriteLine($"[R246] √ ConvertDelegate 改用 metadata C API 构造 ParameterInfo[]，栈自检通过，汇总={s_patched}");
        return 0;
    }
}
