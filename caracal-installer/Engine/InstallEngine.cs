using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace Caracal.Installer.Engine;

/// <summary>Live state of one step, as the UI sees it.</summary>
public sealed class StepState
{
    public StepState(IInstallStep step)
    {
        Step = step;
    }

    public IInstallStep Step { get; }

    public string Title => Step.Title;

    public StepStatus Status { get; internal set; } = StepStatus.Pending;

    /// <summary>0 to 1 within this step. Only meaningful while Running.</summary>
    public double Fraction { get; internal set; }

    /// <summary>Set when the step warned or failed, for the row's subtitle.</summary>
    public string? Note { get; internal set; }

    public TimeSpan Elapsed { get; internal set; }
}

public sealed class EngineProgress
{
    public required IReadOnlyList<StepState> Steps { get; init; }

    /// <summary>Weighted fraction across the whole plan, 0 to 1. Monotonic.</summary>
    public required double Overall { get; init; }

    public required StepState? Current { get; init; }
}

/// <summary>
/// A named list of steps. Install and uninstall are both one of these, which is
/// why the UI, the logging and the progress maths are written once.
/// </summary>
public sealed class InstallPlan
{
    public InstallPlan(string title, IReadOnlyList<IInstallStep> steps)
    {
        Title = title;
        Steps = steps;
    }

    public string Title { get; }

    public IReadOnlyList<IInstallStep> Steps { get; }
}

public sealed class EngineResult
{
    public required bool Succeeded { get; init; }

    public required IReadOnlyList<StepState> Steps { get; init; }

    /// <summary>The step that stopped the run, if one did.</summary>
    public StepState? FailedAt { get; init; }

    public required TimeSpan Elapsed { get; init; }

    public IReadOnlyList<StepState> Warnings =>
        Steps.Where(s => s.Status == StepStatus.Warned).ToList();
}

/// <summary>
/// Runs a plan, aggregates its progress into one honest number, and writes the
/// log. Knows nothing about what any individual step does.
/// </summary>
public sealed class InstallEngine
{
    private readonly InstallPlan _plan;
    private readonly InstallPaths _paths;
    private readonly bool _silent;
    private readonly List<StepState> _states;
    private readonly object _logGate = new();
    private StreamWriter? _logWriter;

    /// <summary>
    /// Raised on every progress change and every log line. Marshalling to the UI
    /// thread is the subscriber's problem; the engine runs on a worker.
    /// </summary>
    public event Action<EngineProgress>? Progressed;

    public event Action<LogLine>? Logged;

    public InstallEngine(InstallPlan plan, InstallPaths paths, bool silent)
    {
        _plan = plan;
        _paths = paths;
        _silent = silent;
        _states = plan.Steps.Select(s => new StepState(s)).ToList();
    }

    public IReadOnlyList<StepState> Steps => _states;

    public async Task<EngineResult> RunAsync(CancellationToken cancellationToken)
    {
        OpenLog();
        var runClock = Stopwatch.StartNew();

        WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Info,
            $"{_plan.Title} starting. Target: {_paths.Root}"));

        // The denominator for every progress number below. Computed once because
        // a plan's shape does not change while it runs.
        double totalWeight = _plan.Steps.Sum(s => Math.Max(s.Weight, 0d));
        if (totalWeight <= 0d)
        {
            totalWeight = 1d;
        }

        double completedWeight = 0d;
        StepState? failedAt = null;

        // Handed to every step's context, so a value one step stores is there
        // for the steps after it.
        var shared = new Dictionary<string, object>(StringComparer.Ordinal);

        foreach (var state in _states)
        {
            if (cancellationToken.IsCancellationRequested)
            {
                WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Error, "Cancelled."));
                CloseLog();
                cancellationToken.ThrowIfCancellationRequested();
            }

            double weight = Math.Max(state.Step.Weight, 0d);
            state.Status = StepStatus.Running;
            state.Fraction = 0d;
            Publish(completedWeight, weight, state, totalWeight);

            WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Info, $"==> {state.Title}"));

            var stepClock = Stopwatch.StartNew();

            // Captured so the closure below writes into the step being run
            // rather than whichever one the loop has reached by the time a
            // background continuation fires.
            var runningState = state;
            double weightAtStart = completedWeight;

            var context = new StepContext(
                _paths,
                _silent,
                line =>
                {
                    if (line.Level == LogLevel.Warning || line.Level == LogLevel.Error)
                    {
                        // First warning wins the row subtitle. Later ones are in
                        // the log; the row has space for one line.
                        runningState.Note ??= line.Text;
                    }

                    WriteLog(line);
                },
                fraction =>
                {
                    runningState.Fraction = fraction;
                    Publish(weightAtStart, weight, runningState, totalWeight);
                },
                cancellationToken,
                shared);

            StepStatus status;
            try
            {
                status = await state.Step.RunAsync(context).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                stepClock.Stop();
                state.Elapsed = stepClock.Elapsed;
                state.Status = StepStatus.Failed;
                state.Note = "Cancelled.";
                WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Error, "Cancelled."));
                CloseLog();
                throw;
            }
            catch (Exception ex)
            {
                // A step that throws rather than returning Failed is a bug in the
                // step, not a machine problem. Treated as fatal and logged with
                // the type name so it is identifiable as one.
                status = StepStatus.Failed;
                state.Note = $"{ex.GetType().Name}: {ex.Message}";
                WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Error, state.Note));
                WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Detail, ex.ToString()));
            }

            stepClock.Stop();
            state.Elapsed = stepClock.Elapsed;
            state.Status = status;
            state.Fraction = 1d;

            completedWeight += weight;
            Publish(completedWeight, 0d, state, totalWeight);

            WriteLog(new LogLine(DateTimeOffset.Now, LogLevel.Detail,
                $"    {status} in {stepClock.ElapsedMilliseconds} ms"));

            if (status == StepStatus.Failed)
            {
                failedAt = state;

                // Everything after a fatal step would run against a state the
                // plan no longer describes, so it is marked rather than run. The
                // old script had no way to express this and ran all nine
                // regardless.
                foreach (var later in _states.SkipWhile(s => s != state).Skip(1))
                {
                    later.Status = StepStatus.Skipped;
                    later.Note = "Not reached.";
                }

                break;
            }
        }

        runClock.Stop();

        bool succeeded = failedAt is null;
        WriteLog(new LogLine(DateTimeOffset.Now, succeeded ? LogLevel.Info : LogLevel.Error,
            succeeded
                ? $"{_plan.Title} finished in {runClock.Elapsed.TotalSeconds:F1} s"
                : $"{_plan.Title} stopped at: {failedAt!.Title}"));

        CloseLog();
        Publish(totalWeight, 0d, null, totalWeight);

        return new EngineResult
        {
            Succeeded = succeeded,
            Steps = _states,
            FailedAt = failedAt,
            Elapsed = runClock.Elapsed,
        };
    }

    private void Publish(double completedWeight, double currentWeight, StepState? current, double totalWeight)
    {
        double within = current is null ? 0d : current.Fraction * currentWeight;
        double overall = Math.Clamp((completedWeight + within) / totalWeight, 0d, 1d);

        Progressed?.Invoke(new EngineProgress
        {
            Steps = _states,
            Overall = overall,
            Current = current,
        });
    }

    private void OpenLog()
    {
        if (string.IsNullOrEmpty(_paths.LogPath))
        {
            return;
        }

        try
        {
            string directory = Path.GetDirectoryName(_paths.LogPath)!;
            Directory.CreateDirectory(directory);
            PruneOldLogs(directory);
            _logWriter = new StreamWriter(_paths.LogPath, append: true, Encoding.UTF8)
            {
                AutoFlush = true,
            };
        }
        catch
        {
            // A log we cannot open is not a reason to refuse to install. The UI
            // keeps its own copy of every line either way.
            _logWriter = null;
        }
    }

    /// <summary>
    /// Keeps the 20 newest logs, counting the one this run is about to write.
    /// The names sort by date.
    /// </summary>
    private static void PruneOldLogs(string directory)
    {
        const int keep = 19;
        string[] logs = Directory.GetFiles(directory, "*.log");
        Array.Sort(logs, StringComparer.OrdinalIgnoreCase);
        for (int i = 0; i < logs.Length - keep; i++)
        {
            try
            {
                File.Delete(logs[i]);
            }
            catch
            {
                // A log another process holds open stays; the next run retries.
            }
        }
    }

    private void WriteLog(LogLine line)
    {
        Logged?.Invoke(line);

        lock (_logGate)
        {
            try
            {
                _logWriter?.WriteLine(
                    $"[{line.At:yyyy-MM-dd HH:mm:ss}] [{line.Level.ToString().ToUpperInvariant()}] {line.Text}");
            }
            catch
            {
                // Same reasoning as OpenLog.
            }
        }
    }

    private void CloseLog()
    {
        lock (_logGate)
        {
            _logWriter?.Dispose();
            _logWriter = null;
        }
    }
}
