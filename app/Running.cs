using Microsoft.Data.Sqlite;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using Avalonia.Threading;

namespace TrophyManager;

// Unlocking only works on the game that is running, so the buttons follow it.
public partial class MainWindow
{
    private readonly HashSet<string> _running = new();       // NPWR ids
    private readonly Dictionary<string, string[]> _titleNpwr = new();
    private readonly Dictionary<string, int> _label = new();  // NPWR id → position in its title's sets
    // tells the payload which set of a PS4 game is meant, and its size as a check
    private string Which(PS5TrophySet set) => $"@{_label.GetValueOrDefault(set.NpCommunicationId)},{set.ConsoleTotal}";
    private bool _polling;
    private int _ticks;
    private readonly Dictionary<string, string> _stamps = new();     // profile → summary file sizes and times

    private readonly Dictionary<string, string> _records = new();    // profile → counts as last loaded

    // The console rewrites its record file when games open and close, often with nothing new in it.
    private static string RecordCounts(string path)
    {
        using var db = new SqliteConnection($"Data Source={path};Pooling=False");
        db.Open();
        using var cmd = db.CreateCommand();
        cmd.CommandText = "SELECT t.titleid, t.platinum_num + t.gold_num + t.silver_num + t.bronze_num, " +
            "IFNULL(r.unlocked_platinum_num + r.unlocked_gold_num + r.unlocked_silver_num + r.unlocked_bronze_num, 0) " +
            "FROM titles t LEFT JOIN title_records r ON r.titleid = t.titleid ORDER BY t.titleid";
        using var r = cmd.ExecuteReader();
        var counts = new StringBuilder();
        while (r.Read()) counts.Append($"{r.GetString(0)}:{r.GetInt32(2)}/{r.GetInt32(1)};");
        return counts.ToString();
    }

    private async Task<bool> ConsoleChangedAsync()
    {
        bool changed = false;
        if (!_ps5.IsConnected) return false;
        foreach (var uid in _sets.Select(s => s.UserId).Where(u => u.Length > 0).Distinct().ToList())
        {
            var files = await _ps5.ListDirAsync($"/user/home/{uid}/trophy_ui");
            var stamp = string.Join(";", files.Where(f => f.Name.StartsWith("trophy_tracker"))
                .OrderBy(f => f.Name).Select(f => $"{f.Name}:{f.Size}:{f.Timestamp.Ticks}"));
            if (stamp.Length == 0) continue;
            if (_stamps.TryGetValue(uid, out var old) && old != stamp)
            {
                var temp = Directory.CreateTempSubdirectory("trophy");
                try
                {
                    var local = Path.Combine(temp.FullName, "tracker.db");
                    if (!await DownloadTrackerAsync(uid, local)) continue;
                    changed |= !_records.TryGetValue(uid, out var loaded) || loaded != RecordCounts(local);
                }
                finally { temp.Delete(true); }
            }
            _stamps[uid] = stamp;
        }
        return changed;
    }

    private void StartRunningWatch()
    {
        var timer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(4) };
        timer.Tick += async (_, _) =>
        {
            ShowConnection();
            if (_busy || _polling) return;
            _polling = true;
            try { await WatchConnectionAsync(); }
            catch { }
            if (_busy) { _polling = false; return; }
            bool changed = false;
            try
            {
                await UpdateRunningAsync();
                if (++_ticks % 3 == 0) changed = await ConsoleChangedAsync();
            }
            catch { }
            finally { _polling = false; }
            if (changed && !_busy)
            {
                Log("The console's trophy record changed, reloading");
                await Run(LoadSetsAsync);
            }
        };
        timer.Start();
    }

    private async Task UpdateRunningAsync()
    {
        var now = new HashSet<string>();
        if (_ps5.IsConnected)
            foreach (var app in await _ps5.GetRunningAppsAsync())
            {
                now.UnionWith(await NpwrsOfAsync(app.TitleId));
                foreach (var s in _sets.Where(s => s.TitleId == app.TitleId)) now.Add(s.NpCommunicationId);
            }
        if (now.SetEquals(_running)) return;
        _running.Clear();
        _running.UnionWith(now);
        ApplyRunning();
    }

    // The console's npbind.dat names the trophy lists each installed title uses.
    private async Task<string[]> NpwrsOfAsync(string titleId)
    {
        if (_titleNpwr.TryGetValue(titleId, out var known)) return known;
        var file = titleId.StartsWith("CUSA") ? "npbind.dat" : "trophy2/npbind.dat";
        var remote = $"/system_data/priv/appmeta/{titleId}/{file}";
        if (!await ExistsAsync(remote)) return [];
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            var local = Path.Combine(temp.FullName, "npbind.dat");
            if (!await _ps5.DownloadFileAsync(remote, local)) return [];
            var ids = Regex.Matches(Encoding.Latin1.GetString(await File.ReadAllBytesAsync(local)), @"NPWR\d{5}_\d\d")
                .Select(m => m.Value).Distinct().ToArray();
            for (int i = 0; i < ids.Length; i++) _label[ids[i]] = i;
            if (ids.Length > 0) _titleNpwr[titleId] = ids;
            return ids;
        }
        finally { temp.Delete(true); }
    }

    private void ApplyRunning()
    {
        if (SetList.SelectedItem is not PS5TrophySet set)
        {
            UnlockAllButton.IsEnabled = ResetButton.IsEnabled = RevertButton.IsEnabled = false;
            BackupButton.IsEnabled = ImportButton.IsEnabled = ExportButton.IsEnabled = ManageButton.IsEnabled = false;
            PickBar.IsVisible = false;
            ListNote.IsVisible = false;
            ShowSections(null);
            PlatformTag.IsVisible = false;
            LaunchButton.IsVisible = ExitButton.IsVisible = FixCountButton.IsVisible = false;
            return;
        }
        bool running = _running.Contains(set.NpCommunicationId);
        ShowSections(set);
        foreach (var t in set.Trophies) { t.IsPs4 = _ps4.Contains(set); t.GameRunning = running; }
        ShowPicked();
        UnlockAllButton.IsEnabled = running && set.ShownEarned < set.ShownTotal - set.Trophies.Count(t => t.NeedsUpdate);
        ResetButton.IsEnabled = BackupButton.IsEnabled = ImportButton.IsEnabled = ExportButton.IsEnabled = ManageButton.IsEnabled = true;
        // only when every state is known and the console's saved count differs
        FixCountButton.IsVisible = set.TrackerEarned is { } saved && set.Trophies.Count > 0
            && set.Trophies.All(t => t.StateKnown && t.Grade.Length > 0) && set.Trophies.Count(t => t.IsUnlocked) != saved;
        RevertButton.IsEnabled = File.Exists(OriginalPath(set));
        LaunchButton.IsVisible = !running && _installed.ContainsKey(set.NpCommunicationId);
        ExitButton.IsVisible = running;

        bool ps4 = _ps4.Contains(set);
        PlatformTag.IsVisible = true;
        PlatformTag.Background = set.TagBackground;
        PlatformLabel.Foreground = set.TagForeground;
        PlatformLabel.Text = set.Platform;
        var title = $"{set.GameName}  {set.ProgressDisplay}";
        if (ps4 && running && _asked.Add(LiveKey(set))) _ = ReadLiveAsync(set);
        if (ps4 && !running && set.Trophies.Count > 0 && _askedStored.Add(LiveKey(set))) _ = ReadStoredAsync(set);
        TitleText.Text = title + (_reading.Contains(LiveKey(set)) ? "  · Reading trophies..." : running ? "  · Running" : "  · Start the game to unlock");
        bool broken = !ps4 ? set.Trophies.Count == 0
            : set.Trophies.All(t => t.Grade.Length == 0) && !_reading.Contains(LiveKey(set))
              && (_noList.Contains(set.NpCommunicationId) || _readFailed.Contains(LiveKey(set)));
        ListNote.IsVisible = broken;
        // the summary can include trophies that only PSN sync added
        if (set.TrackerEarned is { } summary && (ps4 ? summary > set.ShownEarned : set.StateKnown && summary > set.EarnedCount))
            TitleText.Text += $"\nConsole total: {summary}. Sync trophies to restore the rest (also uploads local unlocks).";
    }
}
