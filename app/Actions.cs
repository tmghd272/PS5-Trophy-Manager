using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text.Json;
using System.Threading.Tasks;
using Avalonia.Controls;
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
    private async Task EditTrackerAsync(PS5TrophySet set, string? backupDb)
    {
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            var local = Path.Combine(temp.FullName, "tracker.db");
            if (!await DownloadTrackerAsync(set.UserId, local)) return;
            using (var db = new SqliteConnection($"Data Source={local};Pooling=False"))
            {
                db.Open();
                using var cmd = db.CreateCommand();
                cmd.Parameters.AddWithValue("$id", TrackerKey(set.NpCommunicationId, _ps4.Contains(set)));
                if (backupDb != null)
                {
                    cmd.Parameters.AddWithValue("$bak", backupDb);
                    cmd.CommandText = "ATTACH DATABASE $bak AS bak; INSERT OR REPLACE INTO title_records SELECT * FROM bak.title_records WHERE titleid = $id";
                }
                else
                    cmd.CommandText = "UPDATE title_records SET unlocked_platinum_num = 0, unlocked_gold_num = 0, unlocked_silver_num = 0, unlocked_bronze_num = 0, progress = 0 WHERE titleid = $id";
                cmd.ExecuteNonQuery();
            }
            if (!await _ps5.UploadFileAsync(local, $"/user/home/{set.UserId}/{TrackerDb}"))
                throw new IOException($"Could not write the console's trophy database. {_ps5.LastError}");
        }
        finally { temp.Delete(true); }
    }

    // Sets one game's earned counts and percentage (platinum is not part of the percentage).
    private async Task WriteCountsAsync(PS5TrophySet set, int platinum, int gold, int silver, int bronze)
    {
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            var local = Path.Combine(temp.FullName, "tracker.db");
            if (!await DownloadTrackerAsync(set.UserId, local)) throw new IOException("Console trophy database not found");
            using (var db = new SqliteConnection($"Data Source={local};Pooling=False"))
            {
                db.Open();
                using var cmd = db.CreateCommand();
                cmd.CommandText = "UPDATE title_records SET unlocked_platinum_num = $p, unlocked_gold_num = $g, unlocked_silver_num = $s, unlocked_bronze_num = $b, " +
                    "progress = IFNULL((SELECT (90 * $g + 30 * $s + 15 * $b) * 100 / NULLIF(90 * gold_num + 30 * silver_num + 15 * bronze_num, 0) " +
                    "FROM titles WHERE titles.titleid = $id), 0) WHERE titleid = $id";
                cmd.Parameters.AddWithValue("$id", TrackerKey(set.NpCommunicationId, _ps4.Contains(set)));
                cmd.Parameters.AddWithValue("$p", platinum);
                cmd.Parameters.AddWithValue("$g", gold);
                cmd.Parameters.AddWithValue("$s", silver);
                cmd.Parameters.AddWithValue("$b", bronze);
                if (cmd.ExecuteNonQuery() == 0) throw new IOException("No record for this game");
            }
            if (!await _ps5.UploadFileAsync(local, $"/user/home/{set.UserId}/{TrackerDb}"))
                throw new IOException($"Could not write the console's trophy database. {_ps5.LastError}");
        }
        finally { temp.Delete(true); }
    }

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
            $"Revert {set.GameName} to how it was on {File.GetLastWriteTime(OriginalPath(set)):g}? A running game is closed.");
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
            ? Convert.ToHexString(s.TrpTitleData, 0x200, 8).ToLowerInvariant() : uid;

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
        // PS4 sets are locked by the system itself; their files are never deleted.
        if (_ps4.Contains(set)) { await Ps4LockAsync(set, null, "all trophies"); return; }
        if (!await ConfirmAsync($"Reset {set.GameName} to 0% for this profile? A running game is closed.")) return;
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        foreach (var rel in StateFiles(set.NpCommunicationId, _ps4.Contains(set)))
        {
            var remote = $"/user/home/{set.UserId}/{rel}";
            if (await ExistsAsync(remote) && !await _ps5.DeleteFileAsync(remote))
                throw new IOException($"Could not delete {remote}");
        }
        await EditTrackerAsync(set, null);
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
        PickBar.IsVisible = set.Trophies.Count > 0;
        int count = set.Trophies.Count(t => t.Picked);
        bool running = _running.Contains(set.NpCommunicationId), ps4 = _ps4.Contains(set);
        PickAllButton.Content = Matching(set.Trophies) is { Count: > 0 } list && list.All(t => t.Picked) ? "Clear selection" : "Select all";
        PickCount.Text = $"{count} selected";
        PickUnlockButton.IsVisible = PickLockButton.IsVisible = PickDateButton.IsVisible = PickSetDateButton.IsVisible = count > 0;
        PickUnlockButton.IsEnabled = running;
        PickLockButton.IsEnabled = !ps4 || running;     // PS5 locking closes the game itself
    }

    private void Pick_Click(object? sender, RoutedEventArgs e) => ShowPicked();

    // The trophies the search box lets through. A covered trophy is not matched by its real name.
    private List<PS5Trophy>? Matching(IEnumerable<PS5Trophy>? trophies)
    {
        var text = TrophySearch.Text ?? "";
        return trophies?.Where(t => t.Matches(text)).ToList();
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
        var todo = PickedIn(set).Where(t => t.Grade != "P" && !(t.StateKnown && t.IsUnlocked)).ToList();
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

    // Several trophies get the chosen time, then one gap later each, in list order.
    private async Task SetDatesAsync(PS5TrophySet set, List<PS5Trophy> picked)
    {
        var todo = picked.Where(t => t.StateKnown && t.IsUnlocked).ToList();
        if (todo.Count == 0) { Log("Nothing selected is unlocked"); return; }
        var what = todo.Count == 1 ? $"\"{todo[0].ShownName}\"" : $"{todo.Count} trophies";
        var start = todo[0].UnlockedTime ?? DateTime.Now;
        var chosen = await AskDateAsync($"Set the unlock date of {what} in {set.GameName}. A running game is closed.", start, todo.Count > 1);
        if (chosen is not { } answer) return;
        var (when, gap) = answer;
        if (!await CloseGamesAsync()) return;
        await KeepOriginalAsync(set);
        var command = _ps4.Contains(set) ? "probe:trpdate" : "probe:trpdate5";
        long us = when.ToUniversalTime().Ticks / 10;
        var (ok, message) = await _ps5.TrophyUnlockAsync($"{command}:{us}:{gap * 60_000_000L}:{set.NpCommunicationId}:{set.UserId}:{string.Join(",", todo.Select(t => t.Id))}");
        Log(ok ? message : $"Set date failed: {message}");
        if (!ok) return;
        // show the new dates without reading the list again (a PS4 read attaches to the system UI)
        for (int i = 0; i < todo.Count; i++) todo[i].UnlockedTime = when.AddMinutes((double)i * gap);
        var shown = TrophyList.ItemsSource;
        TrophyList.ItemsSource = null;
        TrophyList.ItemsSource = shown;
    }

    private async Task<(DateTime, int)?> AskDateAsync(string message, DateTime start, bool several)
    {
        var date = new TextBox { Text = start.ToString("MM/dd/yyyy", CultureInfo.InvariantCulture), PlaceholderText = "MM/DD/YYYY" };
        var time = new TextBox { Text = start.ToString("hh:mm:ss", CultureInfo.InvariantCulture), PlaceholderText = "hh:mm:ss" };
        var ampm = new ComboBox { ItemsSource = new[] { "AM", "PM" }, SelectedIndex = start.Hour < 12 ? 0 : 1, MinWidth = 90 };
        var gap = new TextBox { Text = "5" };
        var error = new TextBlock { TextWrapping = Avalonia.Media.TextWrapping.Wrap };
        var yes = new Button { Content = "Set date" };
        var no = new Button { Content = "Cancel" };
        var panel = new StackPanel { Margin = new Avalonia.Thickness(20), Spacing = 10 };
        panel.Children.Add(new TextBlock { Text = message, TextWrapping = Avalonia.Media.TextWrapping.Wrap });
        panel.Children.Add(new TextBlock { Text = "Date" });
        panel.Children.Add(date);
        panel.Children.Add(new TextBlock { Text = "Time" });
        var timeRow = new Grid { ColumnDefinitions = new ColumnDefinitions("*,Auto"), ColumnSpacing = 8 };
        Grid.SetColumn(ampm, 1);
        timeRow.Children.Add(time);
        timeRow.Children.Add(ampm);
        panel.Children.Add(timeRow);
        if (several)
        {
            panel.Children.Add(new TextBlock { Text = "Minutes between trophies" });
            panel.Children.Add(gap);
        }
        panel.Children.Add(error);
        panel.Children.Add(new StackPanel { Orientation = Avalonia.Layout.Orientation.Horizontal, Spacing = 8, HorizontalAlignment = Avalonia.Layout.HorizontalAlignment.Right, Children = { yes, no } });
        var dialog = new Window
        {
            Title = "Set date", Width = 440, SizeToContent = SizeToContent.Height,
            WindowStartupLocation = WindowStartupLocation.CenterOwner, CanResize = false, Content = panel,
        };
        (DateTime, int)? result = null;
        yes.Click += (_, _) =>
        {
            if (!DateTime.TryParseExact($"{date.Text?.Trim()} {time.Text?.Trim()} {ampm.SelectedItem}", new[] { "M/d/yyyy h:mm:ss tt", "M/d/yyyy h:mm tt" }, CultureInfo.InvariantCulture, DateTimeStyles.AssumeLocal | DateTimeStyles.AllowWhiteSpaces, out var when) || when.Year < 2000 || when.Year > 2090)
                error.Text = "Use MM/DD/YYYY and hh:mm:ss";
            else if (!int.TryParse(gap.Text, out int minutes) || minutes < 0 || minutes > 1440)
                error.Text = "Gap must be 0 to 1440 minutes";
            else { result = (when, minutes); dialog.Close(); }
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
            int left = set.Trophies.Count(t => t.Grade != "P" && !(t.StateKnown && t.IsUnlocked));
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
        AssignProfile(sets, users.Select(u => u.Name).ToList());
        foreach (var user in users)
        {
            var temp = Directory.CreateTempSubdirectory("trophy");
            try
            {
                var local = Path.Combine(temp.FullName, "tracker.db");
                if (await DownloadTrackerAsync(user.Name, local))
                    _records[user.Name] = RecordCounts(local);
                if (File.Exists(local))
                    ReadTracker(local, user.Name, sets.FirstOrDefault(s => s.UserId == user.Name)?.UserName ?? "", sets);
                await AddNewPs4Async(user.Name, sets);
            }
            catch (Exception ex) { Log($"Console record not read: {ex.Message}"); }
            finally { temp.Delete(true); }
        }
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
            ", r.time_last_update, (SELECT nptitleid FROM id_bindings b WHERE b.titleid = t.titleid) " +
            "FROM titles t LEFT JOIN title_records r ON r.titleid = t.titleid";
        using var r = cmd.ExecuteReader();
        while (r.Read())
        {
            var key = r.GetString(0);
            bool ps4 = key.StartsWith("10:");
            var npwr = key[(key.IndexOf(':') + 1)..];
            var set = ps4 ? null : sets.FirstOrDefault(s => s.UserId == uid && s.NpCommunicationId == npwr);
            if (set == null)
            {
                set = new PS5TrophySet { NpCommunicationId = npwr, GameName = r.GetString(1), IsPs4 = ps4, UserId = uid, UserName = userName };
                sets.Add(set);
                if (ps4) _ps4.Add(set);
            }
            set.ConsoleTotal = r.GetInt32(2);
            set.ConsoleEarned = set.TrackerEarned = r.GetInt32(3);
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
