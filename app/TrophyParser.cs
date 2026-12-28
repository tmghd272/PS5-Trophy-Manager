using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.Json;

namespace TrophyManager
{
    internal static class TrophyParser
    {
        // tropconf.json → ids/grades/hidden/groups; tropmeta_<lang>.json →
        // title name + per-trophy name/detail. Id strings ("0000") map to
        // icon files trop0000.png.
        public static void ParseTrophySet(PS5TrophySet set)
        {
            try
            {
                var confGrades = new Dictionary<string, (string grade, bool hidden, string group)>();
                using (var doc = JsonDocument.Parse(set.TropConfJson))
                {
                    var root = doc.RootElement;
                    if (root.TryGetProperty("trophies", out var trs))
                        foreach (var t in trs.EnumerateArray())
                        {
                            string id = t.TryGetProperty("id", out var idp) ? idp.GetString() ?? "" : "";
                            if (id.Length == 0) continue;
                            string grade = t.TryGetProperty("grade", out var g) ? g.GetString() ?? "" : "";
                            bool hidden = t.TryGetProperty("hidden", out var h) && h.GetBoolean();
                            string group = t.TryGetProperty("groupId", out var gr) ? gr.GetString() ?? "" : "";
                            confGrades[id] = (grade, hidden, group);
                        }
                }

                var names = new Dictionary<string, (string name, string detail)>();
                var groupNames = new Dictionary<string, string>();
                string? titleName = null;
                if (set.TropMetaJson.Length > 0)
                {
                    using var doc = JsonDocument.Parse(set.TropMetaJson);
                    if (doc.RootElement.TryGetProperty("metadata", out var meta))
                    {
                        if (meta.TryGetProperty("titleMetadata", out var tm) &&
                            tm.TryGetProperty("name", out var tn))
                            titleName = tn.GetString();
                        if (meta.TryGetProperty("groupMetadata", out var gms))
                            foreach (var g in gms.EnumerateArray())
                            {
                                string id = g.TryGetProperty("id", out var i) ? i.GetString() ?? "" : "";
                                string name = g.TryGetProperty("name", out var n) ? n.GetString() ?? "" : "";
                                if (id.Length > 0) groupNames[id] = name;
                            }
                        if (meta.TryGetProperty("trophyMetadata", out var tms))
                            foreach (var t in tms.EnumerateArray())
                            {
                                string id = t.TryGetProperty("id", out var i) ? i.GetString() ?? "" : "";
                                string name = t.TryGetProperty("name", out var n) ? n.GetString() ?? "" : "";
                                string det = t.TryGetProperty("detail", out var d) ? d.GetString() ?? "" : "";
                                if (id.Length > 0) names[id] = (name, det);
                            }
                    }
                }

                if (!string.IsNullOrEmpty(titleName)) set.GameName = titleName;

                set.Trophies.Clear();
                foreach (var kv in confGrades.OrderBy(k => k.Key, StringComparer.Ordinal))
                {
                    var (grade, hidden, group) = kv.Value;
                    names.TryGetValue(kv.Key, out var nd);
                    set.Trophies.Add(new PS5Trophy
                    {
                        Id = int.TryParse(kv.Key, out int idNum) ? idNum : 0,
                        Name = string.IsNullOrEmpty(nd.name) ? $"Trophy {kv.Key}" : nd.name,
                        Detail = nd.detail ?? "",
                        Grade = grade,
                        Hidden = hidden,
                        GroupId = groupNames.TryGetValue(group, out var gn) ? gn : group,
                        StateKnown = false   // TRPTITLE.DAT parse decides below — honest "—" if unknown
                    });
                }

                ApplyTrpTitleState(set);
            }
            catch (Exception ex)
            {
                Console.WriteLine($"[Trophy] parse failed for {set.NpCommunicationId}: {ex.Message}");
            }
        }

        // TRPTITLE.DAT (T2PD): a 0x40 header, then blocks of 0x400 data bytes
        // each followed by a 32-byte hash. Records span blocks, so the hashes
        // are removed first. Records are u32be type | u32be size | 8B | body.
        //   type 0x800 (size 0x50): per-trophy state
        //     +0x00 u32be id, +0x04 u32be flags (bit0 = earned),
        //     +0x10 u64be unlock time, microseconds since 0001-01-01 UTC
        public static void ApplyTrpTitleState(PS5TrophySet set)
        {
            var raw = set.TrpTitleData;
            if (raw.Length < 0x200 || raw[0] != 'T' || raw[1] != '2' || raw[2] != 'P' || raw[3] != 'D')
                return;

            var data = new MemoryStream();
            data.Write(raw, 0, 0x40);
            for (int o = 0x40; o < raw.Length; o += 0x420)
                data.Write(raw, o, Math.Min(0x400, raw.Length - o));
            var d = data.ToArray();

            static uint U32(byte[] d, int o)
                => ((uint)d[o] << 24) | ((uint)d[o + 1] << 16) | ((uint)d[o + 2] << 8) | d[o + 3];

            var rows = new Dictionary<int, (bool unlocked, DateTime? when)>();
            var epoch = new DateTime(1, 1, 1, 0, 0, 0, DateTimeKind.Utc);
            for (int o = 0x40; o + 0x60 <= d.Length; o += 16)
            {
                if (U32(d, o) != 0x800 || U32(d, o + 4) != 0x50) continue;
                int id = (int)U32(d, o + 0x10);
                bool unlocked = (U32(d, o + 0x14) & 1) != 0;
                ulong ts = ((ulong)U32(d, o + 0x20) << 32) | U32(d, o + 0x24);
                DateTime? when = null;
                if (unlocked && ts > 0)
                {
                    try { when = epoch.AddTicks(checked((long)ts * 10)).ToLocalTime(); }
                    catch (Exception ex) when (ex is OverflowException or ArgumentOutOfRangeException) { }
                }
                rows[id] = (unlocked, when);
            }
            if (rows.Count == 0) return;

            var mask = new byte[rows.Keys.Max() / 8 + 1];
            foreach (var t in set.Trophies)
            {
                if (!rows.TryGetValue(t.Id, out var r)) continue;
                t.StateKnown = true;
                t.IsUnlocked = r.unlocked;
                t.UnlockedTime = r.when;
                if (r.unlocked) mask[t.Id / 8] |= (byte)(1 << (t.Id % 8));
            }
            set.UnlockMask = mask;
            set.StateKnown = true;
        }
    }
}
