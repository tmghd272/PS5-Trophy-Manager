using System;
using System.Collections.Generic;
using System.Buffers.Binary;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Xml.Linq;

namespace TrophyManager;

// PS4 TROPHY.TRP: a big-endian file table. Icons are plain PNG; the XML with
// names is AES-128-CBC encrypted with a key derived from the user's trophy key.
public static class Ps4Trp
{
    public record Info(int Id, string Name, string Detail, string Grade, bool Hidden, string Group);

    public static Dictionary<string, (byte[] Data, uint Flag)> Read(byte[] trp)
    {
        if (trp.Length < 0x80 || BinaryPrimitives.ReadUInt32BigEndian(trp) != 0xDCA24D00)
            throw new InvalidDataException("Not a TROPHY.TRP file");
        int count = (int)BinaryPrimitives.ReadUInt32BigEndian(trp.AsSpan(0x10));
        // The header is 0x60 or 0x40 bytes depending on the version.
        int start = trp[0x60] is >= (byte)'A' and <= (byte)'Z' ? 0x60 : 0x40;
        var files = new Dictionary<string, (byte[], uint)>(StringComparer.OrdinalIgnoreCase);
        for (int i = 0; i < count && start + (i + 1) * 0x40 <= trp.Length; i++)
        {
            var e = trp.AsSpan(start + i * 0x40, 0x40);
            var name = Encoding.ASCII.GetString(e[..32]).Split('\0')[0];
            long pos = BinaryPrimitives.ReadInt64BigEndian(e[32..]);
            long len = BinaryPrimitives.ReadInt64BigEndian(e[40..]);
            if (pos < 0 || len < 0 || pos > trp.Length - len) continue;
            files[name] = (trp.AsSpan((int)pos, (int)len).ToArray(), BinaryPrimitives.ReadUInt32BigEndian(e[48..]));
        }
        return files;
    }

    private static byte[] Decrypt(byte[] data, byte[] trophyKey, string npwr)
    {
        var id = new byte[16];
        Encoding.ASCII.GetBytes(npwr, 0, Math.Min(npwr.Length, 16), id, 0);
        using var master = Aes.Create();
        master.Key = trophyKey;
        using var aes = Aes.Create();
        aes.Key = master.EncryptCbc(id, new byte[16], PaddingMode.None);
        int length = (data.Length - 16) / 16 * 16;
        return aes.DecryptCbc(data.AsSpan(16, length), data.AsSpan(0, 16), PaddingMode.None);
    }

    // Returns null when the names are encrypted and no key was given.
    public static List<Info>? Trophies(Dictionary<string, (byte[] Data, uint Flag)> files, byte[]? key, string npwr)
    {
        foreach (var name in new[] { "TROP_01.ESFM", "TROP.ESFM", "TROP_01.SFM", "TROP.SFM" })
        {
            if (!files.TryGetValue(name, out var file)) continue;
            bool encrypted = name.EndsWith(".ESFM");
            if (encrypted && key == null) return null;
            var text = Encoding.UTF8.GetString(encrypted ? Decrypt(file.Data, key!, npwr) : file.Data);
            int from = text.IndexOf("<trophyconf", StringComparison.Ordinal);
            int to = text.LastIndexOf("</trophyconf>", StringComparison.Ordinal);
            if (from < 0 || to < from) throw new InvalidDataException("Could not read the names. Check the trophy key.");
            var root = XElement.Parse(text[from..(to + "</trophyconf>".Length)]);
            var groups = root.Elements("group").ToDictionary(g => (string?)g.Attribute("id") ?? "", g => (string?)g.Element("name") ?? "");
            return root.Elements("trophy").Select(t => new Info(
                (int)t.Attribute("id")!, (string?)t.Element("name") ?? "", (string?)t.Element("detail") ?? "",
                (string?)t.Attribute("ttype") ?? "", (string?)t.Attribute("hidden") == "yes",
                t.Attribute("gid")?.Value is { } gid
                    ? groups.GetValueOrDefault(gid) is { Length: > 0 } title ? title : gid : "default")).ToList();
        }
        return null;
    }
}
