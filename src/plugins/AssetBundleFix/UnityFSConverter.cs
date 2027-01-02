// [R302] UnityFS 加载期平台标记转换器（纯托管、零 BepInEx 依赖，可独立自测）
//
// 只把 SerializedFile 头的 m_TargetPlatform 从 5(StandaloneWindows) 改成 9(iOS)，
// 并重打包为未压缩 UnityFS；不修改任何 Shader / 纹理 / 脚本内容。
using System;
using System.IO;
using System.Text;
using SevenZip.Compression.LZMA;

namespace IceInEx
{
    internal struct FsBlock
    {
        public int uncompressedSize;
        public int compressedSize;
        public int flags;
    }

    internal struct FsDir
    {
        public long offset;
        public long size;
        public uint flags;
        public string name;
    }

    public static class UnityFSConverter
    {
        private const int PLATFORM_WINDOWS = 5;
        private const int PLATFORM_IOS = 9;
        private const int MAX_UNCOMPRESSED = 1024 * 1024 * 1024; // 1 GiB 保护

        public static Action<string> Log = delegate { };

        public static byte[] Convert(byte[] d)
        {
            if (d == null || d.Length < 80) return null;
            if (!(d[0] == 'U' && d[1] == 'n' && d[2] == 'i' && d[3] == 't' &&
                  d[4] == 'y' && d[5] == 'F' && d[6] == 'S' && d[7] == 0)) return null;

            int p = 12; // signature(8) + version(4)
            p = SkipCstr(d, p);
            p = SkipCstr(d, p);
            if (p + 20 > d.Length) return null;
            long declaredSize = ReadI64BE(d, p); p += 8;
            int cbs = ReadI32BE(d, p); p += 4;
            int ubs = ReadI32BE(d, p); p += 4;
            int flags = ReadI32BE(d, p); p += 4;
            if (cbs <= 0 || ubs <= 0 || cbs > d.Length) return null;
            long bundleSize = (declaredSize > 0 && declaredSize <= d.Length) ? declaredSize : d.Length;
            int biStart = (p + 15) & ~15;
            if (biStart >= bundleSize || biStart + cbs > bundleSize) return null;

            int biOff = (flags & 0x80) != 0 ? (int)(bundleSize - cbs) : biStart;
            byte[] bi = DecompressBlock(d, biOff, cbs, ubs, flags & 0x3F);
            if (bi == null || bi.Length < 30) return null;

            int q = 16; // uncompressedDataHash(16)
            int nBlocks = ReadI32BE(bi, q); q += 4;
            if (nBlocks < 1 || nBlocks > 32) return null;
            FsBlock[] blocks = new FsBlock[nBlocks];
            for (int i = 0; i < nBlocks; i++)
            {
                if (q + 10 > bi.Length) return null;
                // UnityFS v7 BlockInfo = (uncompressedSize u32, compressedSize u32, flags u16) 大端
                blocks[i].uncompressedSize = (int)ReadU32BE(bi, q);
                blocks[i].compressedSize = (int)ReadU32BE(bi, q + 4);
                blocks[i].flags = ReadU16BE(bi, q + 8);
                q += 10;
                if (blocks[i].uncompressedSize <= 0 || blocks[i].compressedSize <= 0) return null;
            }
            if (q + 4 > bi.Length) return null;
            int nDirs = ReadI32BE(bi, q); q += 4;
            if (nDirs < 0 || nDirs > 64) return null;
            FsDir[] dirs = new FsDir[nDirs];
            for (int i = 0; i < nDirs; i++)
            {
                if (q + 20 > bi.Length) return null;
                dirs[i].offset = ReadI64BE(bi, q); q += 8;
                dirs[i].size = ReadI64BE(bi, q); q += 8;
                dirs[i].flags = ReadU32BE(bi, q); q += 4;
                int e = IndexOfZero(bi, q);
                if (e < 0) return null;
                dirs[i].name = Encoding.UTF8.GetString(bi, q, e - q);
                q = e + 1;
            }

            long totalUncomp = 0;
            foreach (FsBlock b in blocks) totalUncomp += b.uncompressedSize;
            if (totalUncomp <= 0 || totalUncomp > MAX_UNCOMPRESSED) return null;

            // 只读首块前 4 KiB 判断是否需要转换；已是 iOS 的 bundle 直接原样透传。
            int probeOff = biStart + cbs;
            FsBlock b0 = blocks[0];
            byte[] probe = ProbeFirstBlock(d, probeOff, b0.compressedSize,
                b0.uncompressedSize, b0.flags & 0x3F);
            if (probe == null || !NeedsPlatformFix(probe, dirs)) return null;

            byte[] biNew = BuildUncompressedBlocksInfo(bi, totalUncomp, dirs);
            int newFlags = flags & ~0x3F & ~0x80; // 清压缩类型位 + BlocksInfoAtTheEnd
            int hdrLen = p;
            int biDest = (hdrLen + 15) & ~15; // UnityFS v7 blocksInfo 必须 16 字节对齐
            int dataStart = biDest + biNew.Length; // 数据块紧跟 blocksInfo，不再对齐
            long newSizeLong = (long)dataStart + totalUncomp;
            if (newSizeLong > int.MaxValue) return null;
            int newSize = (int)newSizeLong;

            byte[] outBuf = new byte[newSize];
            Buffer.BlockCopy(d, 0, outBuf, 0, hdrLen);
            WriteI64BE(outBuf, hdrLen - 20, newSize);
            WriteI32BE(outBuf, hdrLen - 12, biNew.Length);
            WriteI32BE(outBuf, hdrLen - 8, biNew.Length);
            WriteI32BE(outBuf, hdrLen - 4, newFlags);
            Buffer.BlockCopy(biNew, 0, outBuf, biDest, biNew.Length);

            int srcData = biStart + cbs;
            int dstData = dataStart;
            foreach (FsBlock b in blocks)
            {
                if (srcData + b.compressedSize > bundleSize) return null;
                if ((b.flags & 0x3F) == 1)
                {
                    // Unity LZMA1：5 字节 props+dictSize + 裸 LZMA 流（无 EOS / 无 8 字节 outSize）
                    if (!LzmaDecodeInto(d, srcData, b.compressedSize, b.uncompressedSize,
                                        outBuf, dstData)) return null;
                }
                else
                {
                    byte[] chunk = DecompressBlock(d, srcData, b.compressedSize,
                                                   b.uncompressedSize, b.flags & 0x3F);
                    if (chunk == null) return null;
                    Buffer.BlockCopy(chunk, 0, outBuf, dstData, chunk.Length);
                }
                srcData += b.compressedSize;
                dstData += b.uncompressedSize;
            }

            int patched = PatchPlatforms(outBuf, dataStart, dirs);
            if (patched <= 0)
            {
                Log("[R302] 未发现 Windows SerializedFile，保持原 bundle");
                return null;
            }
            // [R315] 平台标记改完后再把 iOS 不支持的 BC3/DXT5 纹理转成 RGBA32，
            // 失败则保留 R302 的平台转换结果，零退化。
            UnityFSTextureConverter.Log = Log;
            byte[] texFixed = UnityFSTextureConverter.Convert(outBuf, dataStart, dirs, biNew);
            byte[] shaderFixed = UnityFSShaderConverter.Convert(texFixed != null ? texFixed : outBuf);
            if (shaderFixed != null) return shaderFixed;
            if (texFixed != null) return texFixed;
            Log("[R302] 转换完成 UnityFS: " + d.Length + " -> " + outBuf.Length +
                " blocks=" + nBlocks + " dirs=" + nDirs + " patched=" + patched);
            return outBuf;
        }

        private static byte[] ProbeFirstBlock(byte[] d, int off, int compSize, int uncompSize, int compFlag)
        {
            int want = Math.Min(uncompSize, 4096);
            if (compFlag == 1)
            {
                byte[] small = new byte[want];
                return LzmaDecodeInto(d, off, compSize, want, small, 0) ? small : null;
            }
            return DecompressBlock(d, off, compSize, want, compFlag);
        }

        private static bool NeedsPlatformFix(byte[] probe, FsDir[] dirs)
        {
            foreach (FsDir dir in dirs)
            {
                if (dir.offset != 0) continue;
                int p = FindUnityVersionEnd(probe, 0, Math.Min(probe.Length, 256));
                if (p < 0) continue;
                int platOff = p + 1;
                if (platOff + 4 > probe.Length) continue;
                if (ReadI32LE(probe, platOff) == PLATFORM_WINDOWS) return true;
            }
            return false;
        }

        private static int PatchPlatforms(byte[] buf, int baseOff, FsDir[] dirs)
        {
            int patched = 0;
            foreach (FsDir dir in dirs)
            {
                if (dir.offset < 0 || dir.size < 64) continue;
                if (dir.offset + dir.size > buf.Length - baseOff) continue;
                int s = baseOff + (int)dir.offset;
                int limit = Math.Min(s + (int)Math.Min(dir.size, 256), buf.Length - 4);
                int p = FindUnityVersionEnd(buf, s, limit);
                if (p < 0) continue;
                int platOff = p + 1;
                if (platOff + 4 > limit) continue;
                int plat = ReadI32LE(buf, platOff);
                if (plat == PLATFORM_WINDOWS)
                {
                    WriteI32LE(buf, platOff, PLATFORM_IOS);
                    patched++;
                    Log("[R302] " + dir.name + " m_TargetPlatform: 5(StandaloneWindows) -> 9(iOS) @ " + platOff);
                }
                else if (plat != PLATFORM_IOS)
                {
                    Log("[R302] " + dir.name + " platform=" + plat + "（非 5，保持）");
                }
            }
            return patched;
        }

        // 在 SerializedFile 头前 256 字节找 "X.Y.Z..." + '\0'，其后 4 字节即 m_TargetPlatform。
        private static int FindUnityVersionEnd(byte[] b, int start, int limit)
        {
            for (int i = start + 6; i < limit; i++)
            {
                if (b[i] != 0) continue;
                int len = 0;
                for (int k = i - 1; k >= start; k--)
                {
                    byte c = b[k];
                    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '.' || c == '-') len++;
                    else break;
                }
                if (len < 5) continue;
                int dots = 0;
                for (int k = i - len; k < i; k++) if (b[k] == '.') dots++;
                if (dots >= 2) return i;
            }
            return -1;
        }

        private static byte[] BuildUncompressedBlocksInfo(byte[] oldBi, long totalUncomp, FsDir[] dirs)
        {
            using (var ms = new MemoryStream())
            {
                byte[] hash = new byte[16];
                Buffer.BlockCopy(oldBi, 0, hash, 0, 16);
                ms.Write(hash, 0, 16);
                WriteI32BE(ms, 1);
                WriteU32BE(ms, (uint)totalUncomp);
                WriteU32BE(ms, (uint)totalUncomp);
                WriteU16BE(ms, 0); // CompressionFlags.NONE
                WriteI32BE(ms, dirs.Length);
                foreach (FsDir dir in dirs)
                {
                    WriteI64BE(ms, dir.offset);
                    WriteI64BE(ms, dir.size);
                    WriteU32BE(ms, dir.flags);
                    byte[] name = Encoding.UTF8.GetBytes(dir.name);
                    ms.Write(name, 0, name.Length);
                    ms.WriteByte(0);
                }
                return ms.ToArray();
            }
        }

        internal static byte[] DecompressBlock(byte[] src, int off, int compSize, int uncompSize, int compFlag)
        {
            if (compSize <= 0 || uncompSize < 0 || off < 0 || off + compSize > src.Length) return null;
            if (uncompSize == 0) return new byte[0];
            if (compFlag == 0) return Slice(src, off, compSize);
            if (compFlag == 2 || compFlag == 3) return Lz4Decompress(src, off, compSize, uncompSize);
            return null;
        }

        private static byte[] Slice(byte[] src, int off, int len)
        {
            byte[] r = new byte[len];
            Buffer.BlockCopy(src, off, r, 0, len);
            return r;
        }

        private static byte[] Lz4Decompress(byte[] src, int off, int compSize, int uncompSize)
        {
            byte[] dst = new byte[uncompSize];
            int ip = off, ipEnd = off + compSize, op = 0;
            while (ip < ipEnd)
            {
                int token = src[ip++];
                int lit = token >> 4;
                if (lit == 15)
                {
                    byte b;
                    do { if (ip >= ipEnd) return null; b = src[ip++]; lit += b; } while (b == 255);
                }
                if (ip + lit > ipEnd || op + lit > uncompSize) return null;
                Buffer.BlockCopy(src, ip, dst, op, lit);
                ip += lit; op += lit;
                if (ip >= ipEnd) break;
                if (ip + 2 > ipEnd) return null;
                int matchOff = src[ip] | (src[ip + 1] << 8);
                ip += 2;
                int matchLen = (token & 0x0F) + 4;
                if ((token & 0x0F) == 15)
                {
                    byte b;
                    do { if (ip >= ipEnd) return null; b = src[ip++]; matchLen += b; } while (b == 255);
                }
                int matchPos = op - matchOff;
                if (matchOff <= 0 || matchPos < 0 || op + matchLen > uncompSize) return null;
                for (int k = 0; k < matchLen; k++) dst[op++] = dst[matchPos + k];
            }
            return op == uncompSize ? dst : null;
        }

        private static bool LzmaDecodeInto(byte[] src, int off, int compSize, int outSize,
                                           byte[] dst, int dstOff)
        {
            try
            {
                if (compSize <= 5) return false;
                var dec = new SevenZip.Compression.LZMA.Decoder();
                byte[] props = new byte[5];
                Buffer.BlockCopy(src, off, props, 0, 5);
                dec.SetDecoderProperties(props);
                bool ok;
                using (var inp = new MemoryStream(src, off + 5, compSize - 5, false))
                using (var outp = new FixedBufferStream(dst, dstOff, outSize))
                {
                    dec.Code(inp, outp, compSize - 5, outSize, null);
                    ok = (outp.Written == outSize);
                }
                return ok;
            }
            catch (Exception e)
            {
                Log("[R302] LZMA 解码失败: " + e.Message);
                return false;
            }
        }

        private sealed class FixedBufferStream : Stream
        {
            private readonly byte[] _buf;
            private readonly int _start;
            private int _pos;
            private readonly int _end;
            public FixedBufferStream(byte[] buf, int off, int len)
            {
                _buf = buf; _start = off; _pos = off; _end = off + len;
                if (_end > buf.Length) throw new ArgumentOutOfRangeException("len");
            }
            public int Written { get { return _pos - _start; } }
            public override void Write(byte[] b, int o, int c)
            {
                // 7-Zip OutWindow 按内部块 flush，probe 只要求前 N 字节时可能多吐一点，
                // 超出目标区间的部分直接丢弃即可（绝不越界写内存）。
                if (_pos >= _end) return;
                int n = Math.Min(c, _end - _pos);
                Buffer.BlockCopy(b, o, _buf, _pos, n);
                _pos += n;
            }
            public override void WriteByte(byte v)
            {
                if (_pos >= _end) return;
                _buf[_pos++] = v;
            }
            public override bool CanWrite { get { return true; } }
            public override bool CanRead { get { return false; } }
            public override bool CanSeek { get { return false; } }
            public override long Length { get { return _end; } }
            public override long Position
            {
                get { return _pos; }
                set { throw new NotSupportedException(); }
            }
            public override void Flush() { }
            public override int Read(byte[] b, int o, int c) { throw new NotSupportedException(); }
            public override long Seek(long o, SeekOrigin s) { throw new NotSupportedException(); }
            public override void SetLength(long v) { throw new NotSupportedException(); }
        }

        private static int SkipCstr(byte[] d, int p)
        {
            while (p < d.Length && d[p] != 0) p++;
            return p + 1;
        }
        private static int IndexOfZero(byte[] d, int p)
        {
            while (p < d.Length && d[p] != 0) p++;
            return p < d.Length ? p : -1;
        }
        private static int ReadU16BE(byte[] d, int p) { return (d[p] << 8) | d[p + 1]; }
        private static int ReadI32BE(byte[] d, int p)
        {
            return (d[p] << 24) | (d[p + 1] << 16) | (d[p + 2] << 8) | d[p + 3];
        }
        private static uint ReadU32BE(byte[] d, int p) { return (uint)ReadI32BE(d, p); }
        private static long ReadI64BE(byte[] d, int p)
        {
            return ((long)ReadU32BE(d, p) << 32) | ReadU32BE(d, p + 4);
        }
        private static int ReadI32LE(byte[] d, int p)
        {
            return d[p] | (d[p + 1] << 8) | (d[p + 2] << 16) | (d[p + 3] << 24);
        }
        private static void WriteI32LE(byte[] d, int p, int v)
        {
            d[p] = (byte)v; d[p + 1] = (byte)(v >> 8);
            d[p + 2] = (byte)(v >> 16); d[p + 3] = (byte)(v >> 24);
        }
        private static void WriteI32BE(Stream s, int v)
        {
            s.WriteByte((byte)(v >> 24)); s.WriteByte((byte)(v >> 16));
            s.WriteByte((byte)(v >> 8)); s.WriteByte((byte)v);
        }
        private static void WriteU32BE(Stream s, uint v) { WriteI32BE(s, (int)v); }
        private static void WriteU16BE(Stream s, int v)
        {
            s.WriteByte((byte)(v >> 8)); s.WriteByte((byte)v);
        }
        private static void WriteI64BE(Stream s, long v)
        {
            WriteU32BE(s, (uint)(v >> 32)); WriteU32BE(s, (uint)v);
        }
        private static void WriteI64BE(byte[] d, int p, long v)
        {
            WriteU32BE(d, p, (uint)(v >> 32)); WriteU32BE(d, p + 4, (uint)v);
        }
        private static void WriteI32BE(byte[] d, int p, int v)
        {
            d[p] = (byte)(v >> 24); d[p + 1] = (byte)(v >> 16);
            d[p + 2] = (byte)(v >> 8); d[p + 3] = (byte)v;
        }
        private static void WriteU32BE(byte[] d, int p, uint v) { WriteI32BE(d, p, (int)v); }
    }
}
