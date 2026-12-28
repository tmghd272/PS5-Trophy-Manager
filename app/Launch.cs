using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using Avalonia.Interactivity;

namespace TrophyManager;

public partial class MainWindow
{
    private readonly Dictionary<string, string> _installed = new();     // trophy list → installed title ID

    // Games on the console's storage or an extended drive. A trophy list alone doesn't count.
    private async Task FindInstalledAsync()
    {
        _installed.Clear();
        foreach (var root in new[] { "/user/app", "/mnt/ext0/user/app", "/mnt/ext1/user/app" })
            foreach (var dir in await _ps5.ListDirAsync(root))
            {
                if (!dir.IsDirectory || !Regex.IsMatch(dir.Name, @"^(CUSA|PPSA)\d{5}$")) continue;
                if ((await _ps5.ListDirAsync($"{root}/{dir.Name}")).All(f => f.Name is "." or "..")) continue;   // left over after deleting
                try
                {
                    foreach (var npwr in await NpwrsOfAsync(dir.Name)) _installed[npwr] = dir.Name;
                }
                catch (Exception ex) { Log($"{dir.Name} not checked: {ex.Message}"); }
            }
    }

    private async void Exit_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set) return;
        if (!await ConfirmAsync($"Exit {set.GameName}? Unsaved progress may be lost.")) return;
        if (await CloseGamesAsync()) Log($"{set.GameName} closed");
        await UpdateRunningAsync();
    });

    private async void Launch_Click(object? sender, RoutedEventArgs e) => await Run(async () =>
    {
        if (Selected() is not { } set || !_installed.TryGetValue(set.NpCommunicationId, out var titleId)) return;
        var apps = await _ps5.GetRunningAppsAsync();
        if (apps.Any(a => a.TitleId != titleId))
        {
            if (!await ConfirmAsync($"Launch {set.GameName}? The game that is running will be closed.")) return;
            if (!await CloseGamesAsync()) return;
        }
        Log($"Launching {set.GameName}...");
        var (ok, message) = await _ps5.LaunchGameAsync(titleId);
        Log(ok ? $"{set.GameName} launched" : $"Not launched: {message}");
    });
}
