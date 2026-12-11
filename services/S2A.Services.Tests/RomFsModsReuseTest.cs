// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using LibHac.Fs;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Path = System.IO.Path;

namespace S2A.Services.Tests
{
    // 进程内重启复用叠好的 mod 布局（RomFsModsReuse.cs）。每次「起局」新开一个原包对象，经 RomFsMods.ApplyAtLaunch（同 Application.Register）。
    //   期望（手推，不跑被测实现）：复用与否只看「原包头 + 四张表、mods/ 里每个文件的路径与长度、mods/ 目录、程序序号 / 号」是否和之前一次干净的叠加相同，
    //   且 romfs 目录下的文件都打得开；不论复用与否，交出的镜像都和这一刻现叠（RomFsMods.Apply，不经复用）逐字节相同
    static class RomFsModsReuseTest
    {
        [SoloTest("--romfs-mods-reuse")]
        public static int Run()
        {
            string root = Path.Combine(Path.GetTempPath(), $"s2a_romfs_reuse_{Environment.ProcessId}");
            bool strict = Red.Strict;
            Action<string> redLog = Red.Log, modLog = RomFsMods.Log;
            List<string> lines = new();
            int failures = 0;
            void Check(string name, string expected, string actual)
            {
                bool ok = expected == actual;
                if (!ok) failures++;
                Console.WriteLine($"{name}：期望 {expected} → 实 {actual} {(ok ? "✓" : "✗")}");
            }
            static byte[] All(IStorage s)
            {
                s.GetSize(out long n).ThrowIfFailure();
                byte[] b = new byte[n];
                s.Read(0, b).ThrowIfFailure();
                return b;
            }
            const ulong Pid = 0x0100ABCDEF000000;
            string mods = Path.Combine(root, "docs", RomFsMods.DirName);
            string gameA = Path.Combine(root, "a"), gameB = Path.Combine(root, "b");
            RomFsModsFixture.MakeProgram(gameA, new Dictionary<string, (int, byte)> { ["a.bin"] = (1000, 0x11), ["Data/b.bin"] = (1100, 0x22), ["Data/c.bin"] = (1200, 0x33) }, false);
            RomFsModsFixture.MakeProgram(gameB, new Dictionary<string, (int, byte)> { ["a.bin"] = (1000, 0x11), ["Data/b.bin"] = (1100, 0x22), ["Data/d.bin"] = (900, 0x44) }, false);
            // 一次起局：回「复用了没有（是 / 否）/ 和现叠逐字节相同 / 报红增量」
            string Launch(string game, int index = 0)
            {
                int reused = RomFsMods.S2ATestReused;
                long reds = Red.Total;
                byte[] got, want;
                using (IStorage b = RomFsModsFixture.Open(game, false)) { using IStorage s = RomFsMods.ApplyAtLaunch(b, index, Pid); got = All(s); }
                long redsLaunch = Red.Total - reds;
                using (IStorage b = RomFsModsFixture.Open(game, false)) { using IStorage s = RomFsMods.Apply(b, mods, index, Pid); want = All(s); }
                return $"{(RomFsMods.S2ATestReused > reused ? "是" : "否")} / {got.AsSpan().SequenceEqual(want)} / {redsLaunch}";
            }
            try
            {
                Red.Strict = false;
                Red.Log = l => { lines.Add(l); Console.WriteLine("    | " + l); };
                RomFsMods.Log = l => { lines.Add(l); Console.WriteLine("    | " + l); };
                Environment.SetEnvironmentVariable("S2A_MODS_DIR", mods);
                RomFsModsFixture.Put(mods, "m1/romfs/Data/b.bin", 500, 0xB1);        // 替换（长度不同）
                RomFsModsFixture.Put(mods, "m1/romfs/new/x.bin", 300, 0xE1);         // 新增
                RomFsModsFixture.Put(mods, "m1/exefs/main.ips", 10, 0x01);           // romfs/ 以外：记一行黄
                Check("① 第一次起局：不复用、和现叠相同、不报红", "否 / True / 0", Launch(gameA));
                lines.Clear();
                Check("② 什么都没变再起局：复用", "是 / True / 0", Launch(gameA));
                Check("② 复用时那行黄照记、汇总行写明复用", "True / True", $"{lines.Any(l => l.Contains("exefs/") && l.Contains("【黄】"))} / {lines.Any(l => l.Contains("复用叠好的布局"))}");
                RomFsModsFixture.Put(mods, "m1/romfs/Data/b.bin", 500, 0xB2);        // 同长度改内容：布局不变，读到新内容
                Check("③ mod 文件同长度改了内容：复用、读到的是新内容（和现叠相同）", "是 / True / 0", Launch(gameA));
                RomFsModsFixture.Put(mods, "m1/romfs/Data/b.bin", 501, 0xB2);        // 长度变了
                Check("④ mod 文件长度变了：重叠", "否 / True / 0", Launch(gameA));
                RomFsModsFixture.Put(mods, "m2/romfs/a.bin", 10, 0xA2);              // 多了一个 mod
                Check("⑤ 多了一个 mod：重叠", "否 / True / 0", Launch(gameA));
                Check("⑤ 之后再起局：复用", "是 / True / 0", Launch(gameA));
                Check("⑥ 换了原包（文件表不同）：重叠", "否 / True / 0", Launch(gameB));
                Check("⑥ 换回原来那个原包：复用（留着最近几份）", "是 / True / 0", Launch(gameA));
                Check("⑦ 程序序号不同：重叠", "否 / True / 0", Launch(gameA, 1));
                Directory.Delete(Path.Combine(mods, "m2"), true);
                // ⑧ 删掉 m2：mods/ 回到 ④ 那一刻的样子（m1 的 b.bin 501 字节）。复用表留最近 4 份：①④⑤⑥⑦ 依次记下、① 被挤掉，④ 还在 → 复用 ④ 那次叠好的
                Check("⑧ 删掉一个 mod、回到 ④ 的样子：复用 ④ 那次的", "是 / True / 0", Launch(gameA));
                // ⑨ 叠过的样子（④）里一个文件变得打不开：复用表里有这个样子也不复用；重叠时 Collect 记红、那个文件不叠，汇总报红 1 次（和现叠一样）
                string x = Path.Combine(mods, "m1", "romfs", "new", "x.bin");
                File.SetUnixFileMode(x, UnixFileMode.None);
                bool xRead; try { using (File.OpenRead(x)) { } xRead = true; } catch (UnauthorizedAccessException) { xRead = false; }
                Check("⑨ 叠过的样子里有文件打不开：不复用、重叠报红", xRead ? "跳过（以 root 跑，权限拦不住）" : "否 / True / 1", xRead ? "跳过（以 root 跑，权限拦不住）" : Launch(gameA));
                File.SetUnixFileMode(x, UnixFileMode.UserRead | UnixFileMode.UserWrite);
                // ⑨ 新放一个打不开的文件（之前没叠过这个样子）：不复用；重叠时 Collect 记一行红、那个文件不叠，汇总报红 1 次（和现叠一样）；带红的这次不记进复用表
                string locked = Path.Combine(mods, "m1", "romfs", "new", "y.bin");
                RomFsModsFixture.Put(mods, "m1/romfs/new/y.bin", 200, 0xE2);
                File.SetUnixFileMode(locked, UnixFileMode.None);
                bool canRead; try { using (File.OpenRead(locked)) { } canRead = true; } catch (UnauthorizedAccessException) { canRead = false; }
                Check("⑨ romfs 下有文件打不开：不复用、重叠报红", canRead ? "跳过（以 root 跑，权限拦不住）" : "否 / True / 1", canRead ? "跳过（以 root 跑，权限拦不住）" : Launch(gameA));
                File.SetUnixFileMode(locked, UnixFileMode.UserRead | UnixFileMode.UserWrite);
                Check("⑨ 带红的那次不记：恢复后第一次仍重叠", "否 / True / 0", Launch(gameA));
                Check("⑨ 之后再起局：复用", "是 / True / 0", Launch(gameA));
                // ⑩ mods/ 里只剩没有 romfs 文件的 mod：原对象（不叠）；复用也不插手
                Directory.Delete(Path.Combine(mods, "m1", "romfs"), true);
                using (IStorage b = RomFsModsFixture.Open(gameA, false))
                    Check("⑩ 没有 romfs 文件：原对象原样返回", "True", ReferenceEquals(RomFsMods.ApplyAtLaunch(b, 0, Pid), b).ToString());
            }
            finally
            {
                Red.Strict = strict; Red.Log = redLog; RomFsMods.Log = modLog;
                Environment.SetEnvironmentVariable("S2A_MODS_DIR", null);
                try { Directory.Delete(root, true); } catch (IOException) { }
            }
            Console.WriteLine(failures == 0 ? "mod 布局复用单测：全过" : $"mod 布局复用单测：{failures} 项不符");
            return failures == 0 ? 0 : 1;
        }
    }
}
