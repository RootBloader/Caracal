using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace Caracal.Installer.Engine.Native;

public sealed record ProcessResult(int ExitCode, string StandardOutput, string StandardError)
{
    /// <summary>
    /// The process outlived the limit given to <see cref="ProcessRunner.RunAsync"/>
    /// and was ended. <see cref="ExitCode"/> is -1 then.
    /// </summary>
    public bool TimedOut { get; init; }

    public IEnumerable<string> AllLines
    {
        get
        {
            foreach (var line in StandardOutput.Split('\n'))
            {
                if (line.Trim().Length > 0)
                {
                    yield return line.TrimEnd();
                }
            }

            foreach (var line in StandardError.Split('\n'))
            {
                if (line.Trim().Length > 0)
                {
                    yield return line.TrimEnd();
                }
            }
        }
    }
}

/// <summary>
/// Runs a console tool and collects its output.
///
/// Still needed even though the service, registry, firewall and file work is all
/// native now: pnputil and nefconc are the driver install, and there is no API
/// for either. What has gone is the layer that ran a batch file which ran a tool
/// — the old Invoke-ScriptIfExist wrote both streams to temp files and read them
/// back, which is where a failing step turned into a line of grey text.
/// </summary>
public static class ProcessRunner
{
    /// <param name="timeout">
    /// Optional ceiling on how long the process may run. When it is reached the
    /// process and its children are killed and the result says so. Without one
    /// a tool that stops to ask a question nobody can see (an old uninstaller
    /// that opens a dialog) holds the whole install for ever.
    /// </param>
    public static async Task<ProcessResult> RunAsync(
        string fileName,
        IEnumerable<string> arguments,
        string? workingDirectory,
        CancellationToken cancellationToken,
        TimeSpan? timeout = null)
    {
        var info = new ProcessStartInfo
        {
            FileName = fileName,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            WorkingDirectory = workingDirectory ?? Environment.CurrentDirectory,
        };

        foreach (var argument in arguments)
        {
            info.ArgumentList.Add(argument);
        }

        using var process = new Process { StartInfo = info, EnableRaisingEvents = true };

        var stdout = new StringBuilder();
        var stderr = new StringBuilder();

        process.OutputDataReceived += (_, e) =>
        {
            if (e.Data is not null)
            {
                stdout.AppendLine(e.Data);
            }
        };

        process.ErrorDataReceived += (_, e) =>
        {
            if (e.Data is not null)
            {
                stderr.AppendLine(e.Data);
            }
        };

        if (!process.Start())
        {
            throw new InvalidOperationException($"Could not start {fileName}.");
        }

        process.BeginOutputReadLine();
        process.BeginErrorReadLine();

        using var limit = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        if (timeout is { } maxRun)
        {
            limit.CancelAfter(maxRun);
        }

        try
        {
            await process.WaitForExitAsync(limit.Token).ConfigureAwait(false);
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested && timeout is not null)
        {
            // The limit fired, not the caller. A process that exited in the same
            // instant is a normal result and falls through to the return below.
            if (!process.HasExited)
            {
                try
                {
                    process.Kill(entireProcessTree: true);
                }
                catch
                {
                    // Gone between the check and the kill, or not ours to end.
                }

                try
                {
                    await process.WaitForExitAsync(CancellationToken.None)
                        .WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
                }
                catch
                {
                    // Still running after the kill: report what it said and go on.
                }

                stderr.AppendLine(
                    $"Ended after {timeout.GetValueOrDefault().TotalSeconds:F0} s without finishing.");

                return new ProcessResult(-1, stdout.ToString(), stderr.ToString()) { TimedOut = true };
            }
        }

        return new ProcessResult(process.ExitCode, stdout.ToString(), stderr.ToString());
    }

    /// <summary>
    /// Ends every process running the named image, and waits for the kernel to
    /// let go of the file.
    ///
    /// Windows holds the image lock until the last handle to the process object
    /// closes, which is after the process has exited, so an extract that starts
    /// the instant the process dies can still fail to overwrite the exe. The old
    /// NSIS section covered this with a flat one-second Sleep. Waiting on the
    /// handle is both correct and usually faster.
    /// </summary>
    public static async Task<int> KillByNameAsync(
        string imageNameWithoutExtension,
        TimeSpan timeout,
        CancellationToken cancellationToken)
    {
        Process[] found;
        try
        {
            found = Process.GetProcessesByName(imageNameWithoutExtension);
        }
        catch
        {
            return 0;
        }

        int killed = 0;
        var waits = new List<Task>();

        foreach (var process in found)
        {
            try
            {
                using (process)
                {
                    if (process.HasExited)
                    {
                        continue;
                    }

                    process.Kill(entireProcessTree: true);
                    killed++;
                    waits.Add(process.WaitForExitAsync(cancellationToken));
                }
            }
            catch
            {
                // A process that exited on its own between the enumeration and
                // the kill, or one this account cannot touch. Neither is worth
                // failing over: the extract is what proves the lock is gone.
            }
        }

        if (waits.Count > 0)
        {
            await Task.WhenAny(Task.WhenAll(waits), Task.Delay(timeout, cancellationToken))
                .ConfigureAwait(false);
        }

        return killed;
    }
}
