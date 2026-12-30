using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text.Json;
using System.Threading.Tasks;
using Avalonia.Controls;
using Avalonia.Interactivity;
using Avalonia.Layout;
using static TrophyManager.PS5Protocol;

namespace TrophyManager;

// Every backup in one place: the zips on this PC and the ones stored on the console.
public partial class MainWindow
{
    private sealed record Saved(string Game, string Npwr, string User, string Account, bool Ps4, string When, string? Zip, string? Console);

    private bool _libraryOpen;

    private async void Backups_Click(object? sender, RoutedEventArgs e)
    {
        // A second click while the list is still loading or working must not open another window.
        if (_libraryOpen) return;
        _libraryOpen = true;
        try
        {
            while (await PickBackupActionAsync() is { } action)
                await Run(action.Do, needsConnection: action.NeedsConsole);
        }
        finally { _libraryOpen = false; }
    }

    // The same window, showing only the selected game and profile.
    private async void ManageBackups_Click(object? sender, RoutedEventArgs e)
    {
        if (_libraryOpen || Selected() is not { } set) return;
        _libraryOpen = true;
        try
        {
            while (await PickBackupActionAsync(set) is { } action)
                await Run(action.Do, needsConnection: action.NeedsConsole);
        }
        finally { _libraryOpen = false; }
    }

    private sealed record BackupAction(Func<Task> Do, bool NeedsConsole);

    private List<Saved> PcBackups()
    {
        var list = new List<Saved>();
        if (!Directory.Exists(BackupDir)) return list;
        foreach (var path in Directory.EnumerateFiles(BackupDir, "*.zip"))
        {
            try
            {
                using var zip = ZipFile.OpenRead(path);
                if (zip.GetEntry("manifest.json") is not { } entry) continue;
                using var stream = entry.Open();
                var m = JsonSerializer.Deserialize<Manifest>(stream)!;
                var when = path.EndsWith("_original.zip") ? "Original" : File.GetLastWriteTime(path).ToString("d MMM yyyy, h:mm tt", System.Globalization.CultureInfo.InvariantCulture);
                list.Add(new Saved(m.Game, m.Npwr, m.User, BackupAccount(zip, m) ?? "", m.Ps4, when, path, null));
            }
            catch (Exception ex) when (ex is IOException or InvalidDataException or JsonException or UnauthorizedAccessException)
            {
                Log($"Skipped {Path.GetFileName(path)}: {ex.Message}");
            }
        }
        return list;
    }

    private async Task<List<Saved>> ConsoleBackupsAsync()
    {
        var list = new List<Saved>();
        if (!_ps5.IsConnected) return list;
        try
        {
            var text = System.Text.Encoding.UTF8.GetString(await WebAsync("/allbackups"));
            foreach (var line in text.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                var p = line.Split('|');
                if (p.Length < 6) continue;
                var known = _sets.FirstOrDefault(s => s.NpCommunicationId == p[0] && s.UserId == p[1]);
                var game = known?.GameName ?? (p[5].Length > 0 ? p[5] : p[0]);
                var when = p[3] == "original" ? "Original"
                    : p[3] == "auto" ? "Automatic"
                    : DateTime.TryParseExact(p[3], "yyyyMMdd-HHmmss", null, System.Globalization.DateTimeStyles.None, out var t) ? t.ToString("d MMM yyyy, h:mm tt", System.Globalization.CultureInfo.InvariantCulture) : p[3];
                list.Add(new Saved(game, p[0], p[1], p[2], p[4] == "1", when, null, p[3]));
            }
        }
        catch (Exception ex) { Log($"Could not list the console's backups: {ex.Message}"); }
        return list;
    }

    private async Task<BackupAction?> PickBackupActionAsync(PS5TrophySet? only = null)
    {
        var rows = new StackPanel { Spacing = 10, Margin = new Avalonia.Thickness(16, 0, 16, 16) };
        var dialog = new Window
        {
            Title = only == null ? "Backup Library" : "Saved backups: " + only.GameName, Width = 720, Height = 640,
            WindowStartupLocation = WindowStartupLocation.CenterOwner,
        };
        Button Act(string label, Func<Task> run, bool console)
        {
            var button = new Button { Content = label, MinWidth = 90, HorizontalContentAlignment = HorizontalAlignment.Center };
            button.Click += (_, _) => dialog.Close(new BackupAction(run, console));
            return button;
        }
        // Ticked rows, and the buttons that work on all of them.
        var picks = new List<(CheckBox Box, Saved Item)>();
        List<Saved> Picked() => picks.Where(p => p.Box.IsChecked == true).Select(p => p.Item).ToList();
        var count = new TextBlock { Text = "0 selected", VerticalAlignment = VerticalAlignment.Center };
        var all = new Button { Content = "Select all" };
        var restore = new Button { Content = "Restore", IsEnabled = false };
        var copy = new Button { Content = "Copy to PC", IsEnabled = false };
        var delete = new Button { Content = "Delete", IsEnabled = false };
        var send = new Button { Content = "Copy to console", IsEnabled = false };
        void Update()
        {
            var picked = Picked();
            count.Text = $"{picked.Count} selected";
            all.Content = picks.Count > 0 && picked.Count == picks.Count ? "Select none" : "Select all";
            restore.IsEnabled = delete.IsEnabled = picked.Count > 0;
            copy.IsEnabled = picked.Any(b => b.Console != null);
            send.IsEnabled = _ps5.IsConnected && picked.Any(b => b.Zip != null);
        }
        all.Click += (_, _) =>
        {
            var on = Picked().Count < picks.Count;
            foreach (var p in picks) p.Box.IsChecked = on;
            Update();
        };
        restore.Click += (_, _) => { var l = Picked(); dialog.Close(new BackupAction(() => RestoreManyAsync(l), true)); };
        copy.Click += (_, _) => { var l = Picked().Where(b => b.Console != null).ToList(); dialog.Close(new BackupAction(() => CopyManyAsync(l), true)); };
        send.Click += (_, _) => { var l = Picked().Where(b => b.Zip != null).ToList(); dialog.Close(new BackupAction(() => SendManyAsync(l), true)); };
        delete.Click += (_, _) => { var l = Picked(); dialog.Close(new BackupAction(() => DeleteManyAsync(l), l.Any(b => b.Console != null))); };
        var bar = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Margin = new Avalonia.Thickness(16, 12), Children = { all, restore, copy, send, delete, count } };
        DockPanel.SetDock(bar, Dock.Top);
        dialog.Content = new DockPanel { Children = { bar, new ScrollViewer { Content = rows } } };
        // One card per game and profile, one line per backup.
        void Section(string title, List<Saved> list)
        {
            if (only != null) list = list.Where(b => b.Npwr == only.NpCommunicationId && b.User == only.UserId).ToList();
            rows.Children.Add(new TextBlock { Text = title.ToUpperInvariant(), FontSize = 12, Opacity = 0.6, FontWeight = Avalonia.Media.FontWeight.Bold, Margin = new Avalonia.Thickness(0, 8, 0, 0) });
            if (list.Count == 0) rows.Children.Add(new TextBlock { Text = "No backups", Opacity = 0.6 });
            foreach (var group in list.GroupBy(b => (b.Npwr, b.User)).OrderBy(g => g.First().Game, StringComparer.OrdinalIgnoreCase))
            {
                var first = group.First();
                var profile = ProfileLabel(first.User);
                if (first.Account.Length == 16 && !profile.Contains(first.Account)) profile += $" ({first.Account})";
                var card = new StackPanel { Spacing = 8 };
                // the same PS4 / PS5 tag as the game list
                var tag = new Border
                {
                    BorderThickness = new Avalonia.Thickness(1), BorderBrush = Avalonia.Media.Brushes.White,
                    CornerRadius = new Avalonia.CornerRadius(3), Padding = new Avalonia.Thickness(5, 0),
                    Margin = new Avalonia.Thickness(0, 0, 8, 0), VerticalAlignment = VerticalAlignment.Center,
                    Background = first.Ps4 ? Avalonia.Media.Brushes.Black : Avalonia.Media.Brushes.White,
                    Child = new TextBlock
                    {
                        Text = first.Ps4 ? "PS4" : "PS5", FontSize = 10, FontWeight = Avalonia.Media.FontWeight.Bold,
                        Foreground = first.Ps4 ? Avalonia.Media.Brushes.White : Avalonia.Media.Brushes.Black,
                    },
                };
                DockPanel.SetDock(tag, Dock.Left);
                var name = new TextBlock { Text = first.Game, FontSize = 15, FontWeight = Avalonia.Media.FontWeight.Bold, TextWrapping = Avalonia.Media.TextWrapping.Wrap };
                card.Children.Add(new DockPanel { Children = { tag, name } });
                card.Children.Add(new TextBlock { Text = profile, FontSize = 12, Opacity = 0.6, Margin = new Avalonia.Thickness(0, -6, 0, 0) });
                foreach (var b in group.OrderByDescending(b => b.Zip != null ? File.GetLastWriteTime(b.Zip).ToString("s") : b.Console))
                {
                    var box = new CheckBox { Content = b.When };
                    box.IsCheckedChanged += (_, _) => Update();
                    picks.Add((box, b));
                    var actions = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
                    actions.Children.Add(Act("Restore", () => RestoreSavedAsync(b), true));
                    if (b.Console != null) actions.Children.Add(Act("Copy to PC", () => CopyToPcAsync(b), true));
                    if (b.Zip != null && _ps5.IsConnected) actions.Children.Add(Act("Copy to console", () => SendToConsoleAsync(b), true));
                    actions.Children.Add(Act("Delete", () => DeleteSavedAsync(b), b.Console != null));
                    DockPanel.SetDock(actions, Dock.Right);
                    card.Children.Add(new DockPanel { Children = { actions, box } });
                }
                rows.Children.Add(new Border
                {
                    Child = card, Padding = new Avalonia.Thickness(14, 12), CornerRadius = new Avalonia.CornerRadius(8),
                    Background = Avalonia.Media.Brush.Parse("#18808080"),
                });
            }
        }
        Section("On this PC", PcBackups());
        if (_ps5.IsConnected) Section("On the console", await ConsoleBackupsAsync());
        else rows.Children.Add(new TextBlock { Text = "Connect to see the console's backups." });
        return await dialog.ShowDialog<BackupAction?>(this);
    }

    private static string Ids(Saved b) => $"?n={b.Npwr}&u={b.User}&p={(b.Ps4 ? 4 : 5)}&b={b.Console}";

    private async Task RestoreSavedAsync(Saved b, bool asked = false)
    {
        if (b.Zip != null)
        {
            // Into the selected game's profile when it is the same game, else the profile it came from.
            var set = Selected() is { } s && s.NpCommunicationId == b.Npwr
                ? s : _sets.FirstOrDefault(x => x.NpCommunicationId == b.Npwr && x.UserId == b.User);
            if (set == null)
            {
                set = new PS5TrophySet { NpCommunicationId = b.Npwr, UserId = b.User, GameName = b.Game, NoData = true };
                if (b.Ps4) _ps4.Add(set);
            }
            await RestoreAsync(set, b.Zip, $"Restore the {b.When} backup of {b.Game}? A running game is closed.", asked);
            return;
        }
        if (!asked && !await ConfirmAsync($"Restore the {b.When} backup of {b.Game}? A running game is closed.")) return;
        if (!await CloseGamesAsync()) return;
        await WebAsync("/restore" + Ids(b));
        Log("Trophies restored. Reopen the game to load them.");
        await LoadSetsAsync();
    }

    private async Task RestoreManyAsync(List<Saved> list)
    {
        if (list.GroupBy(b => (b.Npwr, b.User)).Any(g => g.Count() > 1))
        {
            await ConfirmAsync("Select only one backup per game to restore.");
            return;
        }
        if (!await ConfirmAsync($"Restore {list.Count} selected? A running game is closed.")) return;
        foreach (var b in list) await RestoreSavedAsync(b, asked: true);
    }

    private async Task CopyManyAsync(List<Saved> list)
    {
        foreach (var b in list) await CopyToPcAsync(b);
    }

    private async Task DeleteManyAsync(List<Saved> list)
    {
        var originals = list.Count(b => b.When == "Original");
        var warning = originals > 0 ? $" {originals} of them are originals, so Revert will no longer work for those." : "";
        if (!await ConfirmAsync($"Delete {list.Count} selected? This cannot be undone.{warning}")) return;
        foreach (var b in list) await DeleteSavedAsync(b, asked: true);
    }

    private async Task CopyToPcAsync(Saved b)
    {
        var temp = Directory.CreateTempSubdirectory("trophy");
        try
        {
            List<string> files = new(), missing = new();
            foreach (var rel in StateFiles(b.Npwr, b.Ps4).Append("tracker.db"))
            {
                byte[] data;
                try { data = await WebAsync("/file" + Ids(b) + "&f=" + rel.Replace('/', '_')); }
                catch (IOException) { if (rel != "tracker.db") missing.Add(rel); continue; }
                var local = Path.Combine(temp.FullName, rel);
                Directory.CreateDirectory(Path.GetDirectoryName(local)!);
                await File.WriteAllBytesAsync(local, data);
                if (rel != "tracker.db") files.Add(rel);
            }
            if (files.Count == 0) throw new IOException("That backup has no trophy files");
            var account = b.Account.Length == 16 ? b.Account : AccountId(b.User);
            File.WriteAllText(Path.Combine(temp.FullName, "manifest.json"), JsonSerializer.Serialize(
                new Manifest(b.Game, b.Npwr, b.User, b.Ps4, files.ToArray(), missing.ToArray(),
                    File.Exists(Path.Combine(temp.FullName, "tracker.db")), null, account)));
            Directory.CreateDirectory(BackupDir);
            var zip = Path.Combine(BackupDir, $"{b.Npwr}_{account}_{DateTime.Now:yyyyMMdd-HHmmss}_console.zip");
            ZipFile.CreateFromDirectory(temp.FullName, zip);
            Log($"Saved {zip}");
        }
        finally { temp.Delete(true); }
    }

    private async Task SendManyAsync(List<Saved> list)
    {
        foreach (var b in list) await SendToConsoleAsync(b);
    }

    // A PC backup becomes a dated backup on the console; nothing is restored.
    private async Task SendToConsoleAsync(Saved b)
    {
        using var zip = ZipFile.OpenRead(b.Zip!);
        var files = StateFiles(b.Npwr, b.Ps4).Append("tracker.db").Where(rel => zip.GetEntry(rel) != null).ToList();
        if (files.All(rel => rel == "tracker.db")) throw new IOException("That backup has no trophy files");
        // the profile it came from, else one on this console that has the game
        var user = (_sets.FirstOrDefault(s => s.NpCommunicationId == b.Npwr && s.UserId == b.User)
                    ?? _sets.FirstOrDefault(s => s.NpCommunicationId == b.Npwr))?.UserId ?? b.User;
        var ids = $"?n={b.Npwr}&u={user}&p={(b.Ps4 ? 4 : 5)}&b={File.GetLastWriteTime(b.Zip!):yyyyMMdd-HHmmss}";
        await WebAsync("/put" + ids + "&f=clear");
        foreach (var rel in files)
        {
            using var data = new MemoryStream();
            using (var source = zip.GetEntry(rel)!.Open()) await source.CopyToAsync(data);
            await WebAsync("/put" + ids + "&f=" + rel.Replace('/', '_'), data.ToArray());
        }
        Log($"Copied to the console: {b.Game}, {b.When}");
    }

    private async Task DeleteSavedAsync(Saved b, bool asked = false)
    {
        var warning = b.When == "Original" ? " Revert will no longer bring back these trophies." : "";
        if (!asked && !await ConfirmAsync($"Delete the {b.When} backup of {b.Game}? This cannot be undone.{warning}")) return;
        if (b.Zip != null) File.Delete(b.Zip);
        else await WebAsync("/delete" + Ids(b));
        Log("Backup deleted");
    }
}
