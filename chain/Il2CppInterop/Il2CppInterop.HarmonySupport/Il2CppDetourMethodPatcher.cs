using System.IO;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.InteropServices;
using HarmonyLib;
using HarmonyLib.Public.Patching;
using Il2CppInterop.Common;
using Il2CppInterop.Runtime;
using Il2CppInterop.Runtime.Injection;
using Il2CppInterop.Runtime.InteropTypes;
using Il2CppInterop.Runtime.Runtime;
using Il2CppInterop.Runtime.Runtime.VersionSpecific.MethodInfo;
using Il2CppInterop.Runtime.Startup;
using Microsoft.Extensions.Logging;
using MonoMod.Cil;
using MonoMod.Utils;
using ValueType = Il2CppSystem.ValueType;
using Void = Il2CppSystem.Void;

namespace Il2CppInterop.HarmonySupport;

internal unsafe class Il2CppDetourMethodPatcher : MethodPatcher
{
    private static readonly MethodInfo IL2CPPToManagedStringMethodInfo
        = AccessTools.Method(typeof(IL2CPP),
            nameof(IL2CPP.Il2CppStringToManaged));

    private static readonly MethodInfo ManagedToIL2CPPStringMethodInfo
        = AccessTools.Method(typeof(IL2CPP),
            nameof(IL2CPP.ManagedStringToIl2Cpp));

    private static readonly MethodInfo ObjectBaseToPtrMethodInfo
        = AccessTools.Method(typeof(IL2CPP),
            nameof(IL2CPP.Il2CppObjectBaseToPtr));

    private static readonly MethodInfo ObjectBaseToPtrNotNullMethodInfo
        = AccessTools.Method(typeof(IL2CPP),
            nameof(IL2CPP.Il2CppObjectBaseToPtrNotNull));

    private static readonly MethodInfo ReportExceptionMethodInfo
        = AccessTools.Method(typeof(Il2CppDetourMethodPatcher), nameof(ReportException));

    // Map each value type to correctly sized store opcode to prevent memory overwrite
    // Special case: bool is byte in Il2Cpp
    private static readonly Dictionary<Type, OpCode> StIndOpcodes = new()
    {
        [typeof(byte)] = OpCodes.Stind_I1,
        [typeof(sbyte)] = OpCodes.Stind_I1,
        [typeof(bool)] = OpCodes.Stind_I1,
        [typeof(short)] = OpCodes.Stind_I2,
        [typeof(ushort)] = OpCodes.Stind_I2,
        [typeof(int)] = OpCodes.Stind_I4,
        [typeof(uint)] = OpCodes.Stind_I4,
        [typeof(long)] = OpCodes.Stind_I8,
        [typeof(ulong)] = OpCodes.Stind_I8,
        [typeof(float)] = OpCodes.Stind_R4,
        [typeof(double)] = OpCodes.Stind_R8
    };

    private static readonly List<object> DelegateCache = new();

    // AAPCS64 return classes shared with ios-host/aapcs64_stub.S
    private const int RetPrimitive = 0;
    private const int RetSret = 1;
    private const int RetHfaF32 = 2;
    private const int RetHfaF64 = 3;
    private const int RetHfaV128 = 4;
    private const int RetIntPair = 5;

    private static readonly bool IsIOSArm64 =
        RuntimeInformation.ProcessArchitecture == Architecture.Arm64 &&
        Directory.Exists("/System/Library/AccessibilityBundles");

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Aapcs64StubEntry();

    [DllImport("BepInEx6IOS", EntryPoint = "BepInEx6IOS_GetSret",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr GetAapcs64Sret();

    [DllImport("BepInEx6IOS", EntryPoint = "BepInEx6IOS_CreateAapcs64Stub",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr CreateAapcs64Stub(IntPtr managedEntry, int retClass, int retSize);

    private static readonly MethodInfo GetAapcs64SretMethodInfo =
        AccessTools.Method(typeof(Il2CppDetourMethodPatcher), nameof(GetAapcs64Sret));
    private INativeMethodInfoStruct modifiedNativeMethodInfo;

    private IDetour nativeDetour;

    private INativeMethodInfoStruct originalNativeMethodInfo;

    /// <summary>
    ///     Constructs a new instance of <see cref="MonoMod.RuntimeDetour.NativeDetour" /> method patcher.
    /// </summary>
    /// <param name="original"></param>
    public Il2CppDetourMethodPatcher(MethodBase original) : base(original) => Init();

    internal bool IsValid { get; private set; }

    private void Init()
    {
        try
        {
            var methodField = Il2CppInteropUtils.GetIl2CppMethodInfoPointerFieldForGeneratedMethod(Original);

            if (methodField == null)
            {
                var fieldInfoField =
                    Il2CppInteropUtils.GetIl2CppFieldInfoPointerFieldForGeneratedFieldAccessor(Original);

                if (fieldInfoField != null)
                {
                    throw new
                        Exception($"Method {Original.FullDescription()} is a field accessor, it can't be patched.");
                }

                // Generated method is probably unstripped, it can be safely handed to IL handler
                return;
            }

            // Get the native MethodInfo struct for the target method
            originalNativeMethodInfo =
                UnityVersionHandler.Wrap((Il2CppMethodInfo*)(IntPtr)methodField.GetValue(null));

            // Create a modified native MethodInfo struct, that will point towards the trampoline
            modifiedNativeMethodInfo = UnityVersionHandler.NewMethod();
            Buffer.MemoryCopy(originalNativeMethodInfo.Pointer.ToPointer(),
                modifiedNativeMethodInfo.Pointer.ToPointer(), UnityVersionHandler.MethodSize(),
                UnityVersionHandler.MethodSize());
            IsValid = true;
        }
        catch (Exception e)
        {
            Logger.Instance.LogWarning(
                "Failed to init IL2CPP patch backend for {Original}, using normal patch handlers: {ErrorMessage}",
                Original.FullDescription(), e.Message);
        }
    }

    /// <inheritdoc />
    public override DynamicMethodDefinition PrepareOriginal() => null;

    /// <inheritdoc />
    public override MethodBase DetourTo(MethodBase replacement)
    {
        // // Unpatch an existing detour if it exists
        if (nativeDetour != null)
        {
            // Point back to the original method before we unpatch
            modifiedNativeMethodInfo.MethodPointer = originalNativeMethodInfo.MethodPointer;
            nativeDetour.Dispose();
        }

        // Generate a new DMD of the modified unhollowed method, and apply harmony patches to it
        var copiedDmd = CopyOriginal();

        HarmonyManipulator.Manipulate(copiedDmd.OriginalMethod, copiedDmd.OriginalMethod.GetPatchInfo(),
            new ILContext(copiedDmd.Definition));

        // Generate the MethodInfo instances
        var managedHookedMethod = copiedDmd.Generate();
        if (IsIOSArm64)
        {
            // The AAPCS64 bridge installs the native detour inside the generator.
            GenerateNativeToManagedTrampolineAapcs64(managedHookedMethod);
            return managedHookedMethod;
        }
        var unmanagedTrampolineMethod = GenerateNativeToManagedTrampoline(managedHookedMethod).Generate();

        // Apply a detour from the unmanaged implementation to the patched harmony method
        var unmanagedDelegateType = DelegateTypeFactory.instance.CreateDelegateType(unmanagedTrampolineMethod,
            CallingConvention.Cdecl);

        var unmanagedDelegate = unmanagedTrampolineMethod.CreateDelegate(unmanagedDelegateType);
        DelegateCache.Add(unmanagedDelegate);

        nativeDetour =
            Il2CppInteropRuntime.Instance.DetourProvider.Create(originalNativeMethodInfo.MethodPointer, unmanagedDelegate);
        nativeDetour.Apply();
        modifiedNativeMethodInfo.MethodPointer = nativeDetour.OriginalTrampoline;

        // TODO: Add an ILHook for the original unhollowed method to go directly to managedHookedMethod
        // Right now it goes through three times as much interop conversion as it needs to, when being called from managed side
        return managedHookedMethod;
    }

    /// <inheritdoc />
    public override DynamicMethodDefinition CopyOriginal()
    {
        var dmd = new DynamicMethodDefinition(Original);
        dmd.Definition.Name = "UnhollowedWrapper_" + dmd.Definition.Name;
        var cursor = new ILCursor(new ILContext(dmd.Definition));


        // Remove il2cpp_object_get_virtual_method
        if (cursor.TryGotoNext(x => x.MatchLdarg(0),
                x => x.MatchCall(typeof(IL2CPP),
                    nameof(IL2CPP.Il2CppObjectBaseToPtr)),
                x => x.MatchLdsfld(out _),
                x => x.MatchCall(typeof(IL2CPP),
                    nameof(IL2CPP.il2cpp_object_get_virtual_method))))
        {
            cursor.RemoveRange(4);
        }
        else
        {
            cursor.Goto(0)
                .GotoNext(x =>
                    x.MatchLdsfld(Il2CppInteropUtils
                        .GetIl2CppMethodInfoPointerFieldForGeneratedMethod(Original)))
                .Remove();
        }

        // Replace original IL2CPPMethodInfo pointer with a modified one that points to the trampoline
        cursor
            .Emit(Mono.Cecil.Cil.OpCodes.Ldc_I8, modifiedNativeMethodInfo.Pointer.ToInt64())
            .Emit(Mono.Cecil.Cil.OpCodes.Conv_I);

        return dmd;
    }

    // Tries to guess whether a function needs a return buffer for the return struct, in all cases except win64 it's undefined behaviour
    private static bool IsReturnBufferNeeded(int size)
    {
        if (RuntimeInformation.IsOSPlatform(OSPlatform.Windows))
        {
            // https://learn.microsoft.com/en-us/cpp/build/x64-calling-convention?view=msvc-170#return-values
            return size != 1 && size != 4 && size != 8;
        }

        if (Environment.Is64BitProcess)
        {
            // x64 gcc and clang seem to use a return buffer for everything above 16 bytes
            return size > 16;
        }

        // Looks like on x32 gcc and clang return buffer is always used
        return true;
    }

    private DynamicMethodDefinition GenerateNativeToManagedTrampoline(MethodInfo targetManagedMethodInfo)
    {
        // AAPCS64 (iOS ARM64) passes the indirect result buffer in x8 and returns
        // HFA aggregates in v0-v3; the x86-64 upstream trampoline cannot express x8.
        if (IsIOSArm64)
            return GenerateNativeToManagedTrampolineAapcs64(targetManagedMethodInfo);

        // managedParams are the interop types used on the managed side
        // unmanagedParams are IntPtr references that are used by IL2CPP compiled assembly
        var paramStartIndex = 0;

        var managedReturnType = AccessTools.GetReturnedType(Original);
        var unmanagedReturnType = managedReturnType.NativeType();

        var returnSize = IntPtr.Size;

        var isReturnValueType = managedReturnType.IsSubclassOf(typeof(ValueType));
        if (isReturnValueType)
        {
            uint align = 0;
            returnSize = IL2CPP.il2cpp_class_value_size(Il2CppClassPointerStore.GetNativeClassPointer(managedReturnType), ref align);
        }

        var hasReturnBuffer = isReturnValueType && IsReturnBufferNeeded(returnSize);
        if (hasReturnBuffer)
        // C compilers seem to return large structs by allocating a return buffer on caller's side and passing it as the first parameter
        // TODO: Handle ARM
        // TODO: Check if this applies to values other than structs
        {
            unmanagedReturnType = typeof(IntPtr);
            paramStartIndex++;
        }

        if (!Original.IsStatic)
        {
            paramStartIndex++;
        }

        var managedParams = Original.GetParameters().Select(x => x.ParameterType).ToArray();
        var unmanagedParams =
            new Type[managedParams.Length + paramStartIndex +
                     1]; // +1 for methodInfo at the end

        if (hasReturnBuffer)
        // With GCC the return buffer seems to be the first param, same is likely with other compilers too
        {
            unmanagedParams[0] = typeof(IntPtr);
        }

        if (!Original.IsStatic)
        {
            unmanagedParams[paramStartIndex - 1] = typeof(IntPtr);
        }

        unmanagedParams[^1] = typeof(Il2CppMethodInfo*);
        Array.Copy(managedParams.Select(TrampolineHelpers.NativeType).ToArray(), 0,
            unmanagedParams, paramStartIndex, managedParams.Length);

        var dmd = new DynamicMethodDefinition("(il2cpp -> managed) " + Original.Name,
            unmanagedReturnType,
            unmanagedParams
        );

        var il = dmd.GetILGenerator();
        il.BeginExceptionBlock();

        // Declare a list of variables to dereference back to the original pointers.
        // This is required due to the needed interop type conversions, so we can't directly pass some addresses as byref types
        var indirectVariables = new LocalBuilder[managedParams.Length];

        if (!Original.IsStatic)
        {
            EmitConvertArgumentToManaged(il, paramStartIndex - 1, Original.DeclaringType, out _);
        }

        for (var i = 0; i < managedParams.Length; ++i)
        {
            EmitConvertArgumentToManaged(il, i + paramStartIndex, managedParams[i], out indirectVariables[i]);
        }

        // Run the managed method
        il.Emit(OpCodes.Call, targetManagedMethodInfo);

        // Store the managed return type temporarily (if there was one)
        LocalBuilder managedReturnVariable = null;
        if (managedReturnType != typeof(void))
        {
            managedReturnVariable = il.DeclareLocal(managedReturnType);
            il.Emit(OpCodes.Stloc, managedReturnVariable);
        }

        // Convert any managed byref values into their relevant IL2CPP types, and then store the values into their relevant dereferenced pointers
        for (var i = 0; i < managedParams.Length; ++i)
        {
            if (indirectVariables[i] == null)
            {
                continue;
            }

            il.Emit(OpCodes.Ldarg_S, i + paramStartIndex);
            il.Emit(OpCodes.Ldloc, indirectVariables[i]);
            var directType = managedParams[i].GetElementType();
            EmitConvertManagedTypeToIL2CPP(il, directType);
            il.Emit(StIndOpcodes.TryGetValue(directType, out var stindOpCodde) ? stindOpCodde : OpCodes.Stind_I);
        }

        // Handle any lingering exceptions
        il.BeginCatchBlock(typeof(Exception));
        il.Emit(OpCodes.Call, ReportExceptionMethodInfo);
        il.EndExceptionBlock();

        // Convert the return value back to an IL2CPP friendly type (if there was a return value), and then return
        if (managedReturnVariable != null)
        {
            if (hasReturnBuffer)
            {
                il.Emit(OpCodes.Ldarg_0);
                il.Emit(OpCodes.Ldloc, managedReturnVariable);
                il.Emit(OpCodes.Call, ObjectBaseToPtrNotNullMethodInfo);
                EmitUnbox(il);
                il.Emit(OpCodes.Ldc_I4, returnSize);
                il.Emit(OpCodes.Cpblk);

                // Return the same pointer to the return buffer
                il.Emit(OpCodes.Ldarg_0);
            }
            else
            {
                il.Emit(OpCodes.Ldloc, managedReturnVariable);
                EmitConvertManagedTypeToIL2CPP(il, managedReturnType);
            }
        }

        il.Emit(OpCodes.Ret);

        return dmd;
    }

    /// <summary>
    ///     Classify an IL2CPP value type under AAPCS64 (ARM IHI 0055B):
    ///     &gt;16 bytes -&gt; sret in x8; 1..4 homogeneous floats/doubles -&gt; HFA in v0-v3;
    ///     otherwise -&gt; 1 or 2 integer registers x0/x1.
    /// </summary>
    private static int ClassifyAapcs64Return(IntPtr classPtr, int valueSize)
    {
        if (valueSize > 16)
            return RetSret;

        var scalarSizes = new List<int>();
        var iter = IntPtr.Zero;
        IntPtr field;
        while ((field = IL2CPP.il2cpp_class_get_fields(classPtr, ref iter)) != IntPtr.Zero)
        {
            var fieldType = IL2CPP.il2cpp_field_get_type(field);
            string name = IL2CPP.il2cpp_type_get_name_(fieldType);
            int scalar = name == "System.Single" ? 4 : name == "System.Double" ? 8 : 0;
            if (scalar == 0)
                return RetIntPair;

            int offset = (int)IL2CPP.il2cpp_field_get_offset(field);
            if (offset != scalarSizes.Count * scalar)
                return RetIntPair; // padding or overlap: not an HFA
            scalarSizes.Add(scalar);
        }

        if (scalarSizes.Count is >= 1 and <= 4 && scalarSizes.All(s => s == scalarSizes[0]))
        {
            if (scalarSizes[0] == 4) return RetHfaF32;
            if (scalarSizes[0] == 8 && scalarSizes.Count <= 2) return RetHfaF64;
        }
        return RetIntPair;
    }

    /// <summary>
    ///     iOS ARM64 native-&gt;managed trampoline. The managed entry returns void for
    ///     value types and writes the result into the TLS sret buffer published by
    ///     the native AAPCS64 bridge (aapcs64_stub.S), which restores x8 / x0-x1 /
    ///     v0-v3 according to the calling convention before returning to IL2CPP.
    /// </summary>
    private DynamicMethodDefinition GenerateNativeToManagedTrampolineAapcs64(
        MethodInfo targetManagedMethodInfo)
    {
        var managedReturnType = AccessTools.GetReturnedType(Original);
        var isValueReturn = managedReturnType.IsSubclassOf(typeof(ValueType));
        int returnSize = IntPtr.Size;
        int retClass = RetPrimitive;
        if (isValueReturn)
        {
            var classPtr = Il2CppClassPointerStore.GetNativeClassPointer(managedReturnType);
            uint align = 0;
            returnSize = (int)IL2CPP.il2cpp_class_value_size(classPtr, ref align);
            retClass = ClassifyAapcs64Return(classPtr, returnSize);
        }

        int paramStartIndex = Original.IsStatic ? 0 : 1;
        var managedParams = Original.GetParameters().Select(x => x.ParameterType).ToArray();
        var unmanagedParams = new Type[managedParams.Length + paramStartIndex + 1];
        if (!Original.IsStatic)
            unmanagedParams[0] = typeof(IntPtr);
        unmanagedParams[^1] = typeof(Il2CppMethodInfo*);
        Array.Copy(managedParams.Select(TrampolineHelpers.NativeType).ToArray(), 0,
            unmanagedParams, paramStartIndex, managedParams.Length);

        var dmd = new DynamicMethodDefinition("(il2cpp -> managed/arm64) " + Original.Name,
            isValueReturn ? typeof(void) : managedReturnType.NativeType(), unmanagedParams);

        var il = dmd.GetILGenerator();
        il.BeginExceptionBlock();

        var indirectVariables = new LocalBuilder[managedParams.Length];
        if (!Original.IsStatic)
            EmitConvertArgumentToManaged(il, paramStartIndex - 1, Original.DeclaringType, out _);

        for (var i = 0; i < managedParams.Length; ++i)
            EmitConvertArgumentToManaged(il, i + paramStartIndex, managedParams[i], out indirectVariables[i]);

        il.Emit(OpCodes.Call, targetManagedMethodInfo);

        LocalBuilder managedReturnVariable = null;
        LocalBuilder succeeded = il.DeclareLocal(typeof(bool));
        if (managedReturnType != typeof(void))
        {
            managedReturnVariable = il.DeclareLocal(managedReturnType);
            il.Emit(OpCodes.Stloc, managedReturnVariable);
        }
        il.Emit(OpCodes.Ldc_I4_1);
        il.Emit(OpCodes.Stloc, succeeded);

        for (var i = 0; i < managedParams.Length; ++i)
        {
            if (indirectVariables[i] == null) continue;
            il.Emit(OpCodes.Ldarg_S, i + paramStartIndex);
            il.Emit(OpCodes.Ldloc, indirectVariables[i]);
            var directType = managedParams[i].GetElementType();
            EmitConvertManagedTypeToIL2CPP(il, directType);
            il.Emit(StIndOpcodes.TryGetValue(directType, out var stindOpcode) ? stindOpcode : OpCodes.Stind_I);
        }

        il.BeginCatchBlock(typeof(Exception));
        il.Emit(OpCodes.Call, ReportExceptionMethodInfo);
        il.Emit(OpCodes.Ldc_I4_0);
        il.Emit(OpCodes.Stloc, succeeded);
        il.EndExceptionBlock();

        if (managedReturnVariable != null)
        {
            var skip = il.DefineLabel();
            il.Emit(OpCodes.Ldloc, succeeded);
            il.Emit(OpCodes.Brfalse, skip);

            if (isValueReturn)
            {
                // TLS sret buffer: caller's x8 (large struct) or bridge scratch (HFA / <=16B).
                il.Emit(OpCodes.Call, GetAapcs64SretMethodInfo);
                il.Emit(OpCodes.Ldloc, managedReturnVariable);
                il.Emit(OpCodes.Call, ObjectBaseToPtrNotNullMethodInfo);
                EmitUnbox(il);
                il.Emit(OpCodes.Ldc_I4, returnSize);
                il.Emit(OpCodes.Cpblk);
            }
            else
            {
                il.Emit(OpCodes.Ldloc, managedReturnVariable);
                EmitConvertManagedTypeToIL2CPP(il, managedReturnType);
            }
            il.MarkLabel(skip);
        }

        il.Emit(OpCodes.Ret);

        var managedEntry = dmd.Generate().CreateDelegate(
            DelegateTypeFactory.instance.CreateDelegateType(typeof(void), unmanagedParams));
        DelegateCache.Add(managedEntry);

        IntPtr stub = CreateAapcs64Stub(Marshal.GetFunctionPointerForDelegate(managedEntry),
            retClass, returnSize);
        if (stub == IntPtr.Zero)
            throw new InvalidOperationException("iOS: failed to allocate AAPCS64 native trampoline bridge");

        var stubDelegate = Marshal.GetDelegateForFunctionPointer<Aapcs64StubEntry>(stub);
        DelegateCache.Add(stubDelegate);

        nativeDetour =
            Il2CppInteropRuntime.Instance.DetourProvider.Create(originalNativeMethodInfo.MethodPointer, stubDelegate);
        nativeDetour.Apply();
        modifiedNativeMethodInfo.MethodPointer = nativeDetour.OriginalTrampoline;

        return dmd;
    }

    private static void EmitUnbox(ILGenerator il)
    {
        il.Emit(OpCodes.Ldc_I4_2);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Sizeof, typeof(void*));
        il.Emit(OpCodes.Mul);
        il.Emit(OpCodes.Add);
    }

    private static void ReportException(Exception ex) =>
        Logger.Instance.LogError(ex, "During invoking native->managed trampoline");

    private static void EmitConvertManagedTypeToIL2CPP(ILGenerator il, Type returnType)
    {
        if (returnType == typeof(string))
        {
            il.Emit(OpCodes.Call, ManagedToIL2CPPStringMethodInfo);
        }
        else if (!returnType.IsValueType && returnType.IsSubclassOf(typeof(Il2CppObjectBase)))
        {
            il.Emit(OpCodes.Call, ObjectBaseToPtrMethodInfo);
        }
    }

    private static void EmitConvertArgumentToManaged(ILGenerator il,
        int argIndex,
        Type managedParamType,
        out LocalBuilder variable)
    {
        variable = null;

        bool needsBoxing = managedParamType.IsSubclassOf(typeof(ValueType));

        if (needsBoxing)
        {
            var classPtr = Il2CppClassPointerStore.GetNativeClassPointer(managedParamType);

            // il2cpp_value_box uses .NET boxing semantics which boxes Nullable<T> as just T,
            // losing the HasValue field. Manually box Nullable<T> to preserve full data.
            bool isNullable = managedParamType.IsGenericType &&
                managedParamType.GetGenericTypeDefinition().FullName == "Il2CppSystem.Nullable`1";

            if (isNullable)
            {
                uint align = 0;
                var valueSize = IL2CPP.il2cpp_class_value_size(classPtr, ref align);

                il.Emit(OpCodes.Ldc_I8, classPtr.ToInt64());
                il.Emit(OpCodes.Conv_I);
                il.Emit(OpCodes.Call, AccessTools.Method(typeof(IL2CPP), nameof(IL2CPP.il2cpp_object_new)));
                var objLocal = il.DeclareLocal(typeof(IntPtr));
                il.Emit(OpCodes.Stloc, objLocal);
                il.Emit(Environment.Is64BitProcess ? OpCodes.Ldarg : OpCodes.Ldarga_S, argIndex);
                il.Emit(OpCodes.Ldloc, objLocal);
                il.Emit(OpCodes.Call, AccessTools.Method(typeof(IL2CPP), nameof(IL2CPP.il2cpp_object_unbox)));
                il.Emit(OpCodes.Ldc_I4, (int)valueSize);
                il.Emit(OpCodes.Call, AccessTools.Method(typeof(Il2CppDetourMethodPatcher), nameof(CopyMemory)));
                il.Emit(OpCodes.Ldloc, objLocal);
            }
            else
            {
                // Box struct into object first before conversion
                il.Emit(OpCodes.Ldc_I8, classPtr.ToInt64());
                il.Emit(OpCodes.Conv_I);
                // On x64, struct is always a pointer but it is a non-pointer on x86
                // We don't handle byref structs on x86 yet but we're yet to encounter those
                il.Emit(Environment.Is64BitProcess ? OpCodes.Ldarg : OpCodes.Ldarga_S, argIndex);
                il.Emit(OpCodes.Call,
                    AccessTools.Method(typeof(IL2CPP),
                        nameof(IL2CPP.il2cpp_value_box)));
            }
        }
        else
        {
            il.Emit(OpCodes.Ldarg_S, argIndex);
        }

        if (managedParamType.IsValueType) // don't need to convert blittable types
        {
            return;
        }

        void EmitCreateIl2CppObject(Type originalType)
        {
            var endLabel = il.DefineLabel();
            var notNullLabel = il.DefineLabel();

            il.Emit(OpCodes.Dup);
            il.Emit(OpCodes.Brtrue_S, notNullLabel);

            il.Emit(OpCodes.Pop);
            il.Emit(OpCodes.Ldnull);
            il.Emit(OpCodes.Br_S, endLabel);

            il.MarkLabel(notNullLabel);
            il.Emit(OpCodes.Call, AccessTools.Method(typeof(Il2CppObjectPool), nameof(Il2CppObjectPool.Get)).MakeGenericMethod(originalType));

            il.MarkLabel(endLabel);
        }

        void HandleTypeConversion(Type originalType)
        {
            if (originalType == typeof(string))
            {
                il.Emit(OpCodes.Call, IL2CPPToManagedStringMethodInfo);
            }
            else if (originalType.IsSubclassOf(typeof(Il2CppObjectBase)))
            {
                EmitCreateIl2CppObject(originalType);
            }
        }

        if (managedParamType.IsByRef)
        {
            var directType = managedParamType.GetElementType();
            // blittable value type pointer, note that ref to boxed Il2CppSystem.ValueType wrapper is still not handled
            if (directType.IsValueType)
                return;

            // TODO: directType being Il2CppSystem.ValueType is not handled yet (but it's not that common in games). Implement when needed.

            variable = il.DeclareLocal(directType);

            il.Emit(OpCodes.Ldind_I);

            HandleTypeConversion(directType);

            il.Emit(OpCodes.Stloc, variable);
            il.Emit(OpCodes.Ldloca, variable);
        }
        else
        {
            HandleTypeConversion(managedParamType);
        }
    }

    private static void CopyMemory(IntPtr src, IntPtr dest, int size) =>
        Buffer.MemoryCopy(src.ToPointer(), dest.ToPointer(), size, size);
}
