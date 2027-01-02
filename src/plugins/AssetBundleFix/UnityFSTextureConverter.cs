// [R315] 加载期 BC3/DXT5 → RGBA32 纹理转换（纯托管、零 Unity 依赖）
//
// 真机 R312：平台标记改 9(iOS) 后成功进主界面，但 128 张 Windows 版
// m_TextureFormat=12 (RGBA Compressed DXT5|BC3 UNorm) 贴图在 iOS 全部报
// "Failed to decompress"44 次，大图黑屏、大部分资源加载失败。
// iOS UnityFramework 不含 BC3 解码器，必须在加载期把纹理转成 iOS 支持的 RGBA32(4)。
//
// 做法（零改 UnityFramework / 零改 IPA / 零改模组文件 / 与 PC 视觉一致）：
//   1. 仅处理已由 R302 解包为单块未压缩数据的 UnityFS；
//   2. 解析各 SerializedFile 的 TypeTree + 对象表，定位 Texture2D 的
//      m_TextureFormat / m_CompleteImageSize / m_StreamData.offset|size 字节偏移；
//   3. 128 张 BC3 纹理实测全部为流式（m_StreamData 指向 .resS，mipCount=1），
//      因此只改定长字段、不改任何对象大小/偏移/TypeTree：
//      m_TextureFormat 12→4，m_CompleteImageSize→w*h*4，
//      在 .resS 末尾追加逐块标准 BC3 解码得到的 RGBA32 字节并更新 offset/size；
//   4. 重建 UnityFS 头与 blocksInfo（单块未压缩，dirs 新 offset/size）。
//   非 BC3 / 非 UnityFS / 类型树或尺寸校验不符 → 原样透传，零副作用。
using System;
using System.Collections.Generic;
using System.Text;

namespace IceInEx
{
    internal sealed class TTNode315
    {
        public string Type = "";
        public string Name = "";
        public int Level, ByteSize, Meta;
        public List<TTNode315> Children = new List<TTNode315>();
    }

    internal sealed class TexFix315
    {
        public int FileStart;
        public int FormatOff, CompleteOff, WidthOff, HeightOff, OffsetOff, SizeOff;
        public int Width, Height;
        public long StreamOffset;
        public int StreamSize;
    }

    public static class UnityFSTextureConverter
    {
        public static Action<string> Log = delegate { };
        private const int FMT_DXT5 = 12;
        private const int FMT_RGBA32 = 4;

        internal static readonly Dictionary<string, int> FixedSizes = new Dictionary<string, int> {
            {"bool",1},{"SInt8",1},{"UInt8",1},{"char",1},{"short",2},{"SInt16",2},
            {"unsigned short",2},{"UInt16",2},{"int",4},{"SInt32",4},{"unsigned int",4},
            {"UInt32",4},{"float",4},{"Type*",4},{"long long",8},{"SInt64",8},
            {"unsigned long long",8},{"UInt64",8},{"double",8},{"FileSize",8}
        };

        internal static readonly System.Collections.Generic.Dictionary<int, string> CommonStrings =
            new System.Collections.Generic.Dictionary<int, string> {
            {0, "AABB"}, {5, "AnimationClip"}, {19, "AnimationCurve"},
            {34, "AnimationState"}, {49, "Array"}, {55, "Base"},
            {60, "BitField"}, {69, "bitset"}, {76, "bool"},
            {81, "char"}, {86, "ColorRGBA"}, {96, "Component"},
            {106, "data"}, {111, "deque"}, {117, "double"},
            {124, "dynamic_array"}, {138, "FastPropertyName"}, {155, "first"},
            {161, "float"}, {167, "Font"}, {172, "GameObject"},
            {183, "Generic Mono"}, {196, "GradientNEW"}, {208, "GUID"},
            {213, "GUIStyle"}, {222, "int"}, {226, "list"},
            {231, "long long"}, {241, "map"}, {245, "Matrix4x4f"},
            {256, "MdFour"}, {263, "MonoBehaviour"}, {277, "MonoScript"},
            {288, "m_ByteSize"}, {299, "m_Curve"}, {307, "m_EditorClassIdentifier"},
            {331, "m_EditorHideFlags"}, {349, "m_Enabled"}, {359, "m_ExtensionPtr"},
            {374, "m_GameObject"}, {387, "m_Index"}, {395, "m_IsArray"},
            {405, "m_IsStatic"}, {416, "m_MetaFlag"}, {427, "m_Name"},
            {434, "m_ObjectHideFlags"}, {452, "m_PrefabInternal"}, {469, "m_PrefabParentObject"},
            {490, "m_Script"}, {499, "m_StaticEditorFlags"}, {519, "m_Type"},
            {526, "m_Version"}, {536, "Object"}, {543, "pair"},
            {548, "PPtr<Component>"}, {564, "PPtr<GameObject>"}, {581, "PPtr<Material>"},
            {596, "PPtr<MonoBehaviour>"}, {616, "PPtr<MonoScript>"}, {633, "PPtr<Object>"},
            {646, "PPtr<Prefab>"}, {659, "PPtr<Sprite>"}, {672, "PPtr<TextAsset>"},
            {688, "PPtr<Texture>"}, {702, "PPtr<Texture2D>"}, {718, "PPtr<Transform>"},
            {734, "Prefab"}, {741, "Quaternionf"}, {753, "Rectf"},
            {759, "RectInt"}, {767, "RectOffset"}, {778, "second"},
            {785, "set"}, {789, "short"}, {795, "size"},
            {800, "SInt16"}, {807, "SInt32"}, {814, "SInt64"},
            {821, "SInt8"}, {827, "staticvector"}, {840, "string"},
            {847, "TextAsset"}, {857, "TextMesh"}, {866, "Texture"},
            {874, "Texture2D"}, {884, "Transform"}, {894, "TypelessData"},
            {907, "UInt16"}, {914, "UInt32"}, {921, "UInt64"},
            {928, "UInt8"}, {934, "unsigned int"}, {947, "unsigned long long"},
            {966, "unsigned short"}, {981, "vector"}, {988, "Vector2f"},
            {997, "Vector3f"}, {1006, "Vector4f"}, {1015, "m_ScriptingClassIdentifier"},
            {1042, "Gradient"}, {1051, "Type*"}, {1057, "int2_storage"},
            {1070, "int3_storage"}, {1083, "BoundsInt"}, {1093, "m_CorrespondingSourceObject"},
            {1121, "m_PrefabInstance"}, {1138, "m_PrefabAsset"}, {1152, "FileSize"},
            {1161, "Hash128"}, {1169, "RenderingLayerMask"}, {1188, "fixed_array"},
            {1200, "EntityId"}, {1209, "LoadableObjectId"}, {1226, "LoadableSceneId"}
        };

        // bundle：R302 产出的 UnityFS（单块未压缩），dataStart：数据区起点，
        // dirs：目录项（offset 相对 dataStart），biNew：R302 已构造的未压缩 blocksInfo
        internal static byte[] Convert(byte[] bundle, int dataStart, FsDir[] dirs, byte[] biOld)
        {
            if (bundle == null || dirs == null || dataStart <= 0 || dataStart >= bundle.Length) return null;
            int resIdx = -1;
            for (int i = 0; i < dirs.Length; i++)
                if (dirs[i].name.EndsWith(".resS", StringComparison.OrdinalIgnoreCase)) { resIdx = i; break; }
            if (resIdx < 0) return null;
            FsDir resDir = dirs[resIdx];
            if (resDir.offset < 0 || resDir.size <= 0 ||
                resDir.offset + resDir.size > bundle.Length - dataStart) return null;
            int resStart = dataStart + (int)resDir.offset;
            int resSize = (int)resDir.size;

            List<TexFix315> fixes = new List<TexFix315>();
            foreach (FsDir dir in dirs)
            {
                if (dir.name.EndsWith(".resS", StringComparison.OrdinalIgnoreCase) ||
                    dir.name.EndsWith(".resource", StringComparison.OrdinalIgnoreCase)) continue;
                if (dir.offset < 0 || dir.size < 64 || dir.offset + dir.size > bundle.Length - dataStart) continue;
                int fileStart = dataStart + (int)dir.offset;
                ParseSerializedFile(bundle, fileStart, (int)dir.size, fixes);
            }
            if (fixes.Count == 0) return null;

            // 逐项校验：BC3、单级 mip、流式数据全部落在 .resS 内
            long addTotal = 0;
            foreach (TexFix315 t in fixes)
            {
                if (t.Width <= 0 || t.Height <= 0 || t.StreamSize <= 0) return null;
                long expect = (long)((t.Width + 3) / 4) * ((t.Height + 3) / 4) * 16;
                if (t.StreamSize != expect) return null;
                if (t.StreamOffset < 0 || t.StreamOffset + t.StreamSize > resSize) return null;
                addTotal += (long)t.Width * t.Height * 4;
            }
            if (addTotal <= 0 || resSize + addTotal > int.MaxValue - 67108864) return null;

            // [R317] 直接一次分配最终 outBuf 并在其上解码/回写，
            // 省掉原 newRes(约 348MB) 中间数组，显著降低 iOS 峰值内存。
            // 精确还原原头长度：12 + 两条 cstr + 20 字节 size/cbs/ubs/flags
            int hdrLen = 12;
            hdrLen = SkipCstr(bundle, hdrLen);
            hdrLen = SkipCstr(bundle, hdrLen);
            hdrLen += 20;
            int biDest = (hdrLen + 15) & ~15;
            if (biOld == null || biOld.Length < 16) return null;

            int newResLen = resSize + (int)addTotal;
            long newTotal = 0;
            FsDir[] newDirs = new FsDir[dirs.Length];
            for (int i = 0; i < dirs.Length; i++)
            {
                newDirs[i] = dirs[i];
                newDirs[i].offset = newTotal;
                newDirs[i].size = (i == resIdx) ? newResLen : dirs[i].size;
                newTotal += newDirs[i].size;
            }
            byte[] biNew = BuildBlocksInfo(biOld, newTotal, newDirs);
            if (biNew == null) return null;
            int newDataStart = biDest + biNew.Length;
            long newSizeLong = (long)newDataStart + newTotal;
            if (newSizeLong > int.MaxValue) return null;

            byte[] outBuf = new byte[(int)newSizeLong];
            Buffer.BlockCopy(bundle, 0, outBuf, 0, hdrLen);
            WriteI64BE(outBuf, hdrLen - 20, newSizeLong);
            WriteI32BE(outBuf, hdrLen - 12, biNew.Length);
            WriteI32BE(outBuf, hdrLen - 8, biNew.Length);
            int flags = ReadI32BE(bundle, hdrLen - 4) & ~0x3F & ~0x80;
            WriteI32BE(outBuf, hdrLen - 4, flags);
            Buffer.BlockCopy(biNew, 0, outBuf, biDest, biNew.Length);

            // 先拷齐非 resS 目录（SerializedFile 副本落在 outBuf），再拷原 resS
            for (int i = 0; i < dirs.Length; i++)
            {
                if (i == resIdx) continue;
                Buffer.BlockCopy(bundle, dataStart + (int)dirs[i].offset, outBuf,
                                 newDataStart + (int)newDirs[i].offset, (int)dirs[i].size);
            }
            int resDst = newDataStart + (int)newDirs[resIdx].offset;
            Buffer.BlockCopy(bundle, resStart, outBuf, resDst, resSize);

            // 逐纹理解码到 resS 尾部，并在 outBuf 的 SerializedFile 副本就地回写定长字段
            int append = resSize;
            foreach (TexFix315 t in fixes)
            {
                int rgbaLen = t.Width * t.Height * 4;
                if (!DecodeBC3(bundle, resStart + (int)t.StreamOffset,
                               outBuf, resDst + append, t.Width, t.Height)) return null;
                int b = t.FileStart;
                WriteI32LE(outBuf, b + t.FormatOff, FMT_RGBA32);
                WriteI32LE(outBuf, b + t.CompleteOff, rgbaLen);
                WriteI64LE(outBuf, b + t.OffsetOff, append);
                WriteI32LE(outBuf, b + t.SizeOff, rgbaLen);
                append += rgbaLen;
            }
            Log("[R315] BC3→RGBA32 转换完成：纹理=" + fixes.Count + "，resS " +
                resSize + "→" + newResLen + " bytes，bundle " + bundle.Length + "→" + outBuf.Length);
            return outBuf;
        }

        internal static byte[] BuildBlocksInfo(byte[] oldBi, long totalUncomp, FsDir[] dirs)
        {
            using (var ms = new System.IO.MemoryStream())
            {
                ms.Write(oldBi, 0, 16); // uncompressedDataHash 原样保留
                WriteI32BE(ms, 1);
                WriteU32BE(ms, (uint)totalUncomp);
                WriteU32BE(ms, (uint)totalUncomp);
                WriteU16BE(ms, 0);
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

        internal static void ParseSerializedFile(byte[] d, int start, int size, List<TexFix315> fixes)
        {
            if (size < 64 || start + size > d.Length) return;
            if (ReadI32BE(d, start + 8) != 22) return;
            if (d[start + 16] != 0) return;
            int metaSize = ReadI32BE(d, start + 20);
            long declared = ReadI64BE(d, start + 24);
            long dataOffset = ReadI64BE(d, start + 32);
            if (declared != size || dataOffset <= 0 || dataOffset >= size) return;
            if (metaSize <= 0 || start + 48 + metaSize > start + size) return;

            int p = start + 48;
            int verEnd = IndexOfZero(d, p, Math.Min(start + size, p + 128));
            if (verEnd < 0) return;
            p = verEnd + 1;
            if (p + 6 > start + size) return;
            p += 4;                                         // m_TargetPlatform
            bool enableTT = d[p++] != 0;
            int typeCount = ReadI32LE(d, p); p += 4;
            if (typeCount < 0 || typeCount > 512) return;
            int[] classIds = new int[typeCount];
            TTNode315[] roots = new TTNode315[typeCount];
            for (int ti = 0; ti < typeCount; ti++)
            {
                if (p + 23 > start + size) return;
                classIds[ti] = ReadI32LE(d, p);
                p += 23;                                    // classId(4)+stripped(1)+scriptIdx(2)+hash(16)
                if (enableTT)
                {
                    if (p + 8 > start + size) return;
                    roots[ti] = ParseTypeTree(d, ref p, start + size);
                    if (roots[ti] == null) return;
                    if (p + 4 > start + size) return;
                    int depCount = ReadI32LE(d, p); p += 4;
                    if (depCount < 0 || depCount > 4096 || p + depCount * 4 > start + size)
                    return;
                    p += depCount * 4;
                }
            }
            if (p + 4 > start + size) return;
            int objCount = ReadI32LE(d, p); p += 4;
            if (objCount < 0 || objCount > 200000) return;
            for (int oi = 0; oi < objCount; oi++)
            {
                // 对齐按 SerializedFile 内相对偏移（与 UnityPy align_stream 一致）
                p = start + Align4(p - start);
                if (p + 24 > start + size) return;
                p += 8;                                     // pathId
                long byteStart = ReadI64LE(d, p) + dataOffset; p += 8;
                int byteSize = ReadI32LE(d, p); p += 4;
                int typeId = ReadI32LE(d, p); p += 4;
                if (typeId < 0 || typeId >= typeCount || classIds[typeId] != 28) continue;
               
                if (byteStart < 0 || byteSize < 64 || byteStart + byteSize > size) continue;
                if (!enableTT || roots[typeId] == null) continue;
                TexFix315 t = ReadTexFields(roots[typeId], d, start + (int)byteStart, (int)byteStart, byteSize);
                if (t != null)
                {
                    t.FileStart = start + (int)byteStart;
                    if (t.Width > 0 && t.Height > 0 && t.StreamSize > 0) fixes.Add(t);
                }
            }
        }

        internal static TexFix315 ReadTexFields(TTNode315 root, byte[] d, int baseOff, int alignBase, int expectSize)
        {
            var fields = new Dictionary<string, int>();
            int calc = WalkTree(root, d, baseOff, alignBase, 0, "", fields);
            if (calc != expectSize) return null;
            int wOff, hOff, cOff, fOff, oOff, sOff;
            if (!fields.TryGetValue("/m_Width", out wOff) ||
                !fields.TryGetValue("/m_Height", out hOff) ||
                !fields.TryGetValue("/m_CompleteImageSize", out cOff) ||
                !fields.TryGetValue("/m_TextureFormat", out fOff) ||
                !fields.TryGetValue("/m_StreamData/offset", out oOff) ||
                !fields.TryGetValue("/m_StreamData/size", out sOff))
                return null;
            int format = ReadI32LE(d, baseOff + fOff);
            if (format != FMT_DXT5) return null;
            return new TexFix315 {
                WidthOff = wOff, HeightOff = hOff, CompleteOff = cOff, FormatOff = fOff,
                OffsetOff = oOff, SizeOff = sOff,
                Width = ReadI32LE(d, baseOff + wOff),
                Height = ReadI32LE(d, baseOff + hOff),
                StreamOffset = ReadI64LE(d, baseOff + oOff),
                StreamSize = ReadI32LE(d, baseOff + sOff)
            };
        }

        internal static int WalkTree(TTNode315 n, byte[] d, int baseOff, int alignBase, int pos, string path,
                                    Dictionary<string, int> fields)
        {
            int start = pos;
            string t = n.Type;
            if (t == "string")
            {
                int ln = ReadI32LE(d, baseOff + pos);
                pos += 4 + Math.Max(ln, 0);
                pos = AlignAbs(alignBase, pos);
            }
            else if (t == "TypelessData")
            {
                int ln = ReadI32LE(d, baseOff + pos);
                pos += 4 + Math.Max(ln, 0);
            }
            else if (t == "Array" && n.Children.Count >= 2)
            {
                int count = ReadI32LE(d, baseOff + pos);
                pos += 4;
                if (count < 0 || count > 100000) return pos;
                TTNode315 elem = n.Children[1];
                int es = FixedSize(elem);
                if (es > 0) pos += count * es;
                else for (int i = 0; i < count; i++) pos = WalkTree(elem, d, baseOff, alignBase, pos, path + "/[]", fields);
            }
            else if (n.Children.Count > 0)
            {
                foreach (TTNode315 c in n.Children)
                    pos = WalkTree(c, d, baseOff, alignBase, pos, path + "/" + c.Name, fields);
            }
            else pos += FixedSize(n);

            if (path.Length > 0 && path.StartsWith("/m_", StringComparison.Ordinal))
                fields[path] = start;
            if ((n.Meta & 0x4000) != 0) pos = AlignAbs(alignBase, pos);
            return pos;
        }

        internal static int FixedSize(TTNode315 n)
        {
            int v;
            if (FixedSizes.TryGetValue(n.Type, out v)) return v;
            return n.ByteSize > 0 ? n.ByteSize : 0;
        }

        internal static TTNode315 ParseTypeTree(byte[] d, ref int p, int limit)
        {
            if (p + 8 > limit) return null;
            int nodeCount = ReadI32LE(d, p); p += 4;
            int strSize = ReadI32LE(d, p); p += 4;
            if (nodeCount < 1 || nodeCount > 8192 || strSize < 0 || strSize > 4 * 1024 * 1024) return null;
            int rawLen = nodeCount * 32;
            if (p + rawLen + strSize > limit) return null;
            int rawOff = p; p += rawLen;
            int strOff = p; p += strSize;

            var nodes = new List<TTNode315>(nodeCount);
            for (int i = 0; i < nodeCount; i++)
            {
                int o = rawOff + i * 32;
                var n = new TTNode315();
                // TypeTree blob 节点 32 字节：<h B B I I i i i Q
                // version(0) level(2) flags(3) typeStrOff(4) nameStrOff(8)
                // byteSize(12) index(16) metaFlag(20) refTypeHash(24)
                n.Level = d[o + 2];
                int typeOff = ReadI32LE(d, o + 4);
                int nameOff = ReadI32LE(d, o + 8);
                n.ByteSize = ReadI32LE(d, o + 12);
                n.Meta = ReadI32LE(d, o + 20);
                n.Type = GetTypeStr(d, strOff, strSize, typeOff);
                n.Name = GetTypeStr(d, strOff, strSize, nameOff);
                nodes.Add(n);
            }
            var stack = new List<TTNode315>();
            TTNode315 root = null;
            foreach (TTNode315 n in nodes)
            {
                if (stack.Count == 0) { root = n; stack.Add(n); continue; }
                TTNode315 parent = stack[stack.Count - 1];
                while (n.Level <= parent.Level && stack.Count > 1)
                {
                    stack.RemoveAt(stack.Count - 1);
                    parent = stack[stack.Count - 1];
                }
                parent.Children.Add(n);
                stack.Add(n);
            }
            return root;
        }

        internal static string GetTypeStr(byte[] d, int strOff, int strSize, int val)
        {
            if ((val & unchecked((int)0x80000000)) != 0)
            {
                string s;
                return CommonStrings.TryGetValue(val & 0x7fffffff, out s) ? s : "";
            }
            if (val < 0 || val >= strSize) return "";
            int e = IndexOfZero(d, strOff + val, strOff + strSize);
            if (e < 0) e = strOff + strSize;
            return Encoding.UTF8.GetString(d, strOff + val, e - (strOff + val));
        }

        // 标准 BC3 / DXT5 解码：alpha 前 8 字节 + 48bit 索引，颜色后 8 字节 + 32bit 索引
        // 直接写入目标数组，零每纹理临时缓冲
        internal static bool DecodeBC3(byte[] src, int off, byte[] dst, int dstOff, int w, int h)
        {
            int bw = (w + 3) / 4, bh = (h + 3) / 4;
            if (off < 0 || off + bw * bh * 16 > src.Length) return false;
            if (dstOff < 0 || dstOff + w * h * 4 > dst.Length) return false;
            int[] r = new int[4], g = new int[4], b = new int[4], a = new int[8];
            for (int by = 0; by < bh; by++)
            {
                for (int bx = 0; bx < bw; bx++)
                {
                    int o = off + (by * bw + bx) * 16;
                    int a0 = src[o], a1 = src[o + 1];
                    long abits = 0;
                    for (int k = 0; k < 6; k++) abits |= ((long)src[o + 2 + k]) << (8 * k);
                    int c0 = src[o + 8] | (src[o + 9] << 8);
                    int c1 = src[o + 10] | (src[o + 11] << 8);
                    uint cidx = (uint)(src[o + 12] | (src[o + 13] << 8) |
                                       (src[o + 14] << 16) | (src[o + 15] << 24));
                    r[0] = ((c0 >> 11) & 31) * 255 / 31;
                    g[0] = ((c0 >> 5) & 63) * 255 / 63;
                    b[0] = (c0 & 31) * 255 / 31;
                    r[1] = ((c1 >> 11) & 31) * 255 / 31;
                    g[1] = ((c1 >> 5) & 63) * 255 / 63;
                    b[1] = (c1 & 31) * 255 / 31;
                    if (c0 > c1)
                    {
                        r[2] = (6 * r[0] + r[1]) / 7; g[2] = (6 * g[0] + g[1]) / 7; b[2] = (6 * b[0] + b[1]) / 7;
                        r[3] = (4 * r[0] + 3 * r[1]) / 7; g[3] = (4 * g[0] + 3 * g[1]) / 7; b[3] = (4 * b[0] + 3 * b[1]) / 7;
                    }
                    else
                    {
                        r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; b[2] = (b[0] + b[1]) / 2;
                        r[3] = (r[0] + 3 * r[1]) / 4; g[3] = (g[0] + 3 * g[1]) / 4; b[3] = (b[0] + 3 * b[1]) / 4;
                    }
                    if (a0 > a1)
                    {
                        a[0] = a0; a[1] = a1;
                        for (int i = 1; i <= 6; i++) a[i + 1] = (a0 * (7 - i) + a1 * i) / 7;
                    }
                    else
                    {
                        a[0] = a0; a[1] = a1;
                        for (int i = 1; i <= 4; i++) a[i + 1] = (a0 * (5 - i) + a1 * i) / 5;
                        a[6] = 0; a[7] = 255;
                    }
                    for (int py = 0; py < 4; py++)
                    {
                        int yy = by * 4 + py;
                        if (yy >= h) break;
                        for (int px = 0; px < 4; px++)
                        {
                            int xx = bx * 4 + px;
                            if (xx >= w) break;
                            int k = py * 4 + px;
                            int ci = (int)((cidx >> (2 * k)) & 3);
                            int ai = (int)((abits >> (3 * k)) & 7);
                            int p = dstOff + (yy * w + xx) * 4;
                            dst[p] = (byte)r[ci]; dst[p + 1] = (byte)g[ci];
                            dst[p + 2] = (byte)b[ci]; dst[p + 3] = (byte)a[ai];
                        }
                    }
                }
            }
            return true;
        }

        internal static int Align4(int p) { return (p + 3) & ~3; }
        internal static int AlignAbs(int baseOff, int pos) { return Align4(baseOff + pos) - baseOff; }
        internal static int SkipCstr(byte[] d, int p) { while (p < d.Length && d[p] != 0) p++; return p + 1; }
        internal static int IndexOfZero(byte[] d, int p, int limit)
        {
            while (p < limit && d[p] != 0) p++;
            return p < limit ? p : -1;
        }
        internal static int ReadU16LE(byte[] d, int p) { return d[p] | (d[p + 1] << 8); }
        internal static int ReadI32LE(byte[] d, int p)
        {
            return d[p] | (d[p + 1] << 8) | (d[p + 2] << 16) | (d[p + 3] << 24);
        }
        internal static long ReadI64LE(byte[] d, int p)
        {
            return (uint)ReadI32LE(d, p) | ((long)ReadI32LE(d, p + 4) << 32);
        }
        internal static void WriteI32LE(byte[] d, int p, int v)
        {
            d[p] = (byte)v; d[p + 1] = (byte)(v >> 8); d[p + 2] = (byte)(v >> 16); d[p + 3] = (byte)(v >> 24);
        }
        internal static void WriteI64LE(byte[] d, int p, long v)
        {
            WriteI32LE(d, p, (int)v); WriteI32LE(d, p + 4, (int)(v >> 32));
        }
        internal static int ReadI32BE(byte[] d, int p)
        {
            return (d[p] << 24) | (d[p + 1] << 16) | (d[p + 2] << 8) | d[p + 3];
        }
        internal static long ReadI64BE(byte[] d, int p)
        {
            return ((long)(uint)ReadI32BE(d, p) << 32) | (uint)ReadI32BE(d, p + 4);
        }
        internal static void WriteI32BE(byte[] d, int p, int v)
        {
            d[p] = (byte)(v >> 24); d[p + 1] = (byte)(v >> 16); d[p + 2] = (byte)(v >> 8); d[p + 3] = (byte)v;
        }
        internal static void WriteI64BE(byte[] d, int p, long v)
        {
            WriteI32BE(d, p, (int)(v >> 32)); WriteI32BE(d, p + 4, (int)v);
        }
        internal static void WriteI32BE(System.IO.Stream s, int v)
        {
            s.WriteByte((byte)(v >> 24)); s.WriteByte((byte)(v >> 16));
            s.WriteByte((byte)(v >> 8)); s.WriteByte((byte)v);
        }
        internal static void WriteU32BE(System.IO.Stream s, uint v) { WriteI32BE(s, (int)v); }
        internal static void WriteU16BE(System.IO.Stream s, int v) { s.WriteByte((byte)(v >> 8)); s.WriteByte((byte)v); }
        internal static void WriteI64BE(System.IO.Stream s, long v)
        {
            WriteU32BE(s, (uint)(v >> 32)); WriteU32BE(s, (uint)v);
        }
    }
}
