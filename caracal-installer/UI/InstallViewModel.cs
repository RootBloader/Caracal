using System;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Threading;
using Caracal.Installer.Engine;

namespace Caracal.Installer.UI;

public enum Screen
{
    Ready,
    Running,
    Done,
    Failed,
}

public sealed class StepRow : INotifyPropertyChanged
{
    private readonly StepState _state;

    public StepRow(StepState state)
    {
        _state = state;
    }

    public string Title => _state.Title;

    public StepStatus Status => _state.Status;

    public string? Note => _state.Note;

    /// <summary>
    /// The glyph in the left column. Deliberately not an animation: a row that is
    /// running is identified by the highlight and the progress bar, and a spinner
    /// per row competes with the one number that matters.
    /// </summary>
    public string Glyph => _state.Status switch
    {
        StepStatus.Succeeded => "",
        StepStatus.Warned => "",
        StepStatus.Failed => "",
        StepStatus.Skipped => "",
        StepStatus.Running => "",
        _ => "",
    };

    public string Timing => _state.Elapsed > TimeSpan.Zero && _state.Status != StepStatus.Running
        ? $"{_state.Elapsed.TotalSeconds:F1}s"
        : string.Empty;

    public bool IsRunning => _state.Status == StepStatus.Running;

    public event PropertyChangedEventHandler? PropertyChanged;

    internal void Refresh()
    {
        foreach (var name in new[]
                 {
                     nameof(Status), nameof(Note), nameof(Glyph), nameof(Timing), nameof(IsRunning),
                 })
        {
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
        }
    }
}

public sealed class InstallViewModel : INotifyPropertyChanged
{
    private readonly Dispatcher _dispatcher;
    private readonly InstallPaths _paths;
    private readonly bool _uninstall;
    private readonly bool _removeEverything;
    private readonly ExistingInstallInfo _existing;
    private readonly CancellationTokenSource _cancellation = new();

    private InstallMode _installMode;

    private Screen _screen = Screen.Ready;
    private double _overall;
    private string _currentTitle = string.Empty;
    private string _headline = string.Empty;
    private string _subhead = string.Empty;
    private bool _showLog;

    public InstallViewModel(
        InstallPaths paths,
        bool uninstall,
        bool removeEverything,
        InstallMode installMode,
        ExistingInstallInfo existing)
    {
        _dispatcher = Dispatcher.CurrentDispatcher;
        _paths = paths;
        _uninstall = uninstall;
        _removeEverything = removeEverything;
        _installMode = installMode;
        _existing = existing;

        if (uninstall)
        {
            Headline = "Remove Caracal";
            Subhead = $"Caracal will be removed from {paths.Root}.";
        }
        else if (existing.HasOtherHost)
        {
            Headline = "Replace the existing streaming host";
            Subhead = $"{existing.OtherHostDescription} is installed and cannot run alongside Caracal.";
        }
        else if (existing.HasCaracal)
        {
            Headline = "Caracal is already installed";
            Subhead = "Update it without losing paired clients, or reinstall a clean copy.";
        }
        else
        {
            Headline = "Install Caracal";
            Subhead = $"Caracal will be installed to {paths.Root}. Everything it needs is included.";
        }
    }

    public ObservableCollection<StepRow> Steps { get; } = new();

    public ObservableCollection<LogLine> Log { get; } = new();

    public bool IsUninstall => _uninstall;

    public bool ShowUpdateChoices =>
        Screen == Screen.Ready && !_uninstall && _existing.HasCaracal && !_existing.HasOtherHost;

    public bool ShowReplacementWarning => Screen == Screen.Ready && !_uninstall && _existing.HasOtherHost;

    public string ReplacementWarning =>
        $"Continuing completely removes {_existing.OtherHostDescription}, including its settings and " +
        "paired clients. Sunshine-family configuration cannot be carried into Caracal.";

    public string UpdateDescription =>
        $"Keep everything in {_paths.ConfigDir}, including settings, certificates, and paired clients. " +
        "Setup still removes the old program and drivers before installing this version.";

    public string ReinstallDescription =>
        "Delete all Caracal settings, certificates, and paired clients, then install a clean copy.";

    public bool IsUpdateSelected
    {
        get => _installMode == InstallMode.Update;
        set
        {
            if (value && _installMode != InstallMode.Update)
            {
                _installMode = InstallMode.Update;
                Raise(nameof(IsUpdateSelected));
                Raise(nameof(IsReinstallSelected));
                Raise(nameof(PrimaryButtonText));
            }
        }
    }

    public bool IsReinstallSelected
    {
        get => _installMode == InstallMode.Reinstall;
        set
        {
            if (value && _installMode != InstallMode.Reinstall)
            {
                _installMode = InstallMode.Reinstall;
                Raise(nameof(IsUpdateSelected));
                Raise(nameof(IsReinstallSelected));
                Raise(nameof(PrimaryButtonText));
            }
        }
    }

    public Screen Screen
    {
        get => _screen;
        private set
        {
            if (Set(ref _screen, value))
            {
                Raise(nameof(ShowUpdateChoices));
                Raise(nameof(ShowReplacementWarning));
            }
        }
    }

    /// <summary>0 to 1, weighted across the plan.</summary>
    public double Overall
    {
        get => _overall;
        private set
        {
            if (Set(ref _overall, value))
            {
                Raise(nameof(OverallPercent));
            }
        }
    }

    public int OverallPercent => (int)Math.Round(_overall * 100);

    public string CurrentTitle
    {
        get => _currentTitle;
        private set => Set(ref _currentTitle, value);
    }

    public string Headline
    {
        get => _headline;
        private set => Set(ref _headline, value);
    }

    public string Subhead
    {
        get => _subhead;
        private set => Set(ref _subhead, value);
    }

    public bool ShowLog
    {
        get => _showLog;
        set => Set(ref _showLog, value);
    }

    public string PrimaryButtonText => Screen switch
    {
        Screen.Ready => _uninstall
            ? "Remove"
            : _existing.HasOtherHost
                ? "Remove and install"
                : _installMode == InstallMode.Update
                    ? "Update"
                    : _installMode == InstallMode.Reinstall
                        ? "Reinstall"
                        : "Install",
        Screen.Running => "Cancel",
        _ => "Close",
    };

    public async Task RunAsync()
    {
        var plan = _uninstall
            ? Plans.Uninstall(_paths, _removeEverything)
            : Plans.Install(_paths, _installMode);

        var engine = new InstallEngine(plan, _paths, silent: false);

        Steps.Clear();
        foreach (var state in engine.Steps)
        {
            Steps.Add(new StepRow(state));
        }

        engine.Logged += line => _dispatcher.BeginInvoke(() =>
        {
            Log.Add(line);

            // The log pane is a scrollback, not an archive: the file on disk has
            // every line. Trimming keeps a 40,000-line pnputil dump from turning
            // the window into a memory problem.
            while (Log.Count > 2000)
            {
                Log.RemoveAt(0);
            }
        });

        engine.Progressed += progress => _dispatcher.BeginInvoke(() =>
        {
            Overall = progress.Overall;
            CurrentTitle = progress.Current?.Title ?? string.Empty;

            foreach (var row in Steps)
            {
                row.Refresh();
            }
        });

        Screen = Screen.Running;
        Raise(nameof(PrimaryButtonText));

        // The window has just gone from the confirm page to the step list and
        // is still resizing to it. The first steps stop the running host, and
        // setup is often started over a stream of this PC, so without a pause
        // the stream ended on a frame of this window caught mid-resize. Half a
        // second lets it settle first. A Cancel pressed in that time is still
        // honoured: the engine checks the token before its first step.
        await Task.Delay(TimeSpan.FromMilliseconds(500)).ConfigureAwait(true);

        EngineResult result;
        try
        {
            result = await engine.RunAsync(_cancellation.Token).ConfigureAwait(true);
        }
        catch (OperationCanceledException)
        {
            Screen = Screen.Failed;
            Headline = _uninstall ? "Removal cancelled" : "Installation cancelled";
            Subhead = "Nothing further was changed. Run setup again to finish.";
            Raise(nameof(PrimaryButtonText));
            return;
        }

        Screen = result.Succeeded ? Screen.Done : Screen.Failed;
        Raise(nameof(PrimaryButtonText));

        if (result.Succeeded)
        {
            int warnings = result.Warnings.Count;

            Headline = _uninstall
                ? "Caracal removed"
                : _installMode == InstallMode.Update
                    ? "Caracal updated"
                    : "Caracal is ready";
            Subhead = warnings == 0
                ? $"Finished in {result.Elapsed.TotalSeconds:F0} seconds."
                : $"Finished in {result.Elapsed.TotalSeconds:F0} seconds, with {warnings} " +
                  $"{(warnings == 1 ? "warning" : "warnings")}. " +
                  $"{string.Join(" ", result.Warnings.Select(w => w.Note).Where(n => n is not null))}";

            // A run that warned is worth looking at, so the log opens itself
            // rather than waiting to be asked.
            if (warnings > 0)
            {
                ShowLog = true;
            }
        }
        else
        {
            Headline = _uninstall ? "Removal did not finish" : "Installation did not finish";
            Subhead = result.FailedAt is null
                ? "Setup stopped."
                : $"Stopped at: {result.FailedAt.Title}. {result.FailedAt.Note}";

            ShowLog = true;
        }
    }

    public void Cancel() => _cancellation.Cancel();

    public event PropertyChangedEventHandler? PropertyChanged;

    private bool Set<T>(ref T field, T value, [CallerMemberName] string? name = null)
    {
        if (Equals(field, value))
        {
            return false;
        }

        field = value;
        Raise(name);
        return true;
    }

    private void Raise(string? name) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}
