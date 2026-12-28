using System;
using System.IO;

namespace TrophyManager;

// Settings, cache and logs stay in the app's own folder. Backups stay in Documents.
internal static class Storage
{
    private static readonly string Root = AppContext.BaseDirectory;
    public static readonly string DataDir = Path.Combine(Root, "data");
    public static readonly string CacheDir = Path.Combine(Root, "cache");
    public static readonly string LogDir = Path.Combine(Root, "logs");
    public static readonly string LogFile = Path.Combine(LogDir, "app.log");

    public static void Prepare()
    {
        try
        {
            Directory.CreateDirectory(DataDir);
            Directory.CreateDirectory(CacheDir);
            Directory.CreateDirectory(LogDir);
            if (File.Exists(LogFile) && new FileInfo(LogFile).Length > 1_000_000)
                File.Move(LogFile, Path.Combine(LogDir, "app.old.log"), true);

            // bring over what older versions kept in AppData
            var roaming = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
            var local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            Move(Path.Combine(roaming, "TrophyManager", "ip.txt"), Path.Combine(DataDir, "ip.txt"));
            MoveFiles(Path.Combine(local, "PS5TrophyManager"), CacheDir);
            MoveFiles(Path.Combine(local, "TrophyManager", "ps4"), Path.Combine(CacheDir, "ps4"));
        }
        catch { }
    }

    private static void MoveFiles(string from, string to)
    {
        if (!Directory.Exists(from)) return;
        Directory.CreateDirectory(to);
        foreach (var file in Directory.GetFiles(from)) Move(file, Path.Combine(to, Path.GetFileName(file)));
    }

    private static void Move(string from, string to)
    {
        if (File.Exists(from) && !File.Exists(to)) File.Move(from, to);
    }
}
