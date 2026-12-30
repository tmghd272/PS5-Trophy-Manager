using Avalonia.Input;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using Avalonia.Controls;
using Avalonia.Interactivity;
using Avalonia.Layout;
using Avalonia.Media.Imaging;
using Avalonia.Threading;

namespace TrophyManager;

public partial class MainWindow : Window
{
    private readonly PS5Protocol _ps5 = new();
    private readonly string _ipFile = Path.Combine(Storage.DataDir, "ip.txt");
    private List<PS5TrophySet> _sets = new();
    private readonly HashSet<PS5TrophySet> _ps4 = new();
    private bool _busy, _filtering, _refreshWaiting;
    private int _generation;     // changes on disconnect and reload, so older work stops
    private int _port = 9113;

    public MainWindow()
    {
        InitializeComponent();
        Storage.Prepare();
        try { IpBox.Text = File.ReadAllText(_ipFile); } catch { }
        StartRunningWatch();
        IpBox.KeyDown += async (_, e) =>
        {
            if (e.Key != Key.Enter) return;
            e.Handled = true;
            await StartConnectAsync();
        };
    }

    // set by a successful connect, cleared by Disconnect: while set, a lost
    // connection is opened again as soon as the payload answers
    private bool _wantConnected;
    private string _connectedIp = "";
    private string? _reselect;
    private int _missed;
    private int _attempt, _attempts, _drops;    // _attempt: the connect in progress, 0 when none

    private void LogToggle_Click(object? sender, RoutedEventArgs e)
    {
        LogBox.IsVisible = !LogBox.IsVisible;
        LogToggle.Content = LogBox.IsVisible ? "▾ Log" : "▸ Log";
        LogBox.CaretIndex = LogBox.Text?.Length ?? 0;
    }

    // Sends the payload kept next to the app to the console's ELF loader.
    private async void Inject_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        var ip = IpBox.Text?.Trim() ?? "";
        if (ip.Length == 0) { Log("Enter the PS5 IP address"); return; }
        var path = Path.Combine(AppContext.BaseDirectory, "ps5_trophy_server.elf");
        if (!File.Exists(path)) { Log($"Payload not found: {path}"); return; }
        try
        {
            var bytes = await File.ReadAllBytesAsync(path);
            using var client = new System.Net.Sockets.TcpClient();
            using var timeout = new System.Threading.CancellationTokenSource(TimeSpan.FromSeconds(10));
            await client.ConnectAsync(ip, 9021, timeout.Token);
            await client.GetStream().WriteAsync(bytes, timeout.Token);
            Log($"Payload sent to {ip}:9021");
        }
        catch (Exception ex) when (ex is System.Net.Sockets.SocketException or IOException or OperationCanceledException)
        {
            Log($"Payload not sent. Check that the ELF loader is running on the PS5 ({ex.Message})");
        }
    }, needsConnection: false);

    private void Log(string text)
    {
        LogBox.Text = $"{LogBox.Text}{DateTime.Now.ToString("h:mm:ss tt", System.Globalization.CultureInfo.InvariantCulture)}  {text}\n";
        LogBox.CaretIndex = LogBox.Text.Length;
        try { File.AppendAllText(Storage.LogFile, $"{DateTime.Now.ToString("yyyy-MM-dd h:mm:ss tt", System.Globalization.CultureInfo.InvariantCulture)}  {text}{Environment.NewLine}"); } catch { }
    }

    // One operation at a time; every failure ends up in the log.
    private async Task Run(Func<Task> action, bool needsConnection = true)
    {
        if (_busy) { Log("Busy, wait for the current task"); return; }
        if (needsConnection && !_ps5.IsConnected) { Log("Not connected"); return; }
        _busy = true;
        int drops = _drops;
        try { await action(); }
        catch (Exception) when (drops != _drops) { }   // cut off by Disconnect, not a failure
        catch (Exception ex) { Log($"Error: {ex.Message}"); }
        finally { _busy = false; ShowConnection(); ApplyRunning(); }   // buttons follow what changed
    }

    private void ShowConnection()
    {
        bool on = _ps5.IsConnected;
        bool connecting = !on && _attempt != 0;
        bool waiting = !on && (connecting || _wantConnected);
        ConnectionText.Text = on ? "Connected" : connecting ? "Connecting..." : waiting ? "Reconnecting..." : "Disconnected";
        ConnectionText.Foreground = Avalonia.Media.Brush.Parse(on ? "#4CC06A" : waiting ? "#E0A64A" : "#E05A5A");
        ConnectButton.Content = on || waiting ? "Disconnect" : "Connect";
    }

    // The button does what its label says, even while another task is running.
    private async void Connect_Click(object? sender, RoutedEventArgs e)
    {
        if (ConnectButton.Content as string == "Disconnect") { DisconnectNow(); return; }
        await StartConnectAsync();
    }

    // A click is never dropped: it waits for work left over from the old connection.
    private async Task StartConnectAsync()
    {
        if (_attempt != 0) return;
        if (_busy && _ps5.IsConnected) { Log("Busy, wait for the current task"); return; }
        int attempt = _attempt = ++_attempts;
        ShowConnection();
        while (_busy && attempt == _attempt) await Task.Delay(50);
        if (attempt != _attempt) return;    // cancelled
        await Run(ConnectAndLoadAsync, needsConnection: false);
        if (attempt == _attempt) { _attempt = 0; ShowConnection(); }
    }

    private void DisconnectNow()
    {
        _drops++;
        _attempt = 0;
        _wantConnected = false;
        _reselect = null;
        ClearConnection();
        Log("Disconnected");
    }

    private void ClearConnection()
    {
        _generation++;
        _ps5.Disconnect();
        _sets = new();
        _ps4.Clear();
        _running.Clear();
        _stamps.Clear();
        ApplyFilter();
        TrophyList.ItemsSource = null;
        TitleText.Text = "Select a game";
        PlatformTag.IsVisible = false;
        LaunchButton.IsVisible = ExitButton.IsVisible = false;
        ShowConnection();
        ApplyRunning();
    }

    // Runs on the watch timer: notices a payload that went away and comes back.
    private async Task WatchConnectionAsync()
    {
        if (!_wantConnected) return;
        if (_ps5.IsConnected)
        {
            if (await PS5Protocol.AliveAsync(_connectedIp, _port)) { _missed = 0; return; }
            // three misses in a row, so one slow answer does not drop the list
            if (++_missed < 3 || _busy || !_wantConnected) return;
            if (SetList.SelectedItem is PS5TrophySet open) _reselect = LiveKey(open);
            ClearConnection();
            Log("Connection lost, waiting for the PS5");
            return;
        }
        if (!await PS5Protocol.AliveAsync(_connectedIp, _port) || _busy || !_wantConnected) return;
        _missed = 0;
        await Run(async () =>
        {
            if (!await _ps5.ConnectAsync(_connectedIp, _port)) return;
            if (!_wantConnected) { _ps5.Disconnect(); return; }
            _port = _ps5.Port;
            ShowConnection();
            Log("Reconnected");
            await LoadSetsAsync();
            SetList.SelectedItem = _sets.FirstOrDefault(s => LiveKey(s) == _reselect);
        }, needsConnection: false);
    }

    private async Task ConnectAndLoadAsync()
    {
        var ip = IpBox.Text?.Trim() ?? "";
        if (ip.Length == 0) { Log("Enter the PS5 IP address"); return; }
        int generation = ++_generation;
        _ps5.Disconnect();
        bool ok = await _ps5.ConnectAsync(ip, _port);
        if (generation != _generation) { _ps5.Disconnect(); return; }
        if (!ok) { Log($"Connection failed. {_ps5.LastError}"); return; }
        _port = _ps5.Port;
        _wantConnected = true;
        _connectedIp = ip;
        _missed = 0;
        try { Directory.CreateDirectory(Path.GetDirectoryName(_ipFile)!); File.WriteAllText(_ipFile, ip); } catch { }
        ShowConnection();
        await LoadSetsAsync();
    }

    private async void Find_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        var found = await PS5Protocol.DiscoverPS5Async();
        if (found == null) { Log("No PS5 found. Check that the payload is running."); return; }
        IpBox.Text = found.Value.ip;
        _port = found.Value.port;
        Log($"Found {found.Value.ip}");
    }, needsConnection: false);

    // Refresh always opens a new connection, because an old one can look alive after a network change.
    private async void Refresh_Click(object? sender, RoutedEventArgs e)
    {
        if (_refreshWaiting) return;
        _refreshWaiting = true;
        int generation = _generation;
        if (_busy) Log("Refreshing after the current task");
        while (_busy) await Task.Delay(200);
        _refreshWaiting = false;
        if (generation == _generation || _ps5.IsConnected) await Run(ConnectAndLoadAsync, needsConnection: false);
    }

    private async Task LoadSetsAsync()
    {
        int generation = ++_generation;
        Log("Loading trophies...");
        var sets = await _ps5.GetTrophyListAsync();
        if (generation != _generation) return;
        // off the UI thread, so the window keeps answering clicks while it reads
        var unread = await Task.Run(() =>
        {
            var failed = new List<string>();
            foreach (var set in sets)
            {
                // one damaged game must not stop the whole list
                try { TrophyParser.ParseTrophySet(set); }
                catch (Exception ex) { failed.Add($"{set.NpCommunicationId} not read: {ex.Message}"); }
                if (set.GameName.Length == 0) set.GameName = set.NpCommunicationId;
            }
            return failed;
        });
        if (generation != _generation) return;
        foreach (var line in unread) Log(line);
        _ps4.Clear();
        _running.Clear();
        _installed.Clear();
        _live.Clear();     // after a restore or a removed date the kept states are old
        _asked.Clear();
        _askedStored.Clear();
        _titleNpwr.Clear();
        _label.Clear();
        await LoadConsoleRecordsAsync(sets);
        await FindInstalledAsync();
        await NameNewPs4Async(sets);
        if (generation != _generation) return;
        // renamed copies such as NPWR05706_00_BK are not trophy lists; the web page skips them too
        sets.RemoveAll(s => !System.Text.RegularExpressions.Regex.IsMatch(s.NpCommunicationId, @"^NPWR\d{5}_\d{2}$"));
        _sets = sets;

        var profiles = sets.Select(s => ProfileLabel(s.UserId))
            .Where(p => p.Length > 0).Distinct().OrderBy(p => p).ToList();
        profiles.Insert(0, "All profiles");
        var previous = ProfileBox.SelectedItem as string;
        ProfileBox.ItemsSource = profiles;
        ProfileBox.SelectedItem = previous != null && profiles.Contains(previous) ? previous : profiles[0];
        ApplyFilter();
        await UpdateRunningAsync();
        Log($"{sets.Count - _ps4.Count} PS5 and {_ps4.Count} PS4 trophy lists");
        _ = LoadPs4Async(sets.Where(_ps4.Contains).ToList());
        _ = LoadIconsAsync(sets.Where(s => !_ps4.Contains(s) && s.Trophies.Count > 0).ToList());
    }

    private void Filter_Changed(object? sender, RoutedEventArgs e) => ApplyFilter();

    private void ApplyFilter()
    {
        if (SetList == null || _filtering) return;
        _filtering = true;
        var selected = SetList.SelectedItem as PS5TrophySet;
        var query = SearchBox.Text?.Trim() ?? "";
        var profile = ProfileBox.SelectedIndex > 0 ? ProfileBox.SelectedItem as string : null;
        var view = _sets.Where(s => (profile == null || ProfileLabel(s.UserId) == profile) &&
            (s.GameName.Contains(query, StringComparison.OrdinalIgnoreCase) ||
             s.Platform.Equals(query, StringComparison.OrdinalIgnoreCase) ||
             s.NpCommunicationId.Contains(query, StringComparison.OrdinalIgnoreCase)));
        view = SortBox.SelectedIndex switch
        {
            1 => view.OrderByDescending(s => s.ShownTotal == 0 ? 0 : (double)s.ShownEarned / s.ShownTotal),
            2 => view.OrderByDescending(s => s.ShownTotal),
            _ => view.OrderBy(s => s.GameName, StringComparer.OrdinalIgnoreCase),
        };
        var list = view.ToList();
        SetList.ItemsSource = list;
        _filtering = false;
        SetList.SelectedItem = list.FirstOrDefault(s =>
            s.NpCommunicationId == selected?.NpCommunicationId && s.UserId == selected?.UserId);
    }

    private void Hidden_Changed(object? sender, RoutedEventArgs e)
    {
        PS5Trophy.ShowHidden = sender is CheckBox { IsChecked: true };
        var rows = TrophyList.ItemsSource;
        TrophyList.ItemsSource = null;
        TrophyList.ItemsSource = rows;
    }

    private void Set_Selected(object? sender, SelectionChangedEventArgs e)
    {
        var set = SetList.SelectedItem as PS5TrophySet;
        TitleText.TextWrapping = Avalonia.Media.TextWrapping.Wrap;
        if (set != null) foreach (var t in set.Trophies) t.Picked = false;
        TrophySearch.Text = "";
        if (set != null && set.Trophies.Any(t => t.Grade.Length == 0)) _askedStored.Remove(LiveKey(set));
        ShowSections(set);
        TrophyList.ItemsSource = Matching(set?.Trophies);
        bool ps4 = set != null && _ps4.Contains(set);
        if (set == null) TitleText.Text = "Select a game";
        ApplyRunning();
        if (set != null && !ps4 && set.Trophies.Any(t => t.Icon == null)) _ = LoadTrophyIconsAsync(set);
        if (set != null && !ps4) _ = LoadProgressAsync(set);
    }

    private async Task LoadProgressAsync(PS5TrophySet set)
    {
        if (set.UserId.Length == 0) return;
        try
        {
            var text = System.Text.Encoding.ASCII.GetString(await WebAsync($"/progress?n={set.NpCommunicationId}&u={set.UserId}&p=5"));
            foreach (var line in text.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                var p = line.Split(' ');
                if (p.Length == 3 && int.TryParse(p[0], out var id) && long.TryParse(p[1], out var got) && long.TryParse(p[2], out var of))
                    set.Trophies.FirstOrDefault(t => t.Id == id)?.SetProgress(got, of);
            }
        }
        catch { }   // the list is complete without it
    }

    // Icons use their own connection so commands stay responsive.
    private async Task LoadIconsAsync(List<PS5TrophySet> sets)
    {
        try
        {
            using var proto = new PS5Protocol();
            if (!await proto.ConnectAsync(IpBox.Text?.Trim() ?? "", _port)) return;
            foreach (var set in sets)
                foreach (var name in new[] { "icon0_en-US.png", "icon0.png" })
                {
                    var bytes = await proto.GetTrophyIconAsync(set.NpCommunicationId, name);
                    if (bytes == null || bytes.Length == 0) continue;
                    await Dispatcher.UIThread.InvokeAsync(() => set.Icon = new Bitmap(new MemoryStream(bytes)));
                    break;
                }
        }
        catch { }
    }

    private async Task LoadTrophyIconsAsync(PS5TrophySet set)
    {
        try
        {
            using var proto = new PS5Protocol();
            if (!await proto.ConnectAsync(IpBox.Text?.Trim() ?? "", _port)) return;
            foreach (var t in set.Trophies.Where(t => t.Icon == null).ToList())
            {
                var bytes = await proto.GetTrophyIconAsync(set.NpCommunicationId, $"trop{t.Id:0000}.png");
                if (bytes == null || bytes.Length == 0) continue;
                await Dispatcher.UIThread.InvokeAsync(() => t.Icon = new Bitmap(new MemoryStream(bytes)));
            }
        }
        catch { }
    }

    private async Task<bool> ConfirmAsync(string message)
    {
        var yes = new Button { Content = "Continue" };
        var no = new Button { Content = "Cancel", IsCancel = true };
        var dialog = new Window
        {
            Title = "Confirm", Width = 440, SizeToContent = SizeToContent.Height,
            WindowStartupLocation = WindowStartupLocation.CenterOwner, CanResize = false,
            Content = new StackPanel
            {
                Margin = new Avalonia.Thickness(20), Spacing = 16,
                Children =
                {
                    new TextBlock { Text = message, TextWrapping = Avalonia.Media.TextWrapping.Wrap },
                    new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, HorizontalAlignment = HorizontalAlignment.Right, Children = { yes, no } },
                },
            },
        };
        yes.Click += (_, _) => dialog.Close(true);
        no.Click += (_, _) => dialog.Close(false);
        return await dialog.ShowDialog<bool>(this);
    }
}
