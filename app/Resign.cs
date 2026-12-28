using System;
using System.IO;
using System.Linq;
using System.Security.Cryptography;

namespace TrophyManager;

// PS5 trophy files name their owner (account id, profile id) once and are
// protected by a SHA-256 after every 0x400 bytes, so another account's files
// can be re-signed for this one.
internal static class Resign
{
    // Where the 12 owner bytes sit in a file.
    public static int Offset(string name) =>
        name.EndsWith("TRPTITLE.DAT") ? 0x200 : name.EndsWith("stats.dat") ? 0x50 : -1;

    public static byte[]? Owner(string name, byte[] file)
    {
        int at = Offset(name);
        return at >= 0 && file.Length >= at + 12 ? file.AsSpan(at, 12).ToArray() : null;
    }

    public static void Apply(byte[] file, byte[] from, byte[] to)
    {
        for (int o = 0x40; o + 0x420 <= file.Length; o += 0x420)
        {
            var block = file.AsSpan(o, 0x400);
            bool hit = false;
            for (int at; (at = block.IndexOf(from)) >= 0; hit = true)
            {
                if (!hit && !SHA256.HashData(block).AsSpan().SequenceEqual(file.AsSpan(o + 0x400, 32)))
                    throw new IOException("A file in the backup is damaged and can't be re-signed");
                to.CopyTo(block[at..]);
            }
            if (hit) SHA256.HashData(block).CopyTo(file.AsSpan(o + 0x400, 32));
        }
    }
}
