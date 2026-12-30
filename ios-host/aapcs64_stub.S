/*
 * BepInEx6-iOS — AAPCS64 native -> managed trampoline bridge
 *
 * On iOS ARM64 the C ABI returns aggregates > 16 bytes through an indirect
 * result buffer whose address is passed in x8 (not as arg0 like x86-64 SysV),
 * and returns Homogeneous Floating-point Aggregates (HFA) in v0-v3.
 * Managed IL / reverse P/Invoke delegates cannot express x8 in their signature,
 * so Il2CppInterop's upstream GenerateNativeToManagedTrampoline must be backed
 * by a native bridge that captures x8 and normalises the return registers.
 *
 * Entry: x17 = aapcs64_stub_config_t* (set by the per-call stub emitted by
 *              BepInEx6IOS_CreateAapcs64Stub)
 *        x0-x7, v0-v7, x8 = original IL2CPP call arguments / sret
 *
 * The bridge preserves every argument register verbatim and calls
 * managed_entry (a void-returning reverse P/Invoke thunk) which writes its
 * result to the TLS sret pointer published by BepInEx6IOS_StubEnter.
 *
 * Stack frame (240 bytes, 16-byte aligned):
 *   [sp, #0..63]    x0-x7
 *   [sp, #64..191]  q0-q7
 *   [sp, #192]      caller x8
 *   [sp, #200]      x30 (lr)
 *   [sp, #208..223] 16-byte scratch return buffer
 *   [sp, #224..239] x19, x20
 */
.text
.align 2
.globl _BepInEx6IOS_Aapcs64Bridge
_BepInEx6IOS_Aapcs64Bridge:
    sub     sp, sp, #240
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     q0, q1, [sp, #64]
    stp     q2, q3, [sp, #96]
    stp     q4, q5, [sp, #128]
    stp     q6, q7, [sp, #160]
    stp     x8, x30, [sp, #192]
    stp     x19, x20, [sp, #224]

    mov     x19, x17
    ldr     w0, [x19, #8]
    ldr     w1, [x19, #12]
    add     x2, sp, #208
    ldr     x3, [sp, #192]
    bl      _BepInEx6IOS_StubEnter
    ldr     x20, [x19, #0]

    /* Restore the exact native argument registers before entering managed code. */
    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     q0, q1, [sp, #64]
    ldp     q2, q3, [sp, #96]
    ldp     q4, q5, [sp, #128]
    ldp     q6, q7, [sp, #160]
    ldr     x8, [sp, #192]
    blr     x20

    /* Save primitive return values before reading ret_class. */
    mov     x9, x0
    fmov    d10, d0
    ldr     w11, [x19, #8]
    cbz     w11, Lbepinex_primitive
    cmp     w11, #1
    b.eq    Lbepinex_exit                  /* SRET: caller's x8 already restored */

    cmp     w11, #2
    b.eq    Lbepinex_hfa_f32
    cmp     w11, #3
    b.eq    Lbepinex_hfa_f64
    cmp     w11, #4
    b.eq    Lbepinex_hfa_v128
    cmp     w11, #5
    b.eq    Lbepinex_int_pair
    b       Lbepinex_exit

Lbepinex_primitive:
    mov     x0, x9
    fmov    d0, d10
    b       Lbepinex_exit

Lbepinex_hfa_f32:
    ldr     s0, [sp, #208]
    ldr     s1, [sp, #212]
    ldr     s2, [sp, #216]
    ldr     s3, [sp, #220]
    b       Lbepinex_exit

Lbepinex_hfa_f64:
    ldr     d0, [sp, #208]
    ldr     d1, [sp, #216]
    b       Lbepinex_exit

Lbepinex_hfa_v128:
    ldr     q0, [sp, #208]
    b       Lbepinex_exit

Lbepinex_int_pair:
    ldr     x0, [sp, #208]
    ldr     x1, [sp, #216]

Lbepinex_exit:
    ldp     x19, x20, [sp, #224]
    ldr     x30, [sp, #200]
    add     sp, sp, #240
    ret
