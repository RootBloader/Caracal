using System.IO;
using System.Text.Json;
using System.Text.Json.Serialization;
using Caracal.App.Interop;

namespace Caracal.App.Config;

/// <summary>
/// A stored hazard write the app still offers to undo: the key, the raw value
/// the file held before the write (null when the key was absent), and when the
/// write happened.
/// </summary>
public sealed class RevertEntry
{
    public required string Key { get; set; }
    public string? OldRaw { get; set; }
    public required DateTimeOffset WrittenAt { get; set; }
    /// <summary>"endpoint" (binding changes) or "identity" (pkey/cert).</summary>
    public required string Class { get; set; }
}

/// <summary>
/// The app's persisted settings state: keys waiting on a host restart (feeds
/// the banner) and stored hazard reverts. Written to ui-state.json in the
/// host's own config directory on every change.
///
/// Not %LOCALAPPDATA%, which is where it used to live. Under the service the
/// host runs as SYSTEM, so that path resolves to the service account's profile
/// and the file lands somewhere the person using the machine cannot see. The
/// host's config directory is the same directory whoever runs it.
/// </summary>
public sealed class AppStore
{
    public HashSet<string> PendingRestartKeys { get; set; } = [];
    public List<RevertEntry> Reverts { get; set; } = [];

    /// <summary>When the most recent write that put keys into
    /// PendingRestartKeys happened. A host start time later than this proves
    /// the restart the banner waits on already happened.</summary>
    public DateTimeOffset? RestartPendingSince { get; set; }

    [JsonIgnore]
    private string _path = "";

    private static readonly JsonSerializerOptions Options = new() { WriteIndented = true };

    public static AppStore Load()
    {
        var dir = HostBridge.UiStateDir();
        if (string.IsNullOrEmpty(dir))
        {
            // No host to ask. Keep the state in memory rather than guessing at
            // a path; a lost revert offer beats writing one where nobody will
            // find it.
            return new AppStore();
        }

        var path = Path.Combine(dir, "ui-state.json");
        MigrateFromLocalAppData(path);

        AppStore store;
        try
        {
            store = File.Exists(path)
                ? JsonSerializer.Deserialize<AppStore>(File.ReadAllText(path)) ?? new AppStore()
                : new AppStore();
        }
        catch (Exception e) when (e is JsonException or IOException or UnauthorizedAccessException)
        {
            store = new AppStore();
        }
        store._path = path;
        return store;
    }

    /// <summary>
    /// Moves the file over from where the standalone app kept it, once.
    ///
    /// It carries a standing offer to undo a network change, which is what
    /// somebody halfway through recovering from a bad binding would be relying on.
    /// Dropping it silently on upgrade would strand them, so it is copied
    /// rather than abandoned, and the old copy is left alone in case this goes
    /// wrong.
    /// </summary>
    private static void MigrateFromLocalAppData(string newPath)
    {
        try
        {
            if (File.Exists(newPath))
            {
                return;
            }
            var localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            if (string.IsNullOrEmpty(localAppData))
            {
                return;
            }
            var legacy = Path.Combine(localAppData, "Caracal", "app-state.json");
            if (!File.Exists(legacy))
            {
                return;
            }
            File.Copy(legacy, newPath);
            HostBridge.Log(2, "Moved the saved UI state from " + legacy + " to " + newPath);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or ArgumentException)
        {
            HostBridge.Log(3, "Could not move the saved UI state over from the old location: " + e.Message);
        }
    }

    public void Save()
    {
        if (_path.Length == 0)
        {
            return;
        }
        try
        {
            File.WriteAllText(_path, JsonSerializer.Serialize(this, Options));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            HostBridge.Log(3, "Could not save the UI state to " + _path + ": " + e.Message);
        }
    }
}
