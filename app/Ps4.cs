using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Avalonia.Controls;
using Avalonia.Interactivity;
using Avalonia.Layout;
using Avalonia.Media.Imaging;
using Avalonia.Threading;

namespace TrophyManager;

public partial class MainWindow
{
    private static string KeyFile => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "TrophyKey.txt");
    private readonly SemaphoreSlim _trpLock = new(1);

    private static byte[]? TrophyKey()
    {
        if (!File.Exists(KeyFile)) return null;
        var hex = File.ReadAllText(KeyFile).Trim();
        return hex.Length == 32 && hex.All(Uri.IsHexDigit) ? Convert.FromHexString(hex) : null;
    }

    private async void Key_Click(object? sender, RoutedEventArgs e)
    {
        var box = new TextBox { PlaceholderText = "32 hex characters" };
        var save = new Button { Content = "Save", HorizontalAlignment = HorizontalAlignment.Right };
        var dialog = new Window
        {
            Title = "PS4 trophy key", Width = 440, SizeToContent = SizeToContent.Height,
            WindowStartupLocation = WindowStartupLocation.CenterOwner, CanResize = false,
            Content = new StackPanel { Margin = new Avalonia.Thickness(20), Spacing = 12, Children = { box, save } },
        };
        save.Click += (_, _) => dialog.Close(box.Text?.Trim());
        var hex = await dialog.ShowDialog<string?>(this);
        if (hex == null) return;
        if (hex.Length != 32 || !hex.All(Uri.IsHexDigit)) { Log("The key must be 32 hex characters"); return; }
        File.WriteAllText(KeyFile, hex);
        Log("Trophy key saved");
        Refresh_Click(sender, e);
    }

    private readonly HashSet<string> _noList = new();   // PS4 games the console has no TROPHY.TRP for

    private async Task<byte[]?> GetTrpAsync(PS5Protocol proto, string npwr)
    {
        await _trpLock.WaitAsync();
        try
        {
            var remote = $"/user/trophy/conf/{npwr}";
            var entry = (await proto.ListDirAsync(remote)).FirstOrDefault(f => f.Name == "TROPHY.TRP");
            if (entry == null) return null;
            Directory.CreateDirectory(Storage.CacheDir);
            var local = Path.Combine(Storage.CacheDir, npwr + ".trp");
            if (!File.Exists(local) || new FileInfo(local).Length != (long)entry.Size)
                if (!await proto.DownloadFileAsync($"{remote}/TROPHY.TRP", local)) return null;
            return await File.ReadAllBytesAsync(local);
        }
        finally { _trpLock.Release(); }
    }

    private static Bitmap? Png(Dictionary<string, (byte[] Data, uint Flag)> files, string name) =>
        files.TryGetValue(name, out var f) ? new Bitmap(new MemoryStream(f.Data)) : null;

    // Fills in one PS4 game's trophies and icons.
    private async Task LoadPs4DetailsAsync(PS5Protocol proto, PS5TrophySet set)
    {
        if (await GetTrpAsync(proto, set.NpCommunicationId) is not { } bytes)
        {
            await Dispatcher.UIThread.InvokeAsync(() =>
            {
                _noList.Add(set.NpCommunicationId);
                if (ReferenceEquals(SetList.SelectedItem, set)) ApplyRunning();
            });
            return;
        }
        _noList.Remove(set.NpCommunicationId);
        Dictionary<string, (byte[] Data, uint Flag)> files;
        try { files = Ps4Trp.Read(bytes); }
        catch (Exception ex)   // a damaged list is reported like a missing one
        {
            await Dispatcher.UIThread.InvokeAsync(() =>
            {
                Log($"{set.GameName}: {ex.Message}");
                _noList.Add(set.NpCommunicationId);
                if (ReferenceEquals(SetList.SelectedItem, set)) ApplyRunning();
            });
            return;
        }
        List<Ps4Trp.Info>? infos = null;
        string? problem = null;
        try { infos = Ps4Trp.Trophies(files, TrophyKey(), set.NpCommunicationId); }
        catch (Exception ex) { problem = ex.Message; }

        // Without names, the icons still give one row per trophy.
        var total = set.ConsoleTotal > 0 ? set.ConsoleTotal
            : files.Keys.Count(k => k.StartsWith("TROP") && k.EndsWith(".PNG"));
        infos ??= Enumerable.Range(0, total)
            .Select(i => new Ps4Trp.Info(i, $"Trophy {i}", "", "", false, "default")).ToList();

        // The console only records a count for PS4, so single states are known at 0% and 100%.
        bool all = set.ConsoleTotal > 0 && set.ConsoleEarned == set.ConsoleTotal, none = set.ConsoleTotal > 0 && set.ConsoleEarned == 0;
        var rows = infos.Select(t => new PS5Trophy
        {
            Id = t.Id, Name = t.Name, Detail = t.Detail, Grade = t.Grade, Hidden = t.Hidden, GroupId = t.Group,
            StateKnown = t.Grade.Length > 0 && (all || none), IsUnlocked = all,
        }).ToList();

        await Dispatcher.UIThread.InvokeAsync(() =>
        {
            if (problem != null) Log(problem);
            foreach (var row in rows) row.Icon = Png(files, $"TROP{row.Id:000}.PNG");
            set.InFile.Clear();
            foreach (var key in files.Keys)
                if (key.Length == 11 && key.StartsWith("TROP") && key.EndsWith(".PNG") && int.TryParse(key.AsSpan(4, 3), out var id))
                    set.InFile.Add(id);
            set.Trophies.Clear();
            set.Trophies.AddRange(rows);
            ApplyLive(set);
            set.Icon ??= Png(files, "ICON0.PNG");
            if (ReferenceEquals(SetList.SelectedItem, set))
            {
                TrophyList.ItemsSource = null;
                TrophyList.ItemsSource = Matching(set.Trophies);
                ApplyRunning();
            }
        });
    }

    private async Task LoadPs4Async(List<PS5TrophySet> sets)
    {
        int generation = _generation;
        try
        {
            using var proto = new PS5Protocol();
            if (!await proto.ConnectAsync(IpBox.Text?.Trim() ?? "", _port)) return;
            foreach (var set in sets.TakeWhile(_ => generation == _generation))
                try { await LoadPs4DetailsAsync(proto, set); }
                catch (Exception ex) { await Dispatcher.UIThread.InvokeAsync(() => Log($"{set.GameName}: {ex.Message}")); }
        }
        catch { }
    }
}
