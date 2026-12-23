using System;
using System.Collections.Generic;
using System.Threading;
using System.Threading.Tasks;

namespace Caracal.Installer.Engine;

/// <summary>
/// What a step did. The distinction that matters is <see cref="Failed"/> against
/// <see cref="Warned"/>: the old setup script logged both as text and returned 0
/// either way, so an install that could not register the service and an install
/// that skipped an absent driver package both ended with "completed
/// successfully!". A step now says which one it was and the engine acts on it.
/// </summary>
public enum StepStatus
{
    Pending,
    Running,
    Succeeded,

    /// <summary>
    /// The step did not do its work, and that is survivable. The install carries
    /// on and the summary says what was skipped. The virtual display driver is
    /// the case this exists for: a machine without it still streams its real
    /// monitor, which is what the old script's catch block said in prose.
    /// </summary>
    Warned,

    /// <summary>
    /// The step did not do its work and the install cannot be called done. The
    /// engine stops here rather than running later steps against a broken state.
    /// </summary>
    Failed,

    /// <summary>There was nothing for this step to do on this machine.</summary>
    Skipped,
}

/// <summary>Severity of a single line in the install log.</summary>
public enum LogLevel
{
    Detail,
    Info,
    Warning,
    Error,
}

public sealed record LogLine(DateTimeOffset At, LogLevel Level, string Text);

/// <summary>
/// Everything a step is allowed to know about the install it is part of, plus
/// the two channels it reports on: <see cref="Log"/> for text and
/// <see cref="Report"/> for how far through itself it is.
/// </summary>
public sealed class StepContext
{
    private readonly Action<LogLine> _log;
    private readonly Action<double> _progress;

    internal StepContext(
        InstallPaths paths,
        bool silent,
        Action<LogLine> log,
        Action<double> progress,
        CancellationToken cancellationToken,
        Dictionary<string, object>? shared = null)
    {
        Paths = paths;
        Silent = silent;
        _log = log;
        _progress = progress;
        CancellationToken = cancellationToken;
        Shared = shared ?? new Dictionary<string, object>(StringComparer.Ordinal);
    }

    public InstallPaths Paths { get; }

    /// <summary>No window, no prompts. Set by /silent, for unattended installs.</summary>
    public bool Silent { get; }

    public CancellationToken CancellationToken { get; }

    /// <summary>
    /// Values a step wants to hand to a later one. Keeps steps from reaching
    /// into each other: the service step records the start type it recovered,
    /// and the summary reads it from here rather than re-querying the service.
    ///
    /// One dictionary for the whole run: the engine hands the same instance to
    /// every step's context. Each context used to carry a dictionary of its own,
    /// so whatever one step stored was gone before the next step looked.
    /// </summary>
    public Dictionary<string, object> Shared { get; }

    public void Log(string text, LogLevel level = LogLevel.Info) =>
        _log(new LogLine(DateTimeOffset.Now, level, text));

    public void Detail(string text) => Log(text, LogLevel.Detail);

    public void Warn(string text) => Log(text, LogLevel.Warning);

    /// <summary>
    /// How far through this step is, 0 to 1. Only steps that genuinely know call
    /// this; a step that cannot tell leaves the bar where the engine put it at
    /// its start, which is honest about not knowing rather than animating.
    /// </summary>
    public void Report(double fraction) => _progress(Math.Clamp(fraction, 0d, 1d));
}

/// <summary>
/// One unit of install work. Adding a thing the installer does means writing one
/// of these and putting it in the list in <see cref="InstallPlan"/> — that is the
/// whole extension story, and the reason the work is shaped this way rather than
/// as a script of consecutive statements.
/// </summary>
public interface IInstallStep
{
    /// <summary>Shown in the step list. Present tense, because it is displayed while it runs.</summary>
    string Title { get; }

    /// <summary>
    /// This step's share of the progress bar, relative to every other step in
    /// the plan. Not a percentage and not a duration: the engine sums the plan's
    /// weights and divides. Extraction carries most of it because extraction is
    /// most of the wall clock, which is what makes the bar track reality instead
    /// of counting to nine.
    /// </summary>
    double Weight { get; }

    Task<StepStatus> RunAsync(StepContext context);
}

/// <summary>
/// Convenience base for steps whose only outcome is "worked" or "logged a
/// warning and moved on", which is most of them.
/// </summary>
public abstract class InstallStep : IInstallStep
{
    public abstract string Title { get; }

    public virtual double Weight => 1d;

    public abstract Task<StepStatus> RunAsync(StepContext context);

    /// <summary>
    /// Runs <paramref name="work"/> and turns a thrown exception into a warning
    /// rather than a stopped install. For work whose failure costs a feature and
    /// not the install.
    /// </summary>
    protected static async Task<StepStatus> TolerateAsync(
        StepContext context,
        string whatFailed,
        Func<Task<StepStatus>> work)
    {
        try
        {
            return await work().ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            throw;
        }
        catch (Exception ex)
        {
            context.Warn($"{whatFailed}: {ex.Message}");
            return StepStatus.Warned;
        }
    }
}

/// <summary>
/// Where everything lives. Resolved once, at the top, so no step has to work out
/// a path relative to itself the way the batch files each did with %~dp0\...
/// </summary>
public sealed class InstallPaths
{
    public InstallPaths(string root, string? updateBackupDir = null)
    {
        Root = root;
        UpdateBackupDir = updateBackupDir ?? System.IO.Path.Combine(
            System.IO.Path.GetTempPath(),
            "CaracalSetupUpdate",
            Guid.NewGuid().ToString("N"));
    }

    /// <summary>The install directory. C:\Program Files\Caracal on a default install.</summary>
    public string Root { get; }

    public string HostExe => System.IO.Path.Combine(Root, "Caracal.exe");

    public string ConfigDir => System.IO.Path.Combine(Root, "config");

    public string CredentialsDir => System.IO.Path.Combine(ConfigDir, "credentials");

    /// <summary>
    /// A per-run staging directory outside all Sunshine-family install paths.
    /// It holds private config only between the preserve and restore steps.
    /// </summary>
    public string UpdateBackupDir { get; }

    public string ToolsDir => System.IO.Path.Combine(Root, "tools");

    public string DisplayDriverDir =>
        System.IO.Path.Combine(Root, "third-party", "display-driver");

    /// <summary>
    /// The installer copies itself here so the entry in Installed apps has
    /// something to run. NSIS wrote an uninstaller; this is its replacement.
    /// </summary>
    public string SetupExe => System.IO.Path.Combine(Root, "CaracalSetup.exe");

    public string LogPath { get; init; } = string.Empty;
}
