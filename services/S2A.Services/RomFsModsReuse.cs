using LibHac.Fs;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using Path = System.IO.Path;

namespace S2A.Services
{
    // 进程内重启（游戏里读即时存档）复用上一局叠好的 mod 布局。
    //   每局起局 ApplyAtLaunch 都要把原包几万个文件过一遍建表器、做三次整堆回收（iPad Pro 11 M4，原包 35773 个文件、1 个 mod 31 个文件：
    //   两次读档叠加 141 / 89 ms），而进程内重启时原包和 mods/ 通常都没动。
    //   叠出的布局（新镜像的区间表、文件数据以外的字节、每个 mod 文件的路径和长度）只由这几样决定：原包的头 + 四张表（BaseLayoutId 的 SHA-256）、
    //   mods/ 下每个文件的相对路径与长度（文件内容不进布局：读时才按路径去读 mod 文件）、mods/ 目录、程序序号与程序号。
    //   这几样都和之前某次干净的叠加（没有红行）一样、且 mods/ 里 romfs 目录下的文件现在都打得开（同 Collect 起局那一下）→ 用那次的布局、换上这一局的原包对象；
    //   任何一样不同、核对出错 → 照原路重叠。只在起局（ApplyAtLaunch）用；Apply 本身（游戏库预判、单测）不经这里
    public static partial class RomFsMods
    {
        sealed record Built(string Key, long Size, long[] Start, long[] Len, int[] Ref, long[] Src, string[] HostPath, long[] HostLen, byte[][] Seg, string[] Lines);
        const int KeepBuilt = 4;   // 多程序的游戏每个程序一份；只留最近几份
        static readonly List<Built> _built = new();
        static readonly object BuiltGate = new();
        internal static int S2ATestReused;   // 单测：复用了几次

        static IStorage ApplyReusing(IStorage baseStorage, string modsDir, int programIndex, ulong programId)
        {
            long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
            (string key, List<string> romfsFiles) = ReuseKey(baseStorage, modsDir, programIndex, programId);
            Built b = null;
            if (key != null) lock (BuiltGate) b = _built.LastOrDefault(x => x.Key == key);
            if (b != null && Openable(romfsFiles))
            {
                S2ATestReused++;
                foreach (string l in b.Lines[..^1]) Log(l);   // 当时记的黄（mod 里 romfs/ 以外的东西、符号链接）照样记一遍：mods/ 没变，这些也没变
                Log($"S2A mod：mods/ 里的文件与长度、原包文件表都和之前一样，复用叠好的布局（核对 {System.Diagnostics.Stopwatch.GetElapsedTime(t0).TotalMilliseconds:F0} ms）；当时：{b.Lines[^1]}");
                return ModdedStorage.From(baseStorage, b);
            }
            List<string> lines = new();
            Action<string> log0 = Log;
            long red0 = Red.Total;
            Log = l => { lines.Add(l); log0(l); };
            IStorage r;
            try { r = Apply(baseStorage, modsDir, programIndex, programId); }
            finally { Log = log0; }
            // 只记干净的叠加：没有红（没叠上的文件、读不出的表）、最后一行是成功的汇总
            if (key != null && r is ModdedStorage m && Red.Total == red0 && lines.Count > 0 && lines[^1].StartsWith("S2A mod：加载", StringComparison.Ordinal) && !lines.Any(l => l.Contains("【红】")))
                lock (BuiltGate)
                {
                    _built.RemoveAll(x => x.Key == key);
                    _built.Add(m.Keep(key, lines.ToArray()));
                    if (_built.Count > KeepBuilt) _built.RemoveAt(0);
                }
            return r;
        }

        // 回 (键, 各 mod 里 romfs / romfs.* 目录下的文件)；判不了（原包认不出、mods/ 列不出、没有文件）键为 null。
        //   mods/ 部分：开着的 mod（顶层不隐藏、不是链接的目录）下每个文件（不跟随链接、跳过宿主杂物）的相对路径 + 长度，按序数排，
        //   每项「路径 \0 长度 \0」接起来（文件名里不会有 \0，拼接无歧义）再 SHA-256；比 Collect 认的多（romfs/ 以外的也算）：多算只会多重叠一次
        static (string, List<string>) ReuseKey(IStorage baseStorage, string modsDir, int programIndex, ulong programId)
        {
            try
            {
                if (!Directory.Exists(modsDir)) return (null, null);
                List<(string Rel, long Len)> all = new();
                List<string> romfsFiles = new();
                Stack<(string Dir, string Rel, bool InRomfs)> todo = new();
                foreach (Entry i in ListDir(modsDir))
                    if (!Hidden(i.Name) && i.Dir && !i.Link) todo.Push((i.FullName, i.Name, false));
                while (todo.Count > 0)
                {
                    (string d, string rel, bool inRomfs) = todo.Pop();
                    bool top = rel.IndexOf('/') < 0;
                    foreach (Entry i in ListDir(d))
                    {
                        if (i.Link || RomFsIndex.IsHostJunk(i.Name)) continue;
                        if (i.Dir) todo.Push((i.FullName, rel + "/" + i.Name, inRomfs || (top && (i.Name.Equals("romfs", StringComparison.OrdinalIgnoreCase) || i.Name.StartsWith("romfs.", StringComparison.OrdinalIgnoreCase)))));
                        else
                        {
                            all.Add((rel + "/" + i.Name, new FileInfo(i.FullName).Length));
                            if (inRomfs) romfsFiles.Add(i.FullName);
                        }
                    }
                }
                if (all.Count == 0) return (null, null);
                string id = BaseLayoutId(baseStorage);
                if (id == null) return (null, null);
                all.Sort((a, b) => string.CompareOrdinal(a.Rel, b.Rel));
                StringBuilder sb = new();
                foreach ((string rel, long len) in all) sb.Append(rel).Append('\0').Append(len).Append('\0');
                string mods = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(sb.ToString())));
                return ($"{Path.GetFullPath(modsDir)}\n{programIndex}\n{programId:X16}\n{id}\n{mods}", romfsFiles);
            }
            catch (Exception e) when (e is not OutOfMemoryException)   // 只是省一次重叠：出任何错都照常重叠，mods/ 的问题由 Apply 照旧报
            {
                Log($"S2A mod：核对能不能复用叠好的布局时出错（{e.GetType().Name}: {e.Message}），照常重叠");
                return (null, null);
            }
        }

        // 原包的排布身份：RomFS 头（10 个 i64）+ 四张表（目录散列 / 目录项 / 文件散列 / 文件项）的 SHA-256。
        //   叠加只读这几段（文件表、每个文件的数据偏移与长度、数据区起点），它们逐字节相同，叠出的布局就相同；原包文件内容不进布局（读时按偏移读这一局的原包对象）。
        //   给不出（不是 RomFS、表超出存储、读失败）回 null：调用方照常重叠
        static string BaseLayoutId(IStorage romfs)
        {
            if (romfs.GetSize(out long size).IsFailure() || size < 0x50) return null;
            byte[] head = new byte[0x50];
            if (romfs.Read(0, head).IsFailure()) return null;
            if (BitConverter.ToInt64(head, 0) != 0x50) return null;
            using IncrementalHash h = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            h.AppendData(head);
            byte[] buf = new byte[1 << 20];
            for (int t = 0; t < 4; t++)
            {
                long off = BitConverter.ToInt64(head, 8 + t * 16), len = BitConverter.ToInt64(head, 16 + t * 16);
                if (off < 0x50 || len < 0 || off > size || len > size - off) return null;
                for (long done = 0; done < len;)
                {
                    int n = (int)Math.Min(buf.Length, len - done);
                    if (romfs.Read(off + done, buf.AsSpan(0, n)).IsFailure()) return null;
                    h.AppendData(buf, 0, n);
                    done += n;
                }
            }
            return Convert.ToHexString(h.GetHashAndReset());
        }

        // 同 Collect 起局时那一下：romfs 目录下的文件都打得开才复用（有打不开的，重叠时由 Collect 逐个报红）
        static bool Openable(List<string> files)
        {
            foreach (string f in files)
            {
                try { using FileStream s = File.OpenRead(f); }
                catch (Exception) { return false; }
            }
            return true;
        }

        private sealed partial class ModdedStorage
        {
            // 区间表、字节段、路径表建好后只读，两局共用同一份数组；mod 文件句柄（LazyHostFile）每局新建
            internal Built Keep(string key, string[] lines)
            {
                long[] hostLen = new long[_host.Length];
                for (int i = 0; i < _host.Length; i++) { _host[i].GetSize(out long n).ThrowIfFailure(); hostLen[i] = n; }
                return new Built(key, _size, _start, _len, _ref, _src, _hostPath, hostLen, _seg, lines);
            }

            internal static ModdedStorage From(IStorage baseStorage, Built b)
            {
                LazyHostFile[] host = new LazyHostFile[b.HostPath.Length];
                for (int i = 0; i < host.Length; i++) host[i] = new LazyHostFile(b.HostPath[i], b.HostLen[i]);
                return new ModdedStorage(baseStorage, b.Size, b.Start, b.Len, b.Ref, b.Src, host, b.HostPath, b.Seg);
            }
        }
    }
}
