using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text.Json;
using System.Threading.Tasks;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.VisualTree;
using Avalonia.Interactivity;
using Avalonia.Platform.Storage;
using Microsoft.Data.Sqlite;

namespace TrophyManager;

// Unlock, reset, backup/import/export, PS4 lists and diagnostics. All of it
// uses commands the stock PS5 Suite server already has.
public partial class MainWindow
{
    private sealed record Manifest(string Game, string Npwr, string User, bool Ps4, string[] Files, string[] Missing, bool Tracker = false, int[]? Unlocked = null, string? Account = null);

    private static readonly string BackupDir = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "TrophyBackups");

    // The files that hold one game's trophy state, relative to /user/home/<uid>/.
    private static string[] StateFiles(string npwr, bool ps4) => ps4
        ? new[] { $"trophy/data/{npwr}/trophy.img", $"trophy/data/{npwr}/sealedkey" }
        : new[] { $"np_uds/nobackup/stats/{npwr}/stats.dat", $"np_uds/nobackup/data/{npwr}/events.dat", $"np_uds/nobackup/events/{npwr}/events.dat",
                  $"trophy2/nobackup/data/{npwr}/TRPTITLE.DAT" };

    // The console's own list and earned counts, for PS4 and PS5 games.
    private const string TrackerDb = "trophy_ui/trophy_tracker.db";
    private static string TrackerKey(string npwr, bool ps4) => (ps4 ? "10:" : "20:") + npwr;

    private async Task<bool> DownloadTrackerAsync(string uid, string local)
    {
        var remote = $"/user/home/{uid}/{TrackerDb}";
        if (!await ExistsAsync(remote)) return false;
        if (await ExistsAsync(remote + "-journal"))
            throw new IOException("The console's trophy database is being written. Restart the console and try again.");
        if (!await _ps5.DownloadFileAsync(remote, local))
            throw new IOException($"Download failed: {remote}. {_ps5.LastError}");
        return true;
    }

    // Changes one game's row and leaves every other game as it is.
    // The payload changes the database in place; swapping the whole file under
    // the console makes its system software fail.
    private async Task EditTrackerAsync(PS5TrophySet set, string backupDb)
    {
        var ids = $"?n={set.NpCommunicationId}&u={set.UserId}&p={(_ps4.Contains(set) ? 4 : 5)}&b=import";
        await WebAsync("/put" + ids + "&f=tracker.db", await File.ReadAllBytesAsync(backupDb));
        await WebAsync("/row" + ids, Array.Empty<byte>());
    }

    // Sets one game's earned counts and percentage (platinum is not part of the percentage).
    private async Task WriteCountsAsync(PS5TrophySet set, int platinum, int gold, int silver, int bronze) =>
        await WebAsync($"/count?n={set.NpCommunicationId}&u={set.UserId}&p={(_ps4.Contains(set) ? 4 : 5)}&c={platinum},{gold},{silver},{bronze}",
            Array.Empty<byte>());

    private async void FixCount_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        int Count(string grade) => set.Trophies.Count(t => t.IsUnlocked && t.Grade == grade);
        int p = Count("P"), g = Count("G"), s = Count("S"), b = Count("B");
        if (!await ConfirmAsync($"Set the console count for {set.GameName} to {p + g + s + b}/{set.Trophies.Count}?")) return;
        await WriteCountsAsync(set, p, g, s, b);
        Log("Count fixed. Restart the console to see it there.");
        await LoadSetsAsync();
    });

    private PS5TrophySet? Selected()
    {
        if (SetList.SelectedItem is PS5TrophySet set) return set;
        Log("Select a game first");
        return null;
    }

    // Listing tells a missing file apart from a failed download.
    private async Task<bool> ExistsAsync(string path)
    {
        var slash = path.LastIndexOf('/');
        var entries = await _ps5.ListDirAsync(path[..slash]);
        return entries.Any(f => !f.IsDirectory && f.Name == path[(slash + 1)..]);
    }

    private async Task SaveStateAsync(PS5TrophySet set, string zipPath)
    {
        bool ps4 = _ps4.Contains(set);
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            List<string> files = new(), missing = new();
            foreach (var rel in StateFiles(set.NpCommunicationId, ps4))
            {
                var remote = $"/user/home/{set.UserId}/{rel}";
                if (!await ExistsAsync(remote)) { missing.Add(rel); continue; }
                var local = Path.Combine(temp.FullName, rel);
                Directory.CreateDirectory(Path.GetDirectoryName(local)!);
                if (!await _ps5.DownloadFileAsync(remote, local))
                    throw new IOException($"Download failed: {remote}. {_ps5.LastError}");
                files.Add(rel);
            }
            if (files.Count == 0) throw new NoTrophyDataException("This game has no trophy data for this profile yet, so there is nothing to save.");
            bool tracker = await DownloadTrackerAsync(set.UserId, Path.Combine(temp.FullName, "tracker.db"));
            File.WriteAllText(Path.Combine(temp.FullName, "manifest.json"), JsonSerializer.Serialize(
                new Manifest(set.GameName, set.NpCommunicationId, set.UserId, ps4, files.ToArray(), missing.ToArray(), tracker,
                    set.Trophies.Any(t => t.StateKnown) ? set.Trophies.Where(t => t.StateKnown && t.IsUnlocked).Select(t => t.Id).ToArray() : null, AccountId(set.UserId))));
            if (File.Exists(zipPath)) File.Delete(zipPath);
            ZipFile.CreateFromDirectory(temp.FullName, zipPath);
            if (!zipPath.EndsWith(".tmp")) Log($"Saved {zipPath}");
        }
        finally { temp.Delete(true); }
    }

    private sealed class NoTrophyDataException(string message) : IOException(message);

    // The state from before this app first changed the game. Written once, never overwritten.
    private static string? FindOriginal(string npwr, string uid) => Directory.Exists(BackupDir)
        ? Directory.EnumerateFiles(BackupDir, $"{npwr}_*{uid}_original.zip").FirstOrDefault() : null;

    // game_account_profile_original; files kept by older versions get the account added
    private string OriginalPath(PS5TrophySet set)
    {
        var account = AccountId(set.UserId);
        var owner = account == set.UserId ? set.UserId : $"{account}_{set.UserId}";
        var path = Path.Combine(BackupDir, $"{set.NpCommunicationId}_{owner}_original.zip");
        if (FindOriginal(set.NpCommunicationId, set.UserId) is not { } kept || kept == path) return path;
        if (account == set.UserId) return kept;
        try { File.Move(kept, path); return path; }
        catch (IOException) { return kept; }
    }

    private async Task KeepOriginalAsync(PS5TrophySet set)
    {
        var path = OriginalPath(set);
        if (File.Exists(path)) return;
        Directory.CreateDirectory(BackupDir);
        // only a complete file gets the final name
        // nothing on the console yet means there is no earlier state to keep
        try { await SaveStateAsync(set, path + ".tmp"); }
        catch (NoTrophyDataException) when (set.NoData) { return; }
        File.Move(path + ".tmp", path);
        Log($"Original state kept for {set.GameName}");
        ApplyRunning();
    }

    // Closes whatever is running; call only after the user has confirmed.
    private async Task<bool> CloseGamesAsync()
    {
        var apps = await _ps5.GetRunningAppsAsync();
        foreach (var app in apps.DistinctBy(a => a.TitleId))
        {
            Log($"Closing {app.TitleId}...");
            if (!await _ps5.KillAppAsync(app.TitleId))
            {
                Log($"Could not close {app.TitleId}. Close it on the PS5 and try again.");
                return false;
            }
        }
        if (apps.Count > 0) await Task.Delay(3000);     // let the console finish writing
        return true;
    }

    private async void Backup_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        Directory.CreateDirectory(BackupDir);
        await SaveStateAsync(set, Path.Combine(BackupDir, BackupName(set)));
    });

    private async void Export_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        var file = await StorageProvider.SaveFilePickerAsync(new FilePickerSaveOptions
        {
            SuggestedFileName = BackupName(set),
            DefaultExtension = "zip",
        });
        if (file?.TryGetLocalPath() is { } path) await SaveStateAsync(set, path);
    });

    private async void Import_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        Directory.CreateDirectory(BackupDir);
        var picked = await StorageProvider.OpenFilePickerAsync(new FilePickerOpenOptions
        {
            SuggestedStartLocation = await StorageProvider.TryGetFolderFromPathAsync(BackupDir),
            FileTypeFilter = new[] { new FilePickerFileType("Trophy backup") { Patterns = new[] { "*.zip" } } },
        });
        if (picked.Count == 0 || picked[0].TryGetLocalPath() is not { } path) return;

        await RestoreAsync(set, path, $"Import this backup into {set.GameName}? A running game is closed.");
    });

    private async void Revert_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set || !File.Exists(OriginalPath(set))) return;
        await RestoreAsync(set, OriginalPath(set),
            $"Revert {set.GameName} to its original trophies? A running game is closed.");
    });

    private async Task RestoreAsync(PS5TrophySet set, string path, string question, bool asked = false)
    {
        using var zip = ZipFile.OpenRead(path);
        var entry = zip.GetEntry("manifest.json") ?? throw new IOException("Not a trophy backup");
        Manifest m;
        using (var stream = entry.Open()) m = JsonSerializer.Deserialize<Manifest>(stream)!;
        bool ps4 = _ps4.Contains(set);
        if (m.Npwr != set.NpCommunicationId || m.Ps4 != ps4)
        {
            Log($"That backup is for {m.Game} ({m.Npwr})");
            return;
        }
        // Only the known trophy files are ever written, whatever the zip says.
        var allowed = StateFiles(set.NpCommunicationId, ps4);
        if (m.Files.Concat(m.Missing).Any(f => !allowed.Contains(f)) || m.Files.Any(f => zip.GetEntry(f) == null))
            throw new IOException("Backup is damaged or has unexpected files");
        // Say so when the backup belongs to someone else. The account comes from inside the backup, never the file name.
        var from = BackupAccount(zip, m) ?? "";
        var to = AccountId(set.UserId);
        bool other = m.User != set.UserId || (from.Length == 16 && to.Length == 16 && from != to);
        if (other)
            question = $"This backup is from a different account{(from.Length == 16 ? $" ({from})" : "")}. You are importing it into {ProfileLabel(set.UserId)}.\n\n{question}";
        if ((other || !asked) && !await ConfirmAsync(question)) return;
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        if (ps4 && m.User != set.UserId)
        {
            await CopyPs4Async(zip, m, set);
            await LoadSetsAsync();
            return;
        }
        var owners = ps4 ? null : await OwnersAsync(zip, m, set);

        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            foreach (var rel in m.Files)
            {
                var local = Path.Combine(temp.FullName, "file");
                zip.GetEntry(rel)!.ExtractToFile(local, true);
                if (owners is { } o)
                {
                    var bytes = await File.ReadAllBytesAsync(local);
                    Resign.Apply(bytes, o.From, o.To);
                    await File.WriteAllBytesAsync(local, bytes);
                }
                if (!await _ps5.UploadFileAsync(local, $"/user/home/{set.UserId}/{rel}"))
                    throw new IOException($"Upload failed: {rel}. {_ps5.LastError} Import the backup again.");
            }
            foreach (var rel in m.Missing)
                if (await ExistsAsync($"/user/home/{set.UserId}/{rel}"))
                    await _ps5.DeleteFileAsync($"/user/home/{set.UserId}/{rel}");
            if (m.Tracker && zip.GetEntry("tracker.db") is { } tracker)
            {
                var saved = Path.Combine(temp.FullName, "backup.db");
                tracker.ExtractToFile(saved, true);
                await EditTrackerAsync(set, saved);
            }
        }
        finally { temp.Delete(true); }
        await WebAsync($"/conf?n={set.NpCommunicationId}&p={(ps4 ? 4 : 5)}", Array.Empty<byte>());
        Log(ps4 ? "Trophies restored. Open the game to load them." : "Trophies restored. Reopen the game; restart the console only if it still shows the old trophies.");
        await LoadSetsAsync();
    }

    // the payload's web panel; the backups stored on the console go through it
    private async Task<byte[]> WebAsync(string path, byte[]? body = null)
    {
        using var http = new System.Net.Http.HttpClient { Timeout = TimeSpan.FromMinutes(3) };
        http.DefaultRequestHeaders.Add("X-TM", "1");
        var url = $"http://{IpBox.Text?.Trim()}:{await WebPortAsync()}";
        using var reply = await http.PostAsync(url + path, new System.Net.Http.ByteArrayContent(body ?? Array.Empty<byte>()));
        var data = await reply.Content.ReadAsByteArrayAsync();
        if (!reply.IsSuccessStatusCode) throw new IOException(System.Text.Encoding.UTF8.GetString(data));
        return data;
    }

    // 2727 unless something else on the console already had it
    private async Task<int> WebPortAsync()
    {
        var local = Path.GetTempFileName();
        try
        {
            return await _ps5.DownloadFileAsync("/data/trophy_manager/state/webport.txt", local) &&
                   int.TryParse(File.ReadAllText(local).Trim(), out var port) ? port : 2727;
        }
        finally { File.Delete(local); }
    }

    // Another profile's PS4 trophies: the payload copies them into this profile's own image.
    private async Task CopyPs4Async(ZipArchive zip, Manifest m, PS5TrophySet set)
    {
        Task Send(string path, byte[] body) => WebAsync(path, body);
        var ids = $"?n={set.NpCommunicationId}&u={set.UserId}&p=4&b=import";
        await Send("/put" + ids + "&f=clear", Array.Empty<byte>());
        foreach (var name in StateFiles(set.NpCommunicationId, true).Append("tracker.db"))
        {
            if (zip.GetEntry(name) is not { } entry) continue;
            var data = new MemoryStream();
            using (var stream = entry.Open()) stream.CopyTo(data);
            await Send("/put" + ids + "&f=" + name.Replace('/', '_'), data.ToArray());
        }
        await Send("/restore" + ids, Array.Empty<byte>());
        Log("Trophies copied. Open the game to load them.");
    }

    // Who the backup belongs to and who it is going to, when they differ.
    private async Task<(byte[] From, byte[] To)?> OwnersAsync(ZipArchive zip, Manifest m, PS5TrophySet set)
    {
        byte[]? from = null, to = null;
        foreach (var rel in m.Files.Where(f => Resign.Offset(f) >= 0))
        {
            var data = new MemoryStream();
            using (var stream = zip.GetEntry(rel)!.Open()) stream.CopyTo(data);
            if ((from = Resign.Owner(rel, data.ToArray())) != null) break;
        }
        if (from == null) return null;
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            foreach (var rel in StateFiles(set.NpCommunicationId, false).Where(f => Resign.Offset(f) >= 0))
            {
                var remote = $"/user/home/{set.UserId}/{rel}";
                var local = Path.Combine(temp.FullName, "file");
                if (!await ExistsAsync(remote)) continue;
                if (!await _ps5.DownloadFileAsync(remote, local)) throw new IOException($"Download failed: {remote}. {_ps5.LastError}");
                if ((to = Resign.Owner(rel, await File.ReadAllBytesAsync(local))) != null) break;
            }
        }
        finally { temp.Delete(true); }
        if (to == null)
        {
            if (m.User == set.UserId) return null;
            throw new IOException("Open the game once on this profile, then import");
        }
        return from.AsSpan().SequenceEqual(to) ? null : (from, to);
    }

    // account id of a profile, read from any of its PS5 trophy files
    private string AccountId(string uid) =>
        _sets.FirstOrDefault(s => s.UserId == uid && !s.IsPs4 && s.TrpTitleData.Length >= 0x20C) is { } s
            ? Convert.ToHexString(s.TrpTitleData, 0x200, 8).ToLowerInvariant() : _accounts.GetValueOrDefault(uid, uid);

    // PS5 trophy files name their owner; PS4 images are sealed, so the account noted at export is used.
    private static string? BackupAccount(ZipArchive zip, Manifest m)
    {
        foreach (var rel in m.Files.Where(f => Resign.Offset(f) >= 0))
        {
            if (zip.GetEntry(rel) is not { } entry) continue;
            var data = new MemoryStream();
            using (var stream = entry.Open()) stream.CopyTo(data);
            if (Resign.Owner(rel, data.ToArray()) is { } owner) return Convert.ToHexString(owner, 0, 8).ToLowerInvariant();
        }
        return m.Account?.Length == 16 ? m.Account : null;
    }

    // account ids of profiles with no PS5 trophy file, from the payload
    private Dictionary<string, string> _accounts = new();

    // "name (account id)", as shown in the profile list
    private string ProfileLabel(string uid)
    {
        var name = _sets.FirstOrDefault(s => s.UserId == uid && s.UserName.Length > 0)?.UserName;
        var cache = Path.Combine(AppContext.BaseDirectory, $"profile_{uid}.txt");
        try
        {
            if (name != null) File.WriteAllText(cache, name);
            else if (File.Exists(cache)) name = File.ReadAllText(cache);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { }
        name ??= uid;
        var account = AccountId(uid);
        return account == uid ? name : $"{name} ({account})";
    }

    // game_account_date-time_hash
    private string BackupName(PS5TrophySet set)
    {
        var content = set.TrpTitleData.Length > 0 ? set.TrpTitleData
            : System.Text.Encoding.ASCII.GetBytes(string.Join(",", set.Trophies.Where(t => t.IsUnlocked).Select(t => t.Id)));
        uint hash = 2166136261;
        foreach (var b in content) hash = unchecked((hash ^ b) * 16777619);
        return $"{set.NpCommunicationId}_{AccountId(set.UserId)}_{DateTime.Now:yyyyMMdd-HHmmss}_{hash:x8}.zip";
    }

    private async void Reset_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        if (!await ConfirmAsync($"Reset {set.GameName} to 0% for this profile? A running game is closed.")) return;
        if (!await CloseGamesAsync()) return;
        // damaged files can not always be copied; that must not block the reset
        try { await KeepOriginalAsync(set); }
        catch (Exception ex) { Log($"No copy kept on this PC: {ex.Message}"); }
        // the payload clears a PS4 set in place; a PS5 set is deleted so the game makes a new one
        bool ps4 = _ps4.Contains(set);
        var reset = $"/reset?n={set.NpCommunicationId}&u={set.UserId}&p={(ps4 ? 4 : 5)}";
        try { await WebAsync(reset, Array.Empty<byte>()); }
        catch (IOException ex) when (ex.Message.StartsWith("could not keep"))
        {
            if (!await ConfirmAsync($"The trophy files of {set.GameName} may be damaged and could not be reset normally. Delete them and reset anyway? This cannot be undone.")) return;
            await WebAsync(reset + "&x=1", Array.Empty<byte>());
        }
        if (ps4)
        {
            _live.Remove(LiveKey(set));
            if (File.Exists(CachePath(set))) File.Delete(CachePath(set));
        }
        Log("Reset done. Reopen the game; restart the console only if it still shows the old trophies.");
        await LoadSetsAsync();
    });

    private async void Lock_Click(object? sender, RoutedEventArgs e)
    {
        if (sender is Button { DataContext: PS5Trophy t })
            await Run(async () =>
            {
                if (Selected() is not { } set) return;
                if (_ps4.Contains(set)) await Ps4LockAsync(set, t.Id, $"\"{t.ShownName}\"");
                else await Ps5LockAsync(set, new List<PS5Trophy> { t });
            });
    }

    private bool _stop;

    private void ShowPicked()
    {
        if (SetList.SelectedItem is not PS5TrophySet set) { PickBar.IsVisible = false; return; }
        PickBar.IsVisible = set.Trophies.Any(t => t.Grade.Length > 0);   // not until the names are read
        int count = set.Trophies.Count(t => t.Picked);
        bool running = _running.Contains(set.NpCommunicationId), ps4 = _ps4.Contains(set);
        PickAllButton.Content = Matching(set.Trophies) is { Count: > 0 } list && list.All(t => t.Picked) ? "Clear selection" : "Select all";
        PickCount.Text = $"{count} selected";
        PickUnlockButton.IsVisible = PickLockButton.IsVisible = PickDateButton.IsVisible = PickSetDateButton.IsVisible = PickScrambleButton.IsVisible = count > 0;
        // gray out whatever has nothing to work on in the current selection
        var picked = PickedIn(set);
        var earned = picked.Where(t => t.StateKnown && t.IsUnlocked).ToList();
        PickUnlockButton.IsEnabled = running &&
            picked.Any(t => !t.NeedsUpdate && t.Grade != "P" && (t.NotOnConsole || !(t.StateKnown && t.IsUnlocked)));
        PickLockButton.IsEnabled = ps4     // PS5 locking closes the game itself
            ? running && picked.Any(t => t.Ps4Live && t.Grade != "P" && (t.NotCounted || (t.StateKnown && t.IsUnlocked)))
            : earned.Any(t => t.Grade != "P");
        PickSetDateButton.IsEnabled = PickScrambleButton.IsEnabled = earned.Count > 0;
        PickDateButton.IsEnabled = earned.Any(t => t.UnlockedTime != null);
    }

    private void Pick_Click(object? sender, RoutedEventArgs e) => ShowPicked();

    // A click anywhere on the row ticks it; the buttons and the box keep their own action.
    private void Row_Released(object? sender, PointerReleasedEventArgs e)
    {
        if (e.InitialPressMouseButton != MouseButton.Left || sender is not Control { DataContext: PS5Trophy t } row) return;
        // dragged off the row before letting go
        if (!new Rect(row.Bounds.Size).Contains(e.GetPosition(row))) return;
        for (var v = e.Source as Visual; v != null && v != sender; v = v.GetVisualParent())
            if (v is Button or CheckBox) return;
        t.Picked = !t.Picked;
        ShowPicked();
    }

    // Redraws the open game's trophies without jumping back to the top.
    private void Reshow(PS5TrophySet set)
    {
        ShowSections(set);
        var scroll = TrophyList.FindDescendantOfType<ScrollViewer>();
        var at = scroll?.Offset ?? default;
        TrophyList.ItemsSource = null;
        TrophyList.ItemsSource = Matching(set.Trophies);
        if (scroll != null)
            Avalonia.Threading.Dispatcher.UIThread.Post(() => scroll.Offset = at, Avalonia.Threading.DispatcherPriority.Loaded);
    }

    // The trophies the search box lets through. A covered trophy is not matched by its real name.
    private List<PS5Trophy>? Matching(IEnumerable<PS5Trophy>? trophies)
    {
        var text = TrophySearch.Text ?? "";
        var section = SectionBox.SelectedIndex > 0 ? (SectionBox.SelectedItem as SectionItem)?.Key : null;
        var list = trophies?.Where(t => t.Matches(text) && (section == null || SectionName(t) == section));
        // the same orders as the console's own trophy list, without rarity (that comes from PSN)
        list = OrderBox?.SelectedIndex switch
        {
            1 => list?.OrderBy(t => t.StateKnown && t.IsUnlocked),
            2 => list?.OrderByDescending(t => t.StateKnown && t.IsUnlocked ? t.UnlockedTime : null),
            3 => list?.OrderBy(t => "PGSB".IndexOf(t.Grade, StringComparison.Ordinal)),
            _ => list,
        };
        return list?.ToList();
    }

    // Base game and add-on sections; the picker only shows for games that have more than one.
    private static string SectionName(PS5Trophy t) => string.IsNullOrEmpty(t.GroupId) || t.GroupId == "default" ? "Base"
        : int.TryParse(t.GroupId, out int n) ? $"Section {n}" : t.GroupId;

    private string _sections = "";
    private bool _fillingSections;

    private sealed record SectionItem(string Key, string Label)
    {
        public override string ToString() => Label;
    }

    private void ShowSections(PS5TrophySet? set)
    {
        var trophies = set?.Trophies.ToList() ?? new List<PS5Trophy>();
        var list = trophies.Select(SectionName).Distinct().ToList();
        foreach (var t in trophies)
        {
            var section = SectionName(t);
            t.GroupDisplay = list.Count < 2 ? "" : section == "Base" ? set!.GameName : section;
        }
        var game = set == null ? "" : set.UserId + set.NpCommunicationId + "|";
        // "name (earned/total)", or only the total while some states are unknown
        string Label(string name, List<PS5Trophy> x) =>
            x.All(t => t.StateKnown) ? $"{name} ({x.Count(t => t.IsUnlocked)}/{x.Count})" : $"{name} ({x.Count})";
        var items = list.Select(k => new SectionItem(k, Label(k == "Base" ? set!.GameName : k,
            trophies.Where(t => SectionName(t) == k).ToList()))).ToList();
        items.Insert(0, new SectionItem("", Label("All sections", trophies)));
        var key = game + string.Join("\n", items);
        SectionBox.IsVisible = list.Count > 1;
        if (key == _sections) return;
        var was = game.Length > 0 && _sections.StartsWith(game) ? (SectionBox.SelectedItem as SectionItem)?.Key : null;
        _sections = key;
        _fillingSections = true;
        SectionBox.ItemsSource = items;
        SectionBox.SelectedItem = items.FirstOrDefault(i => i.Key == was) ?? items[0];
        _fillingSections = false;
    }

    private void Section_Changed(object? sender, SelectionChangedEventArgs e)
    {
        if (_fillingSections || SetList.SelectedItem is not PS5TrophySet set) return;
        TrophyList.ItemsSource = Matching(set.Trophies);
        ShowPicked();
    }

    private void Order_Changed(object? sender, SelectionChangedEventArgs e)
    {
        if (TrophyList == null || SetList?.SelectedItem is not PS5TrophySet set) return;
        TrophyList.ItemsSource = Matching(set.Trophies);
        ShowPicked();
    }

    private void TrophySearch_Changed(object? sender, TextChangedEventArgs e)
    {
        if (SetList.SelectedItem is not PS5TrophySet set) return;
        TrophyList.ItemsSource = Matching(set.Trophies);
        ShowPicked();
    }

    private void PickAll_Click(object? sender, RoutedEventArgs e)
    {
        if (SetList.SelectedItem is not PS5TrophySet set) return;
        var shown = Matching(set.Trophies)!;
        bool all = shown.Any(t => !t.Picked);
        foreach (var t in shown) t.Picked = all;
        ShowPicked();
    }

    private void Stop_Click(object? sender, RoutedEventArgs e) => _stop = true;

    private List<PS5Trophy> PickedIn(PS5TrophySet set) => set.Trophies.Where(t => t.Picked).ToList();

    // Ticked trophies are unlocked one at a time, 2 seconds apart.
    private async void UnlockPicked_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        bool ps4 = _ps4.Contains(set);
        var todo = PickedIn(set).Where(t => !t.NeedsUpdate && t.Grade != "P" && !(t.StateKnown && t.IsUnlocked)).ToList();
        await UnlockListAsync(set, todo);
    });

    private async Task UnlockListAsync(PS5TrophySet set, List<PS5Trophy> todo)
    {
        bool ps4 = _ps4.Contains(set);
        if (todo.Count == 0) { Log("Nothing to unlock"); return; }
        await UpdateRunningAsync();
        if (!_running.Contains(set.NpCommunicationId)) { Log($"Start {set.GameName} on the PS5 first"); return; }
        if (!await ConfirmAsync($"Unlock {todo.Count} trophies in {set.GameName}, one at a time? Keep the console offline from PSN.")) return;
        await KeepOriginalAsync(set);
        int done = 0;
        _stop = false;
        StopButton.IsVisible = true;
        try
        {
            foreach (var t in todo)
            {
                if (_stop) break;
                await UpdateRunningAsync();
                if (!_running.Contains(set.NpCommunicationId)) { Log("The game is no longer running"); break; }
                var (ok, message) = await _ps5.TrophyUnlockAsync(ps4 ? $"probe:ps4unlock:{t.Id}{Which(set)}{Who(set)}" : $"unlock:{t.Id}{Who(set)}");
                if (!ok || !(ps4 ? System.Text.RegularExpressions.Regex.IsMatch(message, @"\b0 still locked") : message.Contains(" ok=1 fail=0 ")))
                {
                    Log($"Stopped at \"{t.ShownName}\": {message}. Close the game, open it again, then unlock the rest.");
                    break;
                }
                done++;
                Log($"Unlocked {done} of {todo.Count}: {t.ShownName}");
                if (done < todo.Count) await Task.Delay(2000);
            }
        }
        finally { StopButton.IsVisible = false; }
        await Task.Delay(ps4 ? 8000 : 1000);
        await LoadSetsAsync();
    }

    private async void LockPicked_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        var todo = PickedIn(set).Where(t => t.Grade != "P" && (t.NotCounted || (t.StateKnown && t.IsUnlocked))).ToList();
        if (!_ps4.Contains(set)) { await Ps5LockAsync(set, todo); return; }
        todo = todo.Where(t => t.Ps4Live).ToList();
        if (todo.Count == 0) { Log("Nothing selected can be locked"); return; }
        await UpdateRunningAsync();
        if (!_running.Contains(set.NpCommunicationId)) { Log($"Start {set.GameName} on the PS5 first"); return; }
        if (!await ConfirmAsync($"Lock {todo.Count} trophies in {set.GameName}? Keep the console offline from PSN.")) return;
        await KeepOriginalAsync(set);
        int done = 0;
        foreach (var t in todo)
        {
            var (ok, message) = await _ps5.TrophyUnlockAsync($"probe:ps4lock:{set.NpCommunicationId}:{t.Id}{Who(set)}");
            if (!ok || message.StartsWith("pid=")) { Log($"Lock of \"{t.ShownName}\" failed: {message}"); break; }
            done++;
            await Task.Delay(1000);
        }
        Log($"Locked {done} of {todo.Count}");
        await Task.Delay(8000);
        await LoadSetsAsync();
    });

    private async Task Ps5LockAsync(PS5TrophySet set, List<PS5Trophy> picked)
    {
        var todo = picked.Where(t => t.Grade != "P" && t.StateKnown && t.IsUnlocked).ToList();
        if (todo.Count == 0) { Log("Nothing selected can be locked"); return; }
        var what = todo.Count == 1 ? $"\"{todo[0].ShownName}\"" : $"{todo.Count} trophies";
        if (!await ConfirmAsync($"Lock {what} in {set.GameName}? A running game is closed.")) return;
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        var list = string.Join(",", todo.Select(t => $"{t.Id}{t.Grade}"));
        var (ok, message) = await _ps5.TrophyUnlockAsync($"probe:ps5lock:{set.NpCommunicationId}:{set.UserId}:{list}");
        Log(ok ? message : $"Lock failed: {message}");
        if (ok) await LoadSetsAsync();
    }

    private async void RemoveDate_Click(object? sender, RoutedEventArgs e)
    {
        if (sender is Button { DataContext: PS5Trophy t })
            await Run(async () => { if (Selected() is { } set) await RemoveDatesAsync(set, new List<PS5Trophy> { t }); });
    }

    private async void RemoveDatePicked_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is { } set) await RemoveDatesAsync(set, PickedIn(set));
    });

    private async void SetDate_Click(object? sender, RoutedEventArgs e)
    {
        if (sender is Button { DataContext: PS5Trophy t })
            await Run(async () => { if (Selected() is { } set) await SetDatesAsync(set, new List<PS5Trophy> { t }); });
    }

    private async void SetDatePicked_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is { } set) await SetDatesAsync(set, PickedIn(set));
    });

    // The platinum is always the latest: what its date has to respect.
    private static (DateTime After, DateTime Before) PlatinumLimits(PS5TrophySet set, List<PS5Trophy> todo)
    {
        var rest = set.Trophies.Where(t => t.IsUnlocked && t.UnlockedTime != null && !todo.Contains(t)).ToList();
        if (todo.Any(t => t.Grade == "P"))
            return (rest.Where(t => t.Grade != "P").Select(t => t.UnlockedTime!.Value).DefaultIfEmpty(DateTime.MinValue).Max(), DateTime.MaxValue);
        return (DateTime.MinValue, rest.FirstOrDefault(t => t.Grade == "P")?.UnlockedTime ?? DateTime.MaxValue);
    }

    private const int MaxGap = 525600;   // a year, in minutes
    private const string TooEarly = "Use a date in 2000 or later";
    private static readonly DateTime Year2000 = DateTimeOffset.FromUnixTimeSeconds(946684800).LocalDateTime;
    private static string Shown(DateTime t) => t.ToString("MM/dd/yyyy, hh:mm:ss tt", CultureInfo.InvariantCulture);
    private static string NeedsAfter(DateTime t) => "The platinum must be the latest. Another trophy is dated " + Shown(t);
    private static DateTime Seconds(DateTime t) => t.AddTicks(-(t.Ticks % TimeSpan.TicksPerSecond));

    // Several trophies get one gap between each, platinum last: forward from the chosen time,
    // or back from it when that would pass the console's clock or an existing platinum.
    private async Task SetDatesAsync(PS5TrophySet set, List<PS5Trophy> picked)
    {
        var todo = picked.Where(t => t.StateKnown && t.IsUnlocked).ToList();
        if (todo.Count == 0) { Log("Nothing selected is unlocked"); return; }
        var what = todo.Count == 1 ? $"\"{todo[0].ShownName}\"" : $"{todo.Count} trophies";
        var start = todo[0].UnlockedTime ?? DateTime.Now;
        var order = todo.OrderBy(t => t.Grade == "P" ? 1 : 0).ToList();
        var note = order.Count > 1 ? " If they would run past the current time, they count back from this time instead." : "";
        var chosen = await AskDateAsync($"Set the unlock date of {what} in {set.GameName}. A running game is closed.{note}", start, todo.Count, await ConsoleClockAsync(), PlatinumLimits(set, todo));
        if (chosen is not { } answer) return;
        var (first, gap, back) = answer;
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        var command = _ps4.Contains(set) ? "probe:trpdate" : "probe:trpdate5";
        long us = first.ToUniversalTime().Ticks / 10;
        var (ok, message) = await _ps5.TrophyUnlockAsync($"{command}:{us}:0:{set.NpCommunicationId}:{set.UserId}:{string.Join(",", order.Select((t, i) => $"{t.Id}+{i * gap * 60}"))}");
        Log(ok ? message : $"Set date failed: {message}");
        if (!ok) return;
        // show the new dates without reading the list again (a PS4 read attaches to the system UI)
        for (int i = 0; i < order.Count; i++) order[i].UnlockedTime = first.AddMinutes((double)i * gap);
        RememberDates(set, order);
        Reshow(set);
        if (back) Log("Counted back from the chosen time");
    }

    // The console's clock: no unlock date may be later than it.
    private async Task<DateTime> ConsoleClockAsync() => DateTimeOffset.FromUnixTimeSeconds(long.Parse(
        System.Text.Encoding.ASCII.GetString(await WebAsync("/now", Array.Empty<byte>())), CultureInfo.InvariantCulture)).LocalDateTime;

    private static string Ahead(DateTime clock) => "That is ahead of the console's clock (" + clock.ToString("MM/dd/yyyy, hh:mm:ss tt", CultureInfo.InvariantCulture) + ")";

    // Date, time and AM / PM boxes, laid out like the web page's.
    private static Func<DateTime?> DateFields(StackPanel panel, DateTime start)
    {
        var date = new TextBox { Text = start.ToString("MM/dd/yyyy", CultureInfo.InvariantCulture) };
        var time = new TextBox { Text = start.ToString("hh:mm:ss", CultureInfo.InvariantCulture) };
        var ampm = new ComboBox { ItemsSource = new[] { "AM", "PM" }, SelectedIndex = start.Hour < 12 ? 0 : 1, MinWidth = 90 };
        panel.Children.Add(new TextBlock { Text = "Date (MM/DD/YYYY)" });
        panel.Children.Add(date);
        var row = new Grid { ColumnDefinitions = new ColumnDefinitions("*,Auto"), RowDefinitions = new RowDefinitions("Auto,Auto"), ColumnSpacing = 10, RowSpacing = 4 };
        var label = new TextBlock { Text = "AM / PM" };
        Grid.SetColumn(label, 1);
        Grid.SetRow(time, 1);
        Grid.SetRow(ampm, 1);
        Grid.SetColumn(ampm, 1);
        row.Children.Add(new TextBlock { Text = "Time (hh:mm:ss)" });
        row.Children.Add(label);
        row.Children.Add(time);
        row.Children.Add(ampm);
        panel.Children.Add(row);
        return () => DateTime.TryParseExact($"{date.Text?.Trim()} {time.Text?.Trim()} {ampm.SelectedItem}", new[] { "M/d/yyyy h:mm:ss tt", "M/d/yyyy h:mm tt" },
            CultureInfo.InvariantCulture, DateTimeStyles.AssumeLocal | DateTimeStyles.AllowWhiteSpaces, out var d) ? d : null;
    }

    private async Task<(DateTime, int, bool)?> AskDateAsync(string message, DateTime start, int count, DateTime clock, (DateTime After, DateTime Before) plat)
    {
        bool several = count > 1;
        var gap = new TextBox { Text = "5" };
        var error = new TextBlock { TextWrapping = Avalonia.Media.TextWrapping.Wrap, Foreground = Avalonia.Media.Brush.Parse("#FF8A80") };
        var yes = new Button { Content = "Yes", IsDefault = true };
        var no = new Button { Content = "No", IsCancel = true };
        var panel = new StackPanel { Margin = new Avalonia.Thickness(20), Spacing = 10 };
        panel.Children.Add(new TextBlock { Text = message, TextWrapping = Avalonia.Media.TextWrapping.Wrap });
        var read = DateFields(panel, start);
        if (several)
        {
            panel.Children.Add(new TextBlock { Text = "Minutes between trophies" });
            panel.Children.Add(gap);
        }
        panel.Children.Add(error);
        panel.Children.Add(new StackPanel { Orientation = Avalonia.Layout.Orientation.Horizontal, Spacing = 8, Children = { yes, no } });
        var dialog = new Window
        {
            Title = "Set date", Width = 440, SizeToContent = SizeToContent.Height,
            WindowStartupLocation = WindowStartupLocation.CenterOwner, CanResize = false, Content = panel,
        };
        (DateTime, int, bool)? result = null;
        yes.Click += (_, _) =>
        {
            if (read() is not { } moment)
                error.Text = "Use MM/DD/YYYY and hh:mm:ss";
            else if (!int.TryParse(gap.Text, out int minutes) || minutes < 0 || minutes > MaxGap)
                error.Text = $"Gap must be 0 to {MaxGap} minutes";
            else if (moment < Year2000)
                error.Text = TooEarly;
            else if (Seconds(moment) > clock)
                error.Text = Ahead(clock);
            else
            {
                var at = Seconds(moment);
                var limit = plat.Before < clock ? plat.Before : clock;
                if (at > limit) { error.Text = $"That is later than the platinum ({Shown(plat.Before)}). Include the platinum or pick an earlier time"; return; }
                int step = several ? minutes : 0;
                var span = TimeSpan.FromMinutes((double)(count - 1) * step);
                bool back = at + span > limit;
                var first = back ? at - span : at;
                if (first < Year2000) { error.Text = "These would start before 2000. Use a smaller gap or a later time"; return; }
                if (first + span < Seconds(plat.After)) { error.Text = NeedsAfter(plat.After); return; }
                result = (first, step, back);
                dialog.Close();
            }
        };
        no.Click += (_, _) => dialog.Close();
        await dialog.ShowDialog(this);
        return result;
    }

    private async void ScramblePicked_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is { } set) await ScrambleDatesAsync(set, PickedIn(set));
    });

    // Random unlock times between two dates, never ahead of the console's clock.
    private async Task ScrambleDatesAsync(PS5TrophySet set, List<PS5Trophy> picked)
    {
        var todo = picked.Where(t => t.StateKnown && t.IsUnlocked).ToList();
        if (todo.Count == 0) { Log("Nothing selected is unlocked"); return; }
        var now = await ConsoleClockAsync();
        long clock = new DateTimeOffset(now).ToUnixTimeSeconds();
        var plat = PlatinumLimits(set, todo);
        var chosen = await AskRangeAsync($"Give {(todo.Count == 1 ? "1 trophy" : $"{todo.Count} trophies")} in {set.GameName} random unlock dates. A running game is closed.", now.Date.AddDays(-7), now, plat);
        if (chosen is not { } range) return;
        long lo = new DateTimeOffset(range.From).ToUnixTimeSeconds(), hi = Math.Min(new DateTimeOffset(range.To).ToUnixTimeSeconds(), clock);
        if (plat.Before != DateTime.MaxValue) hi = Math.Min(hi, new DateTimeOffset(plat.Before).ToUnixTimeSeconds());
        var offsets = todo.Select(_ => Random.Shared.NextInt64(hi - lo)).OrderBy(x => x).ToList();
        if (plat.After != DateTime.MinValue)
        {
            long floor = new DateTimeOffset(plat.After).ToUnixTimeSeconds() - lo;
            if (offsets[^1] < floor) offsets[^1] = Random.Shared.NextInt64(floor, hi - lo + 1);
        }
        // shuffled, with the platinum last
        var order = todo.OrderBy(t => t.Grade == "P" ? 2.0 : Random.Shared.NextDouble()).ToList();
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        var command = _ps4.Contains(set) ? "probe:trpdate" : "probe:trpdate5";
        long us = (lo + 62135596800L) * 1_000_000L;
        var (ok, message) = await _ps5.TrophyUnlockAsync($"{command}:{us}:0:{set.NpCommunicationId}:{set.UserId}:{string.Join(",", order.Select((t, i) => $"{t.Id}+{offsets[i]}"))}");
        Log(ok ? message : $"Scramble failed: {message}");
        if (!ok) return;
        for (int i = 0; i < order.Count; i++) order[i].UnlockedTime = DateTimeOffset.FromUnixTimeSeconds(lo + offsets[i]).LocalDateTime;
        RememberDates(set, order);
        Reshow(set);
    }

    private async Task<(DateTime From, DateTime To)?> AskRangeAsync(string message, DateTime from, DateTime to, (DateTime After, DateTime Before) plat)
    {
        var error = new TextBlock { TextWrapping = Avalonia.Media.TextWrapping.Wrap, Foreground = Avalonia.Media.Brush.Parse("#FF8A80") };
        var yes = new Button { Content = "Yes", IsDefault = true };
        var no = new Button { Content = "No", IsCancel = true };
        var panel = new StackPanel { Margin = new Avalonia.Thickness(20), Spacing = 10 };
        panel.Children.Add(new TextBlock { Text = message, TextWrapping = Avalonia.Media.TextWrapping.Wrap });
        panel.Children.Add(new TextBlock { Text = "From:", FontWeight = Avalonia.Media.FontWeight.Bold });
        var readFrom = DateFields(panel, from);
        panel.Children.Add(new TextBlock { Text = "To:", FontWeight = Avalonia.Media.FontWeight.Bold });
        var readTo = DateFields(panel, to);
        panel.Children.Add(error);
        panel.Children.Add(new StackPanel { Orientation = Avalonia.Layout.Orientation.Horizontal, Spacing = 8, Children = { yes, no } });
        var dialog = new Window
        {
            Title = "Scramble dates", Width = 440, SizeToContent = SizeToContent.Height,
            WindowStartupLocation = WindowStartupLocation.CenterOwner, CanResize = false, Content = panel,
        };
        (DateTime, DateTime)? result = null;
        yes.Click += (_, _) =>
        {
            if (readFrom() is not { } a || readTo() is not { } b) error.Text = "Use MM/DD/YYYY and hh:mm:ss";
            else if (a < Year2000 || b < Year2000) error.Text = TooEarly;
            else if (a > to || b > to) error.Text = Ahead(to);
            else if (b <= a) error.Text = "From must be before To";
            else if (plat.Before <= a) error.Text = $"The platinum is dated {Shown(plat.Before)}. Include it or start the range earlier";
            else if (plat.After > b) error.Text = NeedsAfter(plat.After);
            else { result = (a, b); dialog.Close(); }
        };
        no.Click += (_, _) => dialog.Close();
        await dialog.ShowDialog(this);
        return result;
    }

    // Blanks the unlock date.
    private async Task RemoveDatesAsync(PS5TrophySet set, List<PS5Trophy> picked)
    {
        var todo = picked.Where(t => t.StateKnown && t.IsUnlocked && t.UnlockedTime != null).ToList();
        if (todo.Count == 0) { Log("Nothing selected has a date"); return; }
        var what = todo.Count == 1 ? $"\"{todo[0].ShownName}\"" : $"{todo.Count} trophies";
        if (!await ConfirmAsync($"Remove the unlock date from {what} in {set.GameName}? A running game is closed.")) return;
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        var command = _ps4.Contains(set) ? "probe:trpblank" : "probe:trpblank5";
        var (ok, message) = await _ps5.TrophyUnlockAsync($"{command}:{set.NpCommunicationId}:{set.UserId}:{string.Join(",", todo.Select(t => t.Id))}");
        Log(ok ? message : $"Remove date failed: {message}");
        if (ok) await LoadSetsAsync();
    }

    private async Task Ps4LockAsync(PS5TrophySet set, int? id, string what)
    {
        await UpdateRunningAsync();
        if (!_running.Contains(set.NpCommunicationId)) { Log($"Start {set.GameName} on the PS5 first"); return; }
        if (!await ConfirmAsync($"Lock {what} in {set.GameName}? Keep the console offline from PSN.")) return;
        await KeepOriginalAsync(set);
        var (ok, message) = await _ps5.TrophyUnlockAsync($"probe:ps4lock:{set.NpCommunicationId}:{(id == null ? "all" : id)}{Who(set)}");
        if (ok && message.StartsWith("pid=")) { Log("Load the new ps5_trophy_server.elf on the PS5 to lock PS4 trophies"); return; }
        Log(ok ? message : $"Lock failed: {message}");
        if (!ok) return;
        await Task.Delay(8000);
        await LoadSetsAsync();
    }

    private async void UnlockAll_Click(object? sender, RoutedEventArgs e) => await UnlockAsync(null, "all trophies");

    private async void Unlock_Click(object? sender, RoutedEventArgs e)
    {
        if (sender is Button { DataContext: PS5Trophy t }) await UnlockAsync(t.Id, $"\"{t.ShownName}\"");
    }

    private Task UnlockAsync(int? id, string what) => Run(async () =>
    {
        if (Selected() is not { } set) return;
        bool ps4 = _ps4.Contains(set);
        await UpdateRunningAsync();
        if (!_running.Contains(set.NpCommunicationId))
        {
            Log($"Start {set.GameName} on the PS5 first");
            return;
        }
        if (id == null)
        {
            int left = set.Trophies.Count(t => !t.NeedsUpdate && t.Grade != "P" && !(t.StateKnown && t.IsUnlocked));
            if (set.Trophies.Count > 0 && left == 0) { Log("Nothing left to unlock"); return; }
            if (left > 0) what = $"{left} locked trophies";
        }
        if (!await ConfirmAsync($"Unlock {what} in {set.GameName}? Keep the console offline from PSN.")) return;
        await KeepOriginalAsync(set);
        var before = ps4 ? null : await ReadStateAsync(set);
        var (ok, message) = await _ps5.TrophyUnlockAsync(ps4
            ? $"probe:ps4unlock:{(id == null ? "all" : id)}{Which(set)}{Who(set)}"
            : (id == null ? "unlock:all" : $"unlock:{id}") + Who(set));
        if (ok && ps4 && message.StartsWith("pid=")) { Log("Load ps5_trophy_server.elf on the PS5 to unlock PS4 trophies"); return; }
        Log(ok ? message : $"Unlock failed: {message}");
        if (!ok) return;
        if (before == null) await Task.Delay(8000);
        else await WaitForWriteAsync(set, before, id == null);
        if (before != null) LogStateChanges(set, before, await ReadStateAsync(set));
        await LoadSetsAsync();
        if (before != null && _sets.FirstOrDefault(s => s.UserId == set.UserId && s.NpCommunicationId == set.NpCommunicationId) is { } now)
            Log($"PS5 check: trophy file marks {now.EarnedCount}" +
                (id == null ? "" : $", trophy {id} {(now.Trophies.Any(t => t.Id == id && t.IsUnlocked) ? "unlocked" : "locked")}"));
    });

    // The console writes the trophy file a little after the unlock. Look for the
    // change and move on as soon as it is there; for many, once it stops changing.
    private async Task WaitForWriteAsync(PS5TrophySet set, Dictionary<string, byte[]> before, bool many)
    {
        var rel = $"trophy2/nobackup/data/{set.NpCommunicationId}/TRPTITLE.DAT";
        var remote = $"/user/home/{set.UserId}/{rel}";
        before.TryGetValue(rel, out var old);
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            byte[]? last = null;
            var local = Path.Combine(temp.FullName, "file");
            var clock = System.Diagnostics.Stopwatch.StartNew();
            while (clock.Elapsed.TotalSeconds < 10)
            {
                await Task.Delay(many ? 1000 : 300);
                if (!await ExistsAsync(remote) || !await _ps5.DownloadFileAsync(remote, local)) continue;
                var now = await File.ReadAllBytesAsync(local);
                bool changed = old == null || !now.AsSpan().SequenceEqual(old);
                if (changed && (!many || (last != null && now.AsSpan().SequenceEqual(last)))) return;
                last = now;
            }
        }
        finally { temp.Delete(true); }
    }

    // The PS5 game's trophy files and the console's record, to see what an unlock really changed.
    private async Task<Dictionary<string, byte[]>> ReadStateAsync(PS5TrophySet set)
    {
        var state = new Dictionary<string, byte[]>();
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            foreach (var rel in StateFiles(set.NpCommunicationId, false).Append(TrackerDb))
            {
                var local = Path.Combine(temp.FullName, "file");
                var remote = $"/user/home/{set.UserId}/{rel}";
                if (await ExistsAsync(remote) && await _ps5.DownloadFileAsync(remote, local))
                    state[rel] = await File.ReadAllBytesAsync(local);
            }
        }
        finally { temp.Delete(true); }
        return state;
    }

    private void LogStateChanges(PS5TrophySet set, Dictionary<string, byte[]> before, Dictionary<string, byte[]> after)
    {
        foreach (var rel in StateFiles(set.NpCommunicationId, false).Append(TrackerDb))
        {
            before.TryGetValue(rel, out var a);
            after.TryGetValue(rel, out var b);
            if (a == null && b == null) continue;   // this game does not use that file
            var result = a == null ? $"created, {b!.Length} bytes"
                : b == null ? "removed"
                : a.AsSpan().SequenceEqual(b) ? "unchanged"
                : $"changed, {a.Length} -> {b.Length} bytes, {a.Zip(b).Count(x => x.First != x.Second)} differ";
            Log($"PS5 check: {Path.GetFileName(rel)} {result}");
        }
    }

    // Adds console counts to the PS5 lists and adds every PS4 game.
    private async Task LoadConsoleRecordsAsync(List<PS5TrophySet> sets)
    {
        var users = (await _ps5.ListDirAsync("/user/home"))
            .Where(u => u.IsDirectory && !u.Name.StartsWith('.')).ToList();
        var names = await ProfileNamesAsync();
        string NameOf(string uid) => sets.FirstOrDefault(s => s.UserId == uid && s.UserName.Length > 0)?.UserName ?? names.GetValueOrDefault(uid, "");
        foreach (var user in users)
        {
            var temp = Directory.CreateTempSubdirectory("trophy");
            try
            {
                var local = Path.Combine(temp.FullName, "tracker.db");
                if (await DownloadTrackerAsync(user.Name, local))
                    _records[user.Name] = RecordCounts(local);
                if (File.Exists(local))
                    ReadTracker(local, user.Name, NameOf(user.Name), sets);
                await AddNewPs4Async(user.Name, sets);
            }
            catch (Exception ex) { Log($"Console record not read: {ex.Message}"); }
            finally { temp.Delete(true); }
        }
        AssignProfile(sets, users.Select(u => u.Name).ToList());
        foreach (var set in sets.Where(s => s.UserName.Length == 0)) set.UserName = NameOf(set.UserId);
    }

    // Names of profiles that have no PS5 trophies to read them from.
    private async Task<Dictionary<string, string>> ProfileNamesAsync()
    {
        try
        {
            using var doc = JsonDocument.Parse(await WebAsync("/records", Array.Empty<byte>()));
            Dictionary<string, string> Read(string key) =>
                doc.RootElement.GetProperty(key).EnumerateObject().ToDictionary(p => p.Name, p => p.Value.GetString() ?? "");
            _accounts = Read("accounts");
            return Read("names");
        }
        catch (Exception ex) { Log($"Profile names not read: {ex.Message}"); return new(); }
    }

    // PS4 games the console has not put in its database yet (first played since the last boot).
    private async Task AddNewPs4Async(string uid, List<PS5TrophySet> sets)
    {
        var data = $"/user/home/{uid}/trophy/data";
        foreach (var dir in await _ps5.ListDirAsync(data))
        {
            var npwr = dir.Name;
            if (!dir.IsDirectory || !npwr.StartsWith("NPWR") || sets.Any(s => s.IsPs4 && s.UserId == uid && s.NpCommunicationId == npwr)) continue;
            if (!await ExistsAsync($"{data}/{npwr}/trophy.img")) continue;
            var set = new PS5TrophySet
            {
                NpCommunicationId = npwr, GameName = npwr, IsPs4 = true, UserId = uid,
                UserName = sets.FirstOrDefault(s => s.UserId == uid && s.UserName.Length > 0)?.UserName ?? "",
            };
            sets.Add(set);
            _ps4.Add(set);
        }
    }

    // Those games get their title from the installed game.
    private async Task NameNewPs4Async(List<PS5TrophySet> sets)
    {
        foreach (var set in sets.Where(s => s.IsPs4 && s.GameName == s.NpCommunicationId))
        {
            if (!_installed.TryGetValue(set.NpCommunicationId, out var titleId)) continue;
            var temp = Directory.CreateTempSubdirectory("trophy");
            try
            {
                var local = Path.Combine(temp.FullName, "param.sfo");
                var remote = $"/system_data/priv/appmeta/{titleId}/param.sfo";
                if (await ExistsAsync(remote) && await _ps5.DownloadFileAsync(remote, local) && SfoTitle(await File.ReadAllBytesAsync(local)) is { } title)
                    set.GameName = title;
            }
            finally { temp.Delete(true); }
        }
    }

    private static string? SfoTitle(byte[] d)
    {
        if (d.Length < 20 || d[1] != 'P' || d[2] != 'S' || d[3] != 'F') return null;
        int keys = BitConverter.ToInt32(d, 8), data = BitConverter.ToInt32(d, 12), count = BitConverter.ToInt32(d, 16);
        for (int i = 0; i < count && 20 + (i + 1) * 16 <= d.Length; i++)
        {
            int at = 20 + i * 16, key = keys + BitConverter.ToUInt16(d, at);
            int len = BitConverter.ToInt32(d, at + 4), value = data + BitConverter.ToInt32(d, at + 12);
            if (key < 0 || key + 6 > d.Length || value < 0 || len < 0 || value + len > d.Length) continue;
            if (System.Text.Encoding.ASCII.GetString(d, key, 6) != "TITLE\0") continue;
            return System.Text.Encoding.UTF8.GetString(d, value, len).TrimEnd('\0');
        }
        return null;
    }

    // A list with no trophy files has no owner. Without one, every file path is
    // wrong: give it the profile whose original backup exists, else the main one.
    private static void AssignProfile(List<PS5TrophySet> sets, List<string> users)
    {
        var main = sets.Where(s => s.UserId.Length > 0).GroupBy(s => s.UserId)
            .OrderByDescending(g => g.Count()).FirstOrDefault()?.Key ?? users.FirstOrDefault();
        foreach (var set in sets.Where(s => s.UserId.Length == 0))
        {
            var uid = users.FirstOrDefault(u => FindOriginal(set.NpCommunicationId, u) != null) ?? main;
            if (uid == null) continue;
            set.UserId = uid;
            set.UserName = sets.FirstOrDefault(s => s.UserId == uid && s.UserName.Length > 0)?.UserName ?? "";
            set.NoData = true;
            set.StateKnown = true;
            foreach (var t in set.Trophies) { t.StateKnown = true; t.IsUnlocked = false; }
        }
    }

    private void ReadTracker(string path, string uid, string userName, List<PS5TrophySet> sets)
    {
        using var db = new SqliteConnection($"Data Source={path};Pooling=False");
        db.Open();
        using var cmd = db.CreateCommand();
        cmd.CommandText = "SELECT t.titleid, t.name, t.platinum_num + t.gold_num + t.silver_num + t.bronze_num, " +
            "IFNULL(r.unlocked_platinum_num + r.unlocked_gold_num + r.unlocked_silver_num + r.unlocked_bronze_num, 0) " +
            ", r.time_last_update, (SELECT nptitleid FROM id_bindings b WHERE b.titleid = t.titleid), IFNULL(r.progress, 0) " +
            "FROM titles t LEFT JOIN title_records r ON r.titleid = t.titleid";
        using var r = cmd.ExecuteReader();
        while (r.Read())
        {
            var key = r.GetString(0);
            bool ps4 = key.StartsWith("10:");
            var npwr = key[(key.IndexOf(':') + 1)..];
            var set = ps4 ? null : sets.FirstOrDefault(s => s.UserId == uid && s.NpCommunicationId == npwr);
            if (set == null && !ps4 && (set = sets.FirstOrDefault(s => s.UserId.Length == 0 && s.NpCommunicationId == npwr)) != null)
            {
                set.UserId = uid;
                set.UserName = userName;
                set.NoData = set.StateKnown = true;
                foreach (var t in set.Trophies) { t.StateKnown = true; t.IsUnlocked = false; }
            }
            if (set == null)
            {
                set = new PS5TrophySet { NpCommunicationId = npwr, GameName = r.GetString(1), IsPs4 = ps4, UserId = uid, UserName = userName };
                sets.Add(set);
                if (ps4) _ps4.Add(set);
            }
            set.ConsoleTotal = r.GetInt32(2);
            set.ConsoleEarned = set.TrackerEarned = r.GetInt32(3);
            set.Record = (r.GetInt32(3), r.GetInt32(6));
            if (set.TitleId.Length == 0 && !r.IsDBNull(5)) set.TitleId = r.GetString(5);
        }
    }

    // One zip with everything needed to work out where the console keeps its
    // trophy records: a full listing plus every trophy database.
    private async void Collect_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        Log("Collecting, this can take a few minutes...");
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            var listing = new List<string>();
            int saved = 0;
            var queue = new Queue<(string dir, int depth)>(new[] { ("/user/home", 0), ("/user/trophy", 0), ("/user/trophy2", 0), ("/system_data/priv", 0) });
            while (queue.Count > 0 && listing.Count < 20000)
            {
                var (dir, depth) = queue.Dequeue();
                foreach (var f in await _ps5.ListDirAsync(dir))
                {
                    if (f.Name is "." or "..") continue;
                    var full = $"{dir}/{f.Name}";
                    var lower = full.ToLowerInvariant();
                    // Under /user/home only the profile and trophy folders matter.
                    if (dir.StartsWith("/user/home/") && dir.Split('/').Length == 4 && !(f.Name.StartsWith("trophy") || f.Name == "np_uds")) continue;
                    listing.Add($"{(f.IsDirectory ? "D" : "F")} {f.Size,10} {f.Timestamp:u} {full}");
                    if (f.IsDirectory) { if (depth < 6) queue.Enqueue((full, depth + 1)); continue; }
                    bool database = lower.Contains("troph") && (lower.Contains(".db") || lower.EndsWith("trpsummary.dat"));
                    if (!database || f.Size > 64 * 1024 * 1024) continue;
                    var local = Path.Combine(temp.FullName, full.TrimStart('/'));
                    Directory.CreateDirectory(Path.GetDirectoryName(local)!);
                    if (await _ps5.DownloadFileAsync(full, local)) saved++;
                    else listing.Add($"DOWNLOAD FAILED {full}: {_ps5.LastError}");
                }
            }
            File.WriteAllLines(Path.Combine(temp.FullName, "listing.txt"), listing);
            var zip = Path.Combine(Storage.LogDir, "trophy_diagnostics.zip");
            Directory.CreateDirectory(Path.GetDirectoryName(zip)!);
            if (File.Exists(zip)) File.Delete(zip);
            ZipFile.CreateFromDirectory(temp.FullName, zip);
            Log($"{saved} database files and {listing.Count} entries saved to {zip}");
        }
        finally { temp.Delete(true); }
    });
}
