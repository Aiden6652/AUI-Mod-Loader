using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using MonoMod.Utils;

namespace MonoMod.RuntimeDetour.Platforms {
#if !MONOMOD_INTERNAL
    public
#endif
    // iOS ARM64 native detour backend. Signed __TEXT_EXEC code pages are APRR
    // execute-only: CPU loads fault and mprotect(RWX) on a file-backed signed
    // page is rejected. All source reads go through vm_read, and all writes go
    // through the host's R200 signed-to-anonymous page conversion (no brk).
    unsafe class DetourNativeIOSPlatform : IDetourNativePlatform {
        private readonly DetourNativeARMPlatform Inner;
        private const int AArch64DetourSize = 4 + 4 + 8;

        public DetourNativeIOSPlatform(DetourNativeARMPlatform inner) {
            Inner = inner;
            Inner.ShouldFlushICache = false; // Flushed via sys_icache_invalidate in the host.
        }

        private const string Host = "BepInEx6IOS";

        [DllImport(Host, EntryPoint = "BepInEx6IOS_ReadCode", CallingConvention = CallingConvention.Cdecl)]
        private static extern int ReadCode(IntPtr src, byte[] dst, int size);

        [DllImport(Host, EntryPoint = "BepInEx6IOS_WriteTrampoline", CallingConvention = CallingConvention.Cdecl)]
        private static extern int WriteTrampoline(IntPtr dst, byte[] src, int size);

        [DllImport(Host, EntryPoint = "BepInEx6IOS_MakeWritable", CallingConvention = CallingConvention.Cdecl)]
        private static extern int MakeWritableNative(IntPtr addr, int size);

        [DllImport(Host, EntryPoint = "BepInEx6IOS_MakeExecutable", CallingConvention = CallingConvention.Cdecl)]
        private static extern int MakeExecutableNative(IntPtr addr, int size);

        [DllImport(Host, EntryPoint = "BepInEx6IOS_FlushICache", CallingConvention = CallingConvention.Cdecl)]
        private static extern void FlushICacheNative(IntPtr addr, int size);

        [DllImport("libSystem.dylib", EntryPoint = "mmap", CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr mmap(IntPtr addr, UIntPtr len, int prot, int flags, int fd, IntPtr offset);

        [DllImport("libSystem.dylib", EntryPoint = "munmap", CallingConvention = CallingConvention.Cdecl)]
        private static extern int munmap(IntPtr addr, UIntPtr len);

        [DllImport("libSystem.dylib", EntryPoint = "getpagesize", CallingConvention = CallingConvention.Cdecl)]
        private static extern int getpagesize();

        private const int PROT_READ = 0x1;
        private const int PROT_WRITE = 0x2;
        private const int MAP_PRIVATE = 0x0002;
        private const int MAP_ANON = 0x1000;
        private const int MAP_JIT = 0x0800;

        private static int PageSize => getpagesize();

        public NativeDetourData Create(IntPtr from, IntPtr to, byte? type) {
            return Inner.Create(from, to, type);
        }

        public void Free(NativeDetourData detour) {
            Inner.Free(detour);
        }

        public void Copy(IntPtr src, IntPtr dst, byte type) {
            int size = DetourSize(type);
            byte[] buf = new byte[size];
            if (ReadCode(src, buf, size) != 0)
                throw new InvalidOperationException($"iOS vm_read failed at 0x{src.ToInt64():X16}");
            if (WriteTrampoline(dst, buf, size) != 0)
                throw new InvalidOperationException($"iOS trampoline write failed at 0x{dst.ToInt64():X16}");
        }

        public void MakeWritable(IntPtr src, uint size) {
            if (MakeWritableNative(src, (int)size) != 0)
                throw new InvalidOperationException($"iOS MakeWritable failed at 0x{src.ToInt64():X16}");
        }

        public void MakeExecutable(IntPtr src, uint size) {
            if (MakeExecutableNative(src, (int)size) != 0)
                throw new InvalidOperationException($"iOS MakeExecutable failed at 0x{src.ToInt64():X16}");
        }

        public void MakeReadWriteExecutable(IntPtr src, uint size) {
            MakeWritable(src, size);
        }

        public void FlushICache(IntPtr src, uint size) {
            FlushICacheNative(src, (int)size);
        }

        public void Apply(NativeDetourData detour) {
            if ((DetourType)detour.Type != DetourType.AArch64)
                throw new NotSupportedException($"iOS detour requires AArch64, got {detour.Type}");

            // LDR X15, #8 ; BR X15 ; <target>
            byte[] patch = new byte[AArch64DetourSize] {
                0x4F, 0x00, 0x00, 0x58,
                0xE0, 0x01, 0x1F, 0xD6,
                0, 0, 0, 0, 0, 0, 0, 0
            };
            ulong target = unchecked((ulong)detour.Target.ToInt64());
            for (int i = 0; i < 8; i++)
                patch[8 + i] = (byte)(target >> (i * 8));

            if (WriteTrampoline(detour.Method, patch, patch.Length) != 0)
                throw new InvalidOperationException($"iOS detour apply failed at 0x{detour.Method.ToInt64():X16}");
        }

        private static readonly Dictionary<IntPtr, UIntPtr> Allocations = new Dictionary<IntPtr, UIntPtr>();

        public IntPtr MemAlloc(uint size) {
            int ps = PageSize;
            UIntPtr len = (UIntPtr)(((size + (uint)ps - 1) / (uint)ps) * (uint)ps);
            IntPtr p = mmap(IntPtr.Zero, len, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, IntPtr.Zero);
            if (p == new IntPtr(-1)) return IntPtr.Zero;
            lock (Allocations) Allocations[p] = len;
            return p;
        }

        public void MemFree(IntPtr ptr) {
            if (ptr == IntPtr.Zero || ptr == new IntPtr(-1)) return;
            UIntPtr len;
            lock (Allocations) {
                if (!Allocations.TryGetValue(ptr, out len))
                    len = (UIntPtr)PageSize;
                else
                    Allocations.Remove(ptr);
            }
            munmap(ptr, len);
        }

        private static int DetourSize(byte type) {
            switch ((DetourType)type) {
                case DetourType.AArch64: return AArch64DetourSize;
                case DetourType.AArch32:
                case DetourType.AArch32BX: return 8;
                case DetourType.ThumbBX: return 12;
                default: return 8;
            }
        }

        private enum DetourType : byte {
            Thumb,
            ThumbBX,
            AArch32,
            AArch32BX,
            AArch64
        }
    }
}
