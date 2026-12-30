using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading.Tasks;

namespace TrophyManager;

// Names and earned states for a running PS4 game, read from the game itself.
public partial class MainWindow
{
    private record LiveTrophy(bool Known, bool Unlocked, string Grade, bool Hidden, string Group, string Name, string Detail, DateTime? When);
    private readonly Dictionary<string, Dictionary<int, LiveTrophy>> _live = new();
    private readonly HashSet<string> _asked = new(), _askedStored = new();

    private static string LiveKey(PS5TrophySet set) => set.UserId + "_" + set.NpCommunicationId;

    private static string Who(PS5TrophySet set) => "#" + set.UserId;

    private async Task ReadLiveAsync(PS5TrophySet set)
    {
        var (ok, reply) = await _ps5.TrophyUnlockAsync("probe:ps4list" + Which(set) + Who(set));
        if (!ok || !reply.StartsWith("NPLIST\n"))
        {
            if (reply.StartsWith("pid=")) { Log("Load ps5_trophy_server.elf on the PS5 to read PS4 trophies"); return; }
            Log($"PS4 trophies not read through the game: {reply}");
            bool refused = reply.StartsWith("trophy library refused");
            (ok, reply) = await _ps5.TrophyUnlockAsync($"probe:ps4sysread:{set.NpCommunicationId}{Who(set)}");
            if (refused) await SaveLibraryDumpAsync();
            if (!ok || !reply.StartsWith("NPLIST\n"))
            {
                Log($"PS4 trophies not read through the system: {reply}");
                return;
            }
            Log("Read through the system calls");
        }
        await ShowLiveAsync(set, reply);
    }

    private readonly HashSet<string> _reading = new(), _readFailed = new();

    // New dates also go into the kept PS4 read, so a refresh does not bring the old ones back.
    private void RememberDates(PS5TrophySet set, IEnumerable<PS5Trophy> changed)
    {
        if (!_live.TryGetValue(LiveKey(set), out var live)) return;
        foreach (var t in changed)
            if (live.TryGetValue(t.Id, out var old)) live[t.Id] = old with { When = t.UnlockedTime };
        if (File.Exists(CachePath(set))) File.Delete(CachePath(set));
    }

    // Names and states for a PS4 game that isn't running, read by the console's system calls.
    private async Task ReadStoredAsync(PS5TrophySet set)
    {
        _reading.Add(LiveKey(set));
        _readFailed.Remove(LiveKey(set));
        ApplyRunning();
        try { await ReadStoredNowAsync(set); }
        catch (Exception ex) { Log($"{set.GameName} not read: {ex.Message}"); _readFailed.Add(LiveKey(set)); }
        finally
        {
            _reading.Remove(LiveKey(set));
            ApplyRunning();
        }
    }

    private async Task ReadStoredNowAsync(PS5TrophySet set)
    {
        try
        {
            if (File.Exists(CachePath(set))) await ShowLiveAsync(set, File.ReadAllText(CachePath(set)), true);
        }
        catch (Exception ex) { Log($"Saved names not read: {ex.Message}"); }
        var (ok, reply) = await _ps5.TrophyUnlockAsync($"probe:ps4sysread:{set.NpCommunicationId}{Who(set)}");
        if (reply.StartsWith("pid=")) { Log("Load ps5_trophy_server.elf on the PS5 to read PS4 trophies"); return; }
        if (!ok || !reply.StartsWith("NPLIST\n")) { Log($"{set.GameName} not read: {reply}"); _readFailed.Add(LiveKey(set)); return; }
        await ShowLiveAsync(set, reply);
    }

    private static string CachePath(PS5TrophySet set) => Path.Combine(
        Storage.CacheDir, "ps4",
        $"{set.UserId}_{set.NpCommunicationId}.v2.txt");     // older caches could hold another profile's states

    private async Task ShowLiveAsync(PS5TrophySet set, string reply, bool cached = false)
    {
        var live = new Dictionary<int, LiveTrophy>();
        var names = reply.Split('\n').Select(l => l.Split('|')).Where(p => p.Length == 3 && p[0] == "G")
            .GroupBy(p => p[1]).ToDictionary(g => g.Key, g => g.First()[2]);
        foreach (var line in reply.Split('\n'))
        {
            if (line.StartsWith("D|")) { if (!cached) Log($"PS4 state check: {line[2..]}"); continue; }
            var p = line.Split('|');
            if (p.Length < 8 || p[0] != "T" || !int.TryParse(p[1], out int id)) continue;
            var grade = p[3] switch { "1" => "P", "2" => "G", "3" => "S", "4" => "B", _ => "" };
            var group = p[5] is "-1" ? "default" : names.GetValueOrDefault(p[5], p[5]);
            var name = p[6].Length > 0 ? p[6] : "Hidden trophy";
            // unlock time: microseconds since year 1, UTC
            DateTime? when = p[2] == "1" && p.Length > 8 && long.TryParse(p[8], out long us) && us > 0 && us <= DateTime.MaxValue.Ticks / 10
                ? new DateTime(us * 10, DateTimeKind.Utc).ToLocalTime() : null;
            // "-1": the console lists the trophy but won't give its state; a 0% or 100% count still tells
            bool refused = p[2] == "-1";
            bool all = set.ConsoleTotal > 0 && set.ConsoleEarned == set.ConsoleTotal, none = set.ConsoleEarned == 0;
            live[id] = new LiveTrophy(!refused || all || none, refused ? all : p[2] != "0", grade, p[4] != "0", group, name, p[7], when);
        }
        _live[LiveKey(set)] = live;
        if (cached) { ApplyLive(set); return; }
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(CachePath(set))!);
            File.WriteAllText(CachePath(set), reply);
        }
        catch (Exception ex) { Log($"Names not saved: {ex.Message}"); }
        var days = live.Values.Where(t => t.When != null).GroupBy(t => t.When!.Value.ToString("yyyy-MM-dd HH:mm"))
            .OrderBy(g => g.Key).Select(g => $"{g.Count()} at {g.Key}");
        Log($"PS4 unlock times: {string.Join(", ", days)}");
        Log($"Read {live.Count} trophies from {set.GameName}");
        var recorded = set.ConsoleEarned;
        ApplyLive(set);
        if (recorded == 0 && live.Values.Any(t => t.Unlocked)) await RepairCountAsync(set, live.Values);
    }

    // An earlier Reset could leave the console's summary at 0 while the game still has trophies.
    private async Task RepairCountAsync(PS5TrophySet set, IEnumerable<LiveTrophy> live)
    {
        int Count(string grade) => live.Count(t => t.Unlocked && t.Grade == grade);
        int p = Count("P"), g = Count("G"), s = Count("S"), b = Count("B");
        if (!await ConfirmAsync($"The console shows 0 trophies for {set.GameName}, but the game has {p + g + s + b}. Correct the console's count?")) return;
        try
        {
            await WriteCountsAsync(set, p, g, s, b);
            Log($"Console count set to {p + g + s + b}. Restart the console to see it.");
        }
        catch (Exception ex) { Log($"Console count not changed: {ex.Message}"); }
    }

    private async Task SaveLibraryDumpAsync()
    {
        var (ok, info) = await _ps5.TrophyUnlockAsync("probe:ps4dump");
        if (!ok || !info.StartsWith("DUMP")) { Log($"Library not dumped: {info}"); return; }
        var path = Path.Combine(Storage.LogDir, "ps4_trophy_lib.bin");
        if (await _ps5.DownloadFileAsync("/data/trophy_manager/dumps/ps4_trophy_lib.bin", path)) Log($"Saved {path} ({info})");
        else Log($"Library dump not downloaded: {_ps5.LastError}");
    }

    private async Task SaveProcessReportAsync()
    {
        var (ok, report) = await _ps5.TrophyUnlockAsync("probe:procs");
        if (!ok || !report.StartsWith("PROCS")) return;
        var path = Path.Combine(Storage.LogDir, "ps4_processes.txt");
        try { File.WriteAllText(path, report); Log($"Saved {path}"); }
        catch (Exception ex) { Log($"Report not saved: {ex.Message}"); }
    }

    // a placeholder row the game's own list has nothing for
    private static PS5Trophy Missing(PS5TrophySet set, PS5Trophy old)
    {
        // only when the set's trophy file was read and does not have the trophy
        if (old.Grade.Length == 0 && set.InFile.Count > 0 && !set.InFile.Contains(old.Id)) { old.Name = "Needs game update"; old.NeedsUpdate = true; }
        return old;
    }

    private void ApplyLive(PS5TrophySet set)
    {
        if (!_live.TryGetValue(LiveKey(set), out var live)) return;
        var rows = set.Trophies.Select(old => !live.TryGetValue(old.Id, out var t) ? Missing(set, old) : new PS5Trophy
        {
            Id = old.Id, Icon = old.Icon, Picked = old.Picked, Grade = t.Grade,
            // the game can return no text for a hidden trophy; keep what the list already has
            Name = t.Name == "Hidden trophy" && old.Name.Length > 0 && !old.NeedsUpdate ? old.Name : t.Name,
            Detail = t.Detail.Length == 0 ? old.Detail : t.Detail,
            Hidden = t.Hidden || old.Hidden, GroupId = t.Group, StateKnown = t.Known, Ps4Live = true, IsUnlocked = t.Unlocked, UnlockedTime = t.When,
        }).ToList();
        set.Trophies.Clear();
        set.Trophies.AddRange(rows);
        if (set.ConsoleTotal == 0) set.ConsoleTotal = rows.Count;
        if (rows.All(t => t.StateKnown))
            set.ConsoleEarned = rows.Count(t => t.IsUnlocked);     // the console's offline record
        set.RefreshProgress();
        if (!ReferenceEquals(SetList.SelectedItem, set)) return;
        Reshow(set);
        ApplyRunning();
    }
}
