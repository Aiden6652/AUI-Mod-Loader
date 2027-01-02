// [R322] 加载期 Windows(D3D11) Shader → iOS(Metal) 精确变体转换（纯托管、零 Unity 依赖）
//
// R315/R318/R321 真机：平台标记与 BC3 纹理已修，但 24 个模组自定义 shader
// 只有 D3D11 DXBC blob（platform=4），iOS 报 "Desired shader compiler platform 14
// is not available in shader blob"，效果退化。
// 本转换器按 shader 名 + subprogram 索引查内嵌的 HLSLcc 精确 MSL 表，将
// Windows ShaderSubProgram (201806140 / D3D11) 重建为 iOS ShaderSubProgram
// (202012090 / Metal, 0xF00DCAFE 容器 + 明文 MSL)，逐项还原 channels/type，
// 保持与 PC 完全一致的绘制语义，且跨模组通用（按名匹配）。
// 零改 UnityFramework、零跳过、零回退映射冒充精确移植。
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace IceInEx
{
    internal sealed class ObjInfo322
    {
        public int EntryOff;   // 对象表 24 字节项起点（bundle 绝对偏移）
        public int RelStart;   // byteStart（相对 dataOffset）
        public int Size;
        public int TypeId;
        public int AbsStart(int fileStart, int dataOffset) { return fileStart + dataOffset + RelStart; }
    }

    internal sealed class ShaderObj322
    {
        public int FileStart;      // SerializedFile 在 bundle 中的绝对起点
        public int OldFileSize;
        public int ObjStart;       // Shader 对象在 bundle 中的绝对起点
        public int OldSize;
        public string Name;
        public int BlobCountOff;   // compressedBlob/Array 的 count 字段偏移（对象内相对）
        public int PlatformOff;    // platforms/Array 的 count 字段偏移
        public int OffsetsOff;     // offsets/Array/[]/Array 的 count 字段偏移
        public int CLenOff;        // compressedLengths/Array/[]/Array 的 count 字段偏移
        public int DLenOff;        // decompressedLengths/Array/[]/Array 的 count 字段偏移
        public List<int> GpuTypeOffs = new List<int>();
        public List<int> PassPlatformOffs = new List<int>();
        public byte[] NewData;
    }

    public static class UnityFSShaderConverter
    {
        public static Action<string> Log = delegate { };

        internal const int VERSION_IOS = 202012090;
        internal const int PLATFORM_IOS = 14;
        internal const int METAL_VS = 23;
        internal const int METAL_FS = 24;
        internal static readonly uint CODE_MAGIC = 0xF00DCAFE;

        // 真实 iOS 样本（Among Us iOS resources.assets）的 0xF00DCAFE 容器头 60 字节
        internal static readonly byte[] CodeHead = new byte[] {
            0xfe,0xca,0x0d,0xf0, 0x30,0x00,0x00,0x00, 0x06,0x00,0x00,0x00, 0x3c,0x00,0x00,0x00,
            0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
            0x00,0x00,0x00,0x00, 0x25,0x00,0x00,0x00, 0xff,0xff,0xff,0xff, 0x00,0x00,0x00,0x00,
            (byte)'x',(byte)'l',(byte)'a',(byte)'t',(byte)'M',(byte)'t',(byte)'l',(byte)'M',
            (byte)'a',(byte)'i',(byte)'n',0x00
        };

        // D3D11 vertex semantic -> Metal 紧凑 attribute 排名（与 HLSLcc [[attribute(n)]] 一致）
        private static readonly int[] SemOrder = { 0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12 };

        public static byte[] Convert(byte[] bundle)
        {
            if (bundle == null || bundle.Length < 80) return null;
            if (!(bundle[0] == 'U' && bundle[1] == 'n' && bundle[2] == 'i' && bundle[3] == 't' &&
                  bundle[4] == 'y' && bundle[5] == 'F' && bundle[6] == 'S' && bundle[7] == 0)) return null;
            int p = 12;
            p = UnityFSTextureConverter.SkipCstr(bundle, p);
            p = UnityFSTextureConverter.SkipCstr(bundle, p);
            if (p + 20 > bundle.Length) return null;
            long declaredSize = UnityFSTextureConverter.ReadI64BE(bundle, p); p += 8;
            int cbs = UnityFSTextureConverter.ReadI32BE(bundle, p); p += 4;
            int ubs = UnityFSTextureConverter.ReadI32BE(bundle, p); p += 4;
            int flags = UnityFSTextureConverter.ReadI32BE(bundle, p); p += 4;
            if (cbs <= 0 || ubs <= 0 || cbs > bundle.Length) return null;
            long bundleSize = (declaredSize > 0 && declaredSize <= bundle.Length) ? declaredSize : bundle.Length;
            int biStart = (p + 15) & ~15;
            if (biStart >= bundleSize || biStart + cbs > bundleSize) return null;
            int biOff = (flags & 0x80) != 0 ? (int)(bundleSize - cbs) : biStart;
            byte[] bi = UnityFSConverter.DecompressBlock(bundle, biOff, cbs, ubs, flags & 0x3F);
            if (bi == null || bi.Length < 30) return null;
            int q = 16;
            int nBlocks = UnityFSTextureConverter.ReadI32BE(bi, q); q += 4;
            if (nBlocks < 1 || nBlocks > 32) return null;
            for (int i = 0; i < nBlocks; i++)
            {
                if (q + 10 > bi.Length) return null;
                q += 10;
            }
            if (q + 4 > bi.Length) return null;
            int nDirs = UnityFSTextureConverter.ReadI32BE(bi, q); q += 4;
            if (nDirs < 0 || nDirs > 64) return null;
            FsDir[] dirs = new FsDir[nDirs];
            for (int i = 0; i < nDirs; i++)
            {
                if (q + 20 > bi.Length) return null;
                dirs[i].offset = UnityFSTextureConverter.ReadI64BE(bi, q); q += 8;
                dirs[i].size = UnityFSTextureConverter.ReadI64BE(bi, q); q += 8;
                dirs[i].flags = (uint)UnityFSTextureConverter.ReadI32BE(bi, q); q += 4;
                int e = UnityFSTextureConverter.IndexOfZero(bi, q, bi.Length);
                if (e < 0) return null;
                dirs[i].name = Encoding.UTF8.GetString(bi, q, e - q);
                q = e + 1;
            }
            int hdrLen = p;
            int biDest = (hdrLen + 15) & ~15;
            int dataStart = biDest + ubs;
            byte[] biOld = new byte[ubs];
            Buffer.BlockCopy(bi, 0, biOld, 0, ubs);
            if (dataStart <= 0 || dataStart >= bundle.Length) return null;
            var fixes = new List<ShaderObj322>();
            foreach (FsDir dir in dirs)
            {
                if (dir.name.EndsWith(".resS", StringComparison.OrdinalIgnoreCase) ||
                    dir.name.EndsWith(".resource", StringComparison.OrdinalIgnoreCase)) continue;
                if (dir.offset < 0 || dir.size < 64 || dir.offset + dir.size > bundle.Length - dataStart) continue;
                int fileStart = dataStart + (int)dir.offset;
                ParseShaderFile(bundle, fileStart, (int)dir.size, fixes);
            }
            if (fixes.Count == 0) return null;

            var byFileForSize = new Dictionary<int, List<ShaderObj322>>();
            foreach (ShaderObj322 f in fixes)
            {
                List<ShaderObj322> lst;
                if (!byFileForSize.TryGetValue(f.FileStart, out lst))
                { lst = new List<ShaderObj322>(); byFileForSize[f.FileStart] = lst; }
                lst.Add(f);
            }
            // 计算每个 dir 的新大小：按 8 字节对象对齐逐项重算 SerializedFile 数据区
            var deltas = new long[dirs.Length];
            for (int i = 0; i < dirs.Length; i++)
            {
                int srcStart = dataStart + (int)dirs[i].offset;
                List<ShaderObj322> fl;
                if (byFileForSize.TryGetValue(srcStart, out fl))
                {
                    long newSize = ComputeNewFileSize(bundle, srcStart, (int)dirs[i].size, fl);
                    if (newSize <= 0) return null;
                    deltas[i] = newSize - dirs[i].size;
                }
            }
            long newTotal = 0;
            FsDir[] newDirs = new FsDir[dirs.Length];
            for (int i = 0; i < dirs.Length; i++)
            {
                newDirs[i] = dirs[i];
                newDirs[i].offset = newTotal;
                newDirs[i].size = dirs[i].size + deltas[i];
                newTotal += newDirs[i].size;
            }
            byte[] biNew = UnityFSTextureConverter.BuildBlocksInfo(biOld, newTotal, newDirs);
            if (biNew == null) return null;
            int newDataStart = biDest + biNew.Length;
            long newSizeLong = (long)newDataStart + newTotal;
            if (newSizeLong > int.MaxValue) return null;

            byte[] outBuf = new byte[(int)newSizeLong];
            Buffer.BlockCopy(bundle, 0, outBuf, 0, hdrLen);
            UnityFSTextureConverter.WriteI64BE(outBuf, hdrLen - 20, newSizeLong);
            UnityFSTextureConverter.WriteI32BE(outBuf, hdrLen - 12, biNew.Length);
            UnityFSTextureConverter.WriteI32BE(outBuf, hdrLen - 8, biNew.Length);
            int newFlags = UnityFSTextureConverter.ReadI32BE(bundle, hdrLen - 4) & ~0x3F & ~0x80;
            UnityFSTextureConverter.WriteI32BE(outBuf, hdrLen - 4, newFlags);
            Buffer.BlockCopy(biNew, 0, outBuf, biDest, biNew.Length);

            // 逐 dir 拷贝数据；对含 shader 的 SerializedFile 按对象重建
            for (int i = 0; i < dirs.Length; i++)
            {
                int srcStart = dataStart + (int)dirs[i].offset;
                int dstStart = newDataStart + (int)newDirs[i].offset;
                List<ShaderObj322> fl;
                if (byFileForSize.TryGetValue(srcStart, out fl))
                {
                    if (!RebuildSerializedFile(bundle, srcStart, (int)dirs[i].size, outBuf, dstStart, fl))
                        return null;
                }
                else
                {
                    Buffer.BlockCopy(bundle, srcStart, outBuf, dstStart, (int)dirs[i].size);
                }
            }
            Log("[R322] Windows→iOS Metal shader 转换完成：shader=" + fixes.Count +
                "，bundle " + bundle.Length + "→" + outBuf.Length + " bytes");
            return outBuf;
        }

        // Unity 2020.3 SerializedFile 对象数据按 8 字节对齐，且对象表项按文件相对偏移 4 字节对齐
        private static long Align8(long v) { return (v + 7) & ~7L; }

        private static bool ParseSerializedHeader(byte[] d, int start, int size,
                                                  out int dataOffset, out int[] classIds,
                                                  out TTNode315[] roots, out List<ObjInfo322> objs)
        {
            dataOffset = 0; classIds = null; roots = null; objs = null;
            if (size < 64 || start + size > d.Length) return false;
            if (UnityFSTextureConverter.ReadI32BE(d, start + 8) != 22) return false;
            if (d[start + 16] != 0) return false;
            int metaSize = UnityFSTextureConverter.ReadI32BE(d, start + 20);
            long declared = UnityFSTextureConverter.ReadI64BE(d, start + 24);
            long doff = UnityFSTextureConverter.ReadI64BE(d, start + 32);
            if (declared != size || doff <= 0 || doff >= size) return false;
            if (metaSize <= 0 || start + 48 + metaSize > start + size) return false;

            int p = start + 48;
            int verEnd = UnityFSTextureConverter.IndexOfZero(d, p, Math.Min(start + size, p + 128));
            if (verEnd < 0) return false;
            p = verEnd + 1;
            if (p + 6 > start + size) return false;
            p += 4;
            bool enableTT = d[p++] != 0;
            int typeCount = UnityFSTextureConverter.ReadI32LE(d, p); p += 4;
            if (typeCount < 0 || typeCount > 512) return false;
            classIds = new int[typeCount];
            roots = new TTNode315[typeCount];
            for (int ti = 0; ti < typeCount; ti++)
            {
                if (p + 23 > start + size) return false;
                classIds[ti] = UnityFSTextureConverter.ReadI32LE(d, p);
                p += 23;
                if (enableTT)
                {
                    if (p + 8 > start + size) return false;
                    roots[ti] = UnityFSTextureConverter.ParseTypeTree(d, ref p, start + size);
                    if (roots[ti] == null) return false;
                    if (p + 4 > start + size) return false;
                    int depCount = UnityFSTextureConverter.ReadI32LE(d, p); p += 4;
                    if (depCount < 0 || depCount > 4096 || p + depCount * 4 > start + size) return false;
                    p += depCount * 4;
                }
            }
            if (p + 4 > start + size) return false;
            int objCount = UnityFSTextureConverter.ReadI32LE(d, p); p += 4;
            if (objCount < 0 || objCount > 200000) return false;
            objs = new List<ObjInfo322>(objCount);
            for (int oi = 0; oi < objCount; oi++)
            {
                p = start + UnityFSTextureConverter.Align4(p - start);
                if (p + 24 > start + size) return false;
                long rel = UnityFSTextureConverter.ReadI64LE(d, p + 8);
                int bsz = UnityFSTextureConverter.ReadI32LE(d, p + 16);
                int tid = UnityFSTextureConverter.ReadI32LE(d, p + 20);
                if (rel < 0 || rel > int.MaxValue || bsz < 0 || rel + bsz > size - doff || tid < 0 || tid >= typeCount)
                    return false;
                objs.Add(new ObjInfo322 { EntryOff = p, RelStart = (int)rel, Size = bsz, TypeId = tid });
                p += 24;
            }
            dataOffset = (int)doff;
            return true;
        }

        private static long ComputeObjectDataSize(List<ObjInfo322> objs, Dictionary<int, ShaderObj322> fixByAbs,
                                                  int fileStart, int dataOffset)
        {
            long cur = 0;
            for (int i = 0; i < objs.Count; i++)
            {
                ObjInfo322 o = objs[i];
                ShaderObj322 f;
                int sz = fixByAbs.TryGetValue(o.AbsStart(fileStart, dataOffset), out f) ? f.NewData.Length : o.Size;
                cur += sz;
                if (i + 1 < objs.Count) cur = Align8(cur);
            }
            return cur;
        }

        private static long ComputeNewFileSize(byte[] src, int srcStart, int srcSize, List<ShaderObj322> fixes)
        {
            int doff; int[] cids; TTNode315[] roots; List<ObjInfo322> objs;
            if (!ParseSerializedHeader(src, srcStart, srcSize, out doff, out cids, out roots, out objs)) return -1;
            var fixByAbs = new Dictionary<int, ShaderObj322>();
            foreach (ShaderObj322 f in fixes) fixByAbs[f.ObjStart] = f;
            return doff + ComputeObjectDataSize(objs, fixByAbs, srcStart, doff);
        }

        private static bool RebuildSerializedFile(byte[] src, int srcStart, int srcSize,
                                                  byte[] dst, int dstStart, List<ShaderObj322> fixes)
        {
            int doff; int[] cids; TTNode315[] roots; List<ObjInfo322> objs;
            if (!ParseSerializedHeader(src, srcStart, srcSize, out doff, out cids, out roots, out objs)) return false;
            var fixByAbs = new Dictionary<int, ShaderObj322>();
            foreach (ShaderObj322 f in fixes) fixByAbs[f.ObjStart] = f;
            long newDataSize = ComputeObjectDataSize(objs, fixByAbs, srcStart, doff);

            // 拷贝头部 + 元数据区（对象表 byteStart/size 在 dst 副本上就地重写）
            Buffer.BlockCopy(src, srcStart, dst, dstStart, doff);
            UnityFSTextureConverter.WriteI64BE(dst, dstStart + 24, doff + newDataSize);

            long cur = 0;
            for (int i = 0; i < objs.Count; i++)
            {
                ObjInfo322 o = objs[i];
                int absStart = o.AbsStart(srcStart, doff);
                ShaderObj322 f;
                if (fixByAbs.TryGetValue(absStart, out f))
                {
                    UnityFSTextureConverter.WriteI64LE(dst, o.EntryOff + 8, cur);
                    UnityFSTextureConverter.WriteI32LE(dst, o.EntryOff + 16, f.NewData.Length);
                    Buffer.BlockCopy(f.NewData, 0, dst, dstStart + doff + (int)cur, f.NewData.Length);
                    cur += f.NewData.Length;
                }
                else
                {
                    UnityFSTextureConverter.WriteI64LE(dst, o.EntryOff + 8, cur);
                    Buffer.BlockCopy(src, absStart, dst, dstStart + doff + (int)cur, o.Size);
                    cur += o.Size;
                }
                if (i + 1 < objs.Count) cur = Align8(cur);
            }
            return cur == newDataSize;
        }

        private static void ParseShaderFile(byte[] d, int start, int size, List<ShaderObj322> fixes)
        {
            int doff; int[] classIds; TTNode315[] roots; List<ObjInfo322> objs;
            if (!ParseSerializedHeader(d, start, size, out doff, out classIds, out roots, out objs)) return;
            foreach (ObjInfo322 o in objs)
            {
                if (classIds[o.TypeId] != 48) continue;
                int abs = o.AbsStart(start, doff);
                if (o.Size < 64 || roots[o.TypeId] == null) continue;
                ShaderObj322 f = BuildFix(roots[o.TypeId], d, abs, o.RelStart, o.Size,
                                          start, doff, abs);
                if (f != null) fixes.Add(f);
            }
        }

        private static ShaderObj322 BuildFix(TTNode315 root, byte[] d, int baseOff, int alignBase,
                                             int expectSize, int fileStart, int dataOffset, int objAbsStart)
        {
            var fields = new Dictionary<string, int>(StringComparer.Ordinal);
            var gpuTypes = new List<int>();
            var passPlatforms = new List<int>();
            int calc = WalkShaderTree(root, d, baseOff, alignBase, 0, "", fields, gpuTypes, passPlatforms);
            if (calc != expectSize) { Log("[R322-DIAG] walk mismatch calc=" + calc + " expect=" + expectSize); return null; }

            // 以下路径记录的都是对应 vector 的 count 字段偏移；数据从 count+4 开始
            int nameOff, blobCountOff, platCountOff, offCountOff, clenCountOff, dlenCountOff;
            if (!fields.TryGetValue("/m_ParsedForm/m_Name", out nameOff)) { Log("[R322-DIAG] no m_ParsedForm/m_Name"); return null; }
            if (!fields.TryGetValue("/compressedBlob/Array", out blobCountOff)) { Log("[R322-DIAG] no compressedBlob/Array"); return null; }
            if (!fields.TryGetValue("/platforms/Array", out platCountOff)) { Log("[R322-DIAG] no platforms/Array"); return null; }
            if (!fields.TryGetValue("/offsets/Array/[]/Array", out offCountOff)) { Log("[R322-DIAG] no offsets/Array/[]/Array"); return null; }
            if (!fields.TryGetValue("/compressedLengths/Array/[]/Array", out clenCountOff)) { Log("[R322-DIAG] no compressedLengths"); return null; }
            if (!fields.TryGetValue("/decompressedLengths/Array/[]/Array", out dlenCountOff)) { Log("[R322-DIAG] no decompressedLengths"); return null; }

            int nlen = UnityFSTextureConverter.ReadI32LE(d, baseOff + nameOff);
            if (nlen < 1 || nlen > 256 || nameOff + 4 + nlen > expectSize) return null;
            string name = Encoding.UTF8.GetString(d, baseOff + nameOff + 4, nlen);
            int blobLen = UnityFSTextureConverter.ReadI32LE(d, baseOff + blobCountOff);
            int platCount = UnityFSTextureConverter.ReadI32LE(d, baseOff + platCountOff);
            int offCount = UnityFSTextureConverter.ReadI32LE(d, baseOff + offCountOff);
            int clenCount = UnityFSTextureConverter.ReadI32LE(d, baseOff + clenCountOff);
            int dlenCount = UnityFSTextureConverter.ReadI32LE(d, baseOff + dlenCountOff);
            if (blobLen < 0 || blobLen > 8 * 1024 * 1024 || platCount != 1 ||
                offCount != 1 || clenCount != 1 || dlenCount != 1) return null;
            int oldPlatform = UnityFSTextureConverter.ReadI32LE(d, baseOff + platCountOff + 4);
            if (oldPlatform != 4) { Log("[R322-DIAG] platform=" + oldPlatform + " name=" + name); return null; }

            int blobData = blobCountOff + 4;
            if (blobData + blobLen > expectSize) return null;
            int offVal = UnityFSTextureConverter.ReadI32LE(d, baseOff + offCountOff + 4);
            int clen = UnityFSTextureConverter.ReadI32LE(d, baseOff + clenCountOff + 4);
            int dlen = UnityFSTextureConverter.ReadI32LE(d, baseOff + dlenCountOff + 4);
            if (offVal != 0 || clen <= 0 || clen > blobLen || dlen <= 0 || dlen > 64 * 1024 * 1024) return null;

            byte[] raw = Lz4Decompress(d, baseOff + blobData, clen, dlen);
            if (raw == null) { Log("[R322-DIAG] lz4 fail " + name); return null; }

            byte[] newBlob;
            try { newBlob = ConvertPlatformBlob(raw, name); }
            catch (Exception e) { Log("[R322] " + name + " 转换失败: " + e.Message); return null; }
            if (newBlob == null) { Log("[R322-DIAG] blob convert null " + name); return null; }
            // TypeTree 在 compressedBlob 之后按对象起点对齐（alignBase），
            // compressedBlob 的 byte 数组长度无需 4 字节补齐；尾部位置按同一对齐基准重算。
            int oldTail = UnityFSTextureConverter.AlignAbs(alignBase, blobData + blobLen);
            int newTail = UnityFSTextureConverter.AlignAbs(alignBase, blobData + newBlob.Length);
            int newSize = newTail + (expectSize - oldTail);
            if (newTail < 0 || oldTail > expectSize || newSize < 0 || newSize > 64 * 1024 * 1024) return null;
            byte[] nd = new byte[newSize];
            Buffer.BlockCopy(d, baseOff, nd, 0, blobData);
            Buffer.BlockCopy(newBlob, 0, nd, blobData, newBlob.Length);
            Buffer.BlockCopy(d, baseOff + oldTail, nd, newTail, expectSize - oldTail);

            // 修正定长字段（均为各 vector 的 count 字段或其值字段）
            UnityFSTextureConverter.WriteI32LE(nd, blobCountOff, newBlob.Length);
            UnityFSTextureConverter.WriteI32LE(nd, platCountOff + 4, PLATFORM_IOS);
            UnityFSTextureConverter.WriteI32LE(nd, offCountOff + 4, 0);
            UnityFSTextureConverter.WriteI32LE(nd, clenCountOff + 4, newBlob.Length);
            UnityFSTextureConverter.WriteI32LE(nd, dlenCountOff + 4, LastRawLength);
            foreach (int go in gpuTypes)
            {
                int gt = UnityFSTextureConverter.ReadI32LE(nd, go);
                int mt = gt <= 16 ? METAL_VS : (gt <= 18 ? METAL_FS : gt);
                UnityFSTextureConverter.WriteI32LE(nd, go, mt);
            }
            foreach (int po in passPlatforms)
                if (nd[po] == 4) nd[po] = PLATFORM_IOS;

            return new ShaderObj322 {
                FileStart = fileStart,
                OldFileSize = (int)(UnityFSTextureConverter.ReadI64BE(d, fileStart + 24)),
                ObjStart = objAbsStart,
                OldSize = expectSize,
                Name = name,
                BlobCountOff = blobCountOff, PlatformOff = platCountOff + 4,
                OffsetsOff = offCountOff + 4, CLenOff = clenCountOff + 4, DLenOff = dlenCountOff + 4,
                GpuTypeOffs = gpuTypes, PassPlatformOffs = passPlatforms,
                NewData = nd
            };
        }

        private static int WalkShaderTree(TTNode315 n, byte[] d, int baseOff, int alignBase, int pos, string path,
                                          Dictionary<string, int> fields, List<int> gpuTypes, List<int> passPlatforms)
        {
            int start = pos;
            string t = n.Type;
            if (t == "string")
            {
                int ln = UnityFSTextureConverter.ReadI32LE(d, baseOff + pos);
                if (ln < 0 || ln > 1 << 20) return -1;
                pos += 4 + ln;
                pos = UnityFSTextureConverter.AlignAbs(alignBase, pos);
            }
            else if (t == "Array" && n.Children.Count >= 2)
            {
                int count = UnityFSTextureConverter.ReadI32LE(d, baseOff + pos);
                pos += 4;
                if (count < 0 || count > 100000) return -1;
                TTNode315 elem = n.Children[1];
                int es = UnityFSTextureConverter.FixedSize(elem);
                if (es > 0) pos += count * es;
                else for (int i = 0; i < count; i++)
                    {
                        pos = WalkShaderTree(elem, d, baseOff, alignBase, pos, path + "/[]", fields, gpuTypes, passPlatforms);
                        if (pos < 0) return -1;
                    }
            }
            else if (n.Children.Count > 0)
            {
                foreach (TTNode315 c in n.Children)
                {
                    pos = WalkShaderTree(c, d, baseOff, alignBase, pos, path + "/" + c.Name, fields, gpuTypes, passPlatforms);
                    if (pos < 0) return -1;
                }
            }
            else pos += UnityFSTextureConverter.FixedSize(n);

            if (pos < 0) return -1;
            if (path.EndsWith("/m_GpuProgramType")) gpuTypes.Add(start);
            if (path.EndsWith("/m_Platforms/Array"))
            {
                int cnt = UnityFSTextureConverter.ReadI32LE(d, baseOff + start);
                if (cnt > 0 && cnt <= 64 && start + 4 + cnt <= expectLimit(d, baseOff))
                    for (int i = 0; i < cnt; i++)
                        if (d[baseOff + start + 4 + i] == 4) passPlatforms.Add(start + 4 + i);
            }
            if (path.Length > 0 && path[0] == '/') fields[path] = start;
            if ((n.Meta & 0x4000) != 0) pos = UnityFSTextureConverter.AlignAbs(alignBase, pos);
            return pos;
        }

        private static int expectLimit(byte[] d, int baseOff) { return d.Length - baseOff; }

        // 平台 blob: int32 count; {int32 off,len,seg}*count; subprograms...
        internal static byte[] ConvertPlatformBlob(byte[] raw, string shaderName)
        {
            int cnt = Read32(raw, 0);
            if (cnt <= 0 || cnt > 1024 || 4 + cnt * 12 > raw.Length) return null;
            var entries = new int[cnt * 3];
            for (int i = 0; i < cnt * 3; i++) entries[i] = Read32(raw, 4 + i * 4);
            var outSubs = new List<byte[]>(cnt);
            for (int i = 0; i < cnt; i++)
            {
                int off = entries[i * 3], len = entries[i * 3 + 1];
                if (off < 0 || len < 32 || off + len > raw.Length) return null;
                byte[] sub = ConvertSubprogram(raw, off, len, shaderName, i);
                if (sub == null) return null;
                outSubs.Add(sub);
            }
            int head = 4 + 12 * cnt;
            int total = head;
            foreach (byte[] s in outSubs) total += s.Length;
            byte[] blob = new byte[total];
            Write32(blob, 0, cnt);
            int pos = head;
            for (int i = 0; i < cnt; i++)
            {
                Write32(blob, 4 + i * 12, pos);
                Write32(blob, 4 + i * 12 + 4, outSubs[i].Length);
                Write32(blob, 4 + i * 12 + 8, 0);
                Buffer.BlockCopy(outSubs[i], 0, blob, pos, outSubs[i].Length);
                pos += outSubs[i].Length;
            }
            LastRawLength = blob.Length;
            return Lz4Compress(blob);
        }

        internal static int LastRawLength;

        // Windows ShaderSubProgram (201806140): version,type,stats[4],nKeywords,keywords[],
        // nLocalKeywords,localKeywords[], codeLen,code[], sourceMap,channels[], cbuffers[], bindings[]
        private static byte[] ConvertSubprogram(byte[] raw, int off, int len, string shaderName, int subIndex)
        {
            int p = off, end = off + len;
            int version = Read32(raw, p); p += 4;
            int winType = Read32(raw, p); p += 4;
            int[] stats = new int[4];
            for (int i = 0; i < 4; i++) { stats[i] = Read32(raw, p); p += 4; }
            int nkw = Read32(raw, p); p += 4;
            for (int i = 0; i < nkw; i++) p = SkipString(raw, p);
            if (version >= 201806140 && version < 202012090)
            {
                int nlkw = Read32(raw, p); p += 4;
                for (int i = 0; i < nlkw; i++) p = SkipString(raw, p);
            }
            int codeLen = Read32(raw, p); p += 4;
            p += (codeLen + 3) & ~3;
            int sourceMap = 0;
            if (version == 201806140) { sourceMap = Read32(raw, p); p += 4; }
            int nchan = Read32(raw, p); p += 4;
            var chans = new List<int[]>(nchan);
            for (int i = 0; i < nchan; i++)
            {
                int s = Read32(raw, p), t = Read32(raw, p + 4); p += 8;
                int rank = Array.IndexOf(SemOrder, t);
                if (rank < 0) return null; // 未知语义，绝不伪造
                chans.Add(new int[] { s, 13 + rank });
            }
            byte[] msl = ShaderMslData.Get(shaderName, subIndex);
            if (msl == null) return null;

            int mslLen = msl.Length;
            if (mslLen == 0 || msl[mslLen - 1] != 0) mslLen++;
            mslLen = (mslLen + 3) & ~3;
            int codeTotal = CodeHead.Length + mslLen;
            int outLen = 4 + 4 + 16 + 4 + 4 + ((codeTotal + 3) & ~3) + 4 + 4 + chans.Count * 8;
            byte[] o = new byte[outLen];
            int q = 0;
            int mt = winType <= 16 ? METAL_VS : (winType <= 18 ? METAL_FS : -1);
            if (mt < 0) return null;
            Write32(o, q, VERSION_IOS); q += 4;
            Write32(o, q, mt); q += 4;
            foreach (int s in stats) { Write32(o, q, s); q += 4; }
            Write32(o, q, 0); q += 4; // nKeywords
            Write32(o, q, codeTotal); q += 4;
            Buffer.BlockCopy(CodeHead, 0, o, q, CodeHead.Length); q += CodeHead.Length;
            Buffer.BlockCopy(msl, 0, o, q, Math.Min(msl.Length, mslLen)); q += mslLen;
            Write32(o, q, sourceMap); q += 4;
            Write32(o, q, chans.Count); q += 4;
            foreach (int[] c in chans)
            {
                Write32(o, q, c[0]); q += 4;
                Write32(o, q, c[1]); q += 4;
            }
            if (q != outLen) return null;
            return o;
        }

        private static int SkipString(byte[] d, int p)
        {
            int n = Read32(d, p); p += 4;
            if (n < 0 || n > 1 << 20) throw new FormatException("bad string len");
            p += n;
            return (p + 3) & ~3;
        }

        private static int Read32(byte[] d, int p)
        {
            return d[p] | (d[p + 1] << 8) | (d[p + 2] << 16) | (d[p + 3] << 24);
        }

        private static void Write32(byte[] d, int p, int v)
        {
            d[p] = (byte)v; d[p + 1] = (byte)(v >> 8); d[p + 2] = (byte)(v >> 16); d[p + 3] = (byte)(v >> 24);
        }

        private static byte[] Lz4Decompress(byte[] src, int off, int compSize, int expectSize)
        {
            byte[] dst = expectSize > 0 ? new byte[expectSize] : new byte[16 * 1024 * 1024];
            int ip = off, ipEnd = off + compSize, op = 0;
            while (ip < ipEnd)
            {
                int token = src[ip++];
                int lit = token >> 4;
                if (lit == 15) { int b; do { b = src[ip++]; lit += b; } while (b == 255); }
                if (op + lit > dst.Length) Array.Resize(ref dst, op + lit + 1024);
                Buffer.BlockCopy(src, ip, dst, op, lit); ip += lit; op += lit;
                if (ip >= ipEnd) break;
                int matchOff = src[ip] | (src[ip + 1] << 8); ip += 2;
                int matchLen = (token & 15) + 4;
                if ((token & 15) == 15) { int b; do { b = src[ip++]; matchLen += b; } while (b == 255); }
                int refPos = op - matchOff;
                if (refPos < 0 || op + matchLen > dst.Length) Array.Resize(ref dst, op + matchLen + 1024);
                for (int i = 0; i < matchLen; i++) dst[op + i] = dst[refPos + i];
                op += matchLen;
            }
            if (expectSize > 0 && op != expectSize) return null;
            if (expectSize < 0) Array.Resize(ref dst, op);
            return dst;
        }

        // 标准 LZ4 block 压缩（无 size 前缀），Unity LZ4 解压器直接识别
        private static byte[] Lz4Compress(byte[] src)
        {
            const int HASH_SIZE = 1 << 16;
            int[] table = new int[HASH_SIZE];
            for (int i = 0; i < HASH_SIZE; i++) table[i] = -1;
            var outBuf = new MemoryStream(src.Length + src.Length / 8 + 64);
            int ip = 0, anchor = 0;
            int Hash(int pos) { uint v = (uint)(src[pos] | (src[pos + 1] << 8) | (src[pos + 2] << 16) | (src[pos + 3] << 24)); return (int)((v * 2654435761u) >> 16); }
            while (ip + 12 <= src.Length)
            {
                int h = Hash(ip);
                int m = table[h];
                table[h] = ip;
                if (m < 0 || ip - m > 65535 || src[m] != src[ip] || src[m + 1] != src[ip + 1] ||
                    src[m + 2] != src[ip + 2] || src[m + 3] != src[ip + 3]) { ip++; continue; }
                int lit = ip - anchor;
                int ml = 4;
                // LZ4 block 末尾必须保留至少 5 字节字面量
                while (ip + ml < src.Length - 5 && src[m + ml] == src[ip + ml]) ml++;
                int token = (lit >= 15 ? 15 : lit) << 4 | (ml - 4 >= 15 ? 15 : ml - 4);
                outBuf.WriteByte((byte)token);
                if (lit >= 15) { int r = lit - 15; while (r >= 255) { outBuf.WriteByte(255); r -= 255; } outBuf.WriteByte((byte)r); }
                outBuf.Write(src, anchor, lit);
                int offset = ip - m;
                outBuf.WriteByte((byte)offset); outBuf.WriteByte((byte)(offset >> 8));
                int rem = ml - 4 - 15;
                if (ml - 4 >= 15) { while (rem >= 255) { outBuf.WriteByte(255); rem -= 255; } outBuf.WriteByte((byte)rem); }
                ip += ml;
                anchor = ip;
            }
            int lastLit = src.Length - anchor;
            outBuf.WriteByte((byte)((lastLit >= 15 ? 15 : lastLit) << 4));
            if (lastLit >= 15) { int r = lastLit - 15; while (r >= 255) { outBuf.WriteByte(255); r -= 255; } outBuf.WriteByte((byte)r); }
            outBuf.Write(src, anchor, lastLit);
            return outBuf.ToArray();
        }
    }
}
