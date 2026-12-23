using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;

namespace Caracal.Installer.Engine.Steps;

/// <summary>
/// Everything that has to be true before a byte is written.
///
/// Existing hosts are accepted only when the caller has made an explicit update
/// or reinstall choice. This keeps unattended installs from deleting a host on
/// their own while allowing the interactive installer to reach the scrub that
/// replaces it cleanly.
/// </summary>
public sealed class PreflightStep : InstallStep
{
    private readonly InstallMode _mode;

    public PreflightStep(InstallMode mode)
    {
        _mode = mode;
    }

    public override string Title => "Checking this machine";

    public override double Weight => 1d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        if (!Elevation.IsElevated)
        {
            context.Log("The installer is not running as administrator.", LogLevel.Error);
            return Task.FromResult(StepStatus.Failed);
        }

        var existing = ExistingInstallInfo.Detect(context.Paths);

        if (_mode == InstallMode.Fresh && existing.Any)
        {
            context.Log(
                "A Sunshine-family host is already installed. Nothing has been changed. " +
                "Run setup interactively to choose Update or Reinstall, or pass /update or /reinstall " +
                "during an unattended install.",
                LogLevel.Error);
            return Task.FromResult(StepStatus.Failed);
        }

        if (_mode == InstallMode.Update)
        {
            if (!existing.HasCaracal)
            {
                context.Log("No existing Caracal install was found to update.", LogLevel.Error);
                return Task.FromResult(StepStatus.Failed);
            }

            if (existing.HasOtherHost)
            {
                context.Log(
                    $"{existing.OtherHostDescription} is installed. Its configuration cannot be kept " +
                    "as a Caracal update. Use Reinstall to remove it and install a clean Caracal copy.",
                    LogLevel.Error);
                return Task.FromResult(StepStatus.Failed);
            }
        }

        var payload = PayloadSource.Current;
        if (payload is null)
        {
            context.Log(
                "This setup executable has no payload attached. It was built but not packaged; " +
                "use the CaracalSetup.exe produced by the build's package step.",
                LogLevel.Error);

            return Task.FromResult(StepStatus.Failed);
        }

        // Free space against the payload's real uncompressed size plus a margin,
        // rather than a guessed constant. An install that runs out of disk
        // halfway is the worst failure available here, because it leaves a tree
        // that looks installed.
        try
        {
            string root = Path.GetPathRoot(Path.GetFullPath(context.Paths.Root))!;
            var drive = new DriveInfo(root);
            long needed = payload.TotalUncompressedBytes + (256L << 20);

            if (drive.AvailableFreeSpace < needed)
            {
                context.Log(
                    $"Not enough free space on {root}: {Format(drive.AvailableFreeSpace)} available, " +
                    $"{Format(needed)} needed.",
                    LogLevel.Error);

                return Task.FromResult(StepStatus.Failed);
            }

            context.Detail(
                $"{Format(drive.AvailableFreeSpace)} free on {root}; " +
                $"{Format(payload.TotalUncompressedBytes)} to write across {payload.EntryCount} files.");
        }
        catch (Exception ex)
        {
            // An unreadable drive is not a reason to refuse; the extract will
            // say so plainly if the space really is not there.
            context.Warn($"Could not check free space: {ex.Message}");
        }

        if (Directory.Exists(context.Paths.Root) && !InstallFilesAreFree(context))
        {
            return Task.FromResult(StepStatus.Failed);
        }

        context.Log($"Windows {Environment.OSVersion.Version}, {Environment.ProcessorCount} cores.");
        return Task.FromResult(StepStatus.Succeeded);
    }

    /// <summary>
    /// Refuses, before anything is stopped or removed, when a program other
    /// than Caracal has a file in the install directory open.
    ///
    /// The removal and the copy cannot finish around such a file, and by the
    /// time the copy fails the service, the firewall rules, the display driver
    /// and the config directory are already gone. Steam's web helper with the
    /// Vulkan HDR layer loaded is one such program: the update stops at Copying
    /// files, and a second run would start with a new host identity and no
    /// paired devices. Caracal's own processes are left out: the steps after
    /// this one stop them.
    /// </summary>
    private static bool InstallFilesAreFree(StepContext context)
    {
        string root = context.Paths.Root;
        IReadOnlyList<FileLocks.Holder> holders;
        try
        {
            holders = FileLocks.Holders(root);
        }
        catch (Exception ex)
        {
            // Without the check the copy still names a held file, as before.
            context.Warn($"Could not check for programs holding install files: {ex.Message}");
            return true;
        }

        var others = holders.Where(holder => !IsCaracal(holder, root)).ToList();
        if (others.Count == 0)
        {
            return true;
        }

        // The first error is the row's subtitle, so it carries the instruction.
        string names = string.Join(", ", others.Select(ProgramName).Distinct(StringComparer.OrdinalIgnoreCase));
        context.Log(
            $"Close {names} and run setup again. Nothing has been changed: " +
            $"{(others.Count == 1 ? "it has" : "they have")} files in {root} open that setup has to replace.",
            LogLevel.Error);
        foreach (var holder in others)
        {
            string files = holder.LoadedFiles.Count > 0
                ? "loaded " + string.Join(", ", holder.LoadedFiles.Select(file => Path.GetRelativePath(root, file)))
                : "a file open";
            context.Detail($"{ProgramName(holder)}, process {holder.ProcessId}: {files}");
        }

        context.Detail(
            "Every program that uses Vulkan, Steam's web helper included, loads Caracal's HDR layer " +
            "from the install directory while it runs.");
        return false;
    }

    private static bool IsCaracal(FileLocks.Holder holder, string root) =>
        string.Equals(holder.ServiceName, ServiceFacts.Name, StringComparison.OrdinalIgnoreCase)
        || (holder.ImagePath is not null && FileLocks.IsUnder(holder.ImagePath, root));

    private static string ProgramName(FileLocks.Holder holder) =>
        holder.ImagePath is null ? holder.Name : Path.GetFileName(holder.ImagePath);

    internal static string Format(long bytes) => bytes switch
    {
        >= 1L << 30 => $"{bytes / (double)(1L << 30):F1} GB",
        >= 1L << 20 => $"{bytes / (double)(1L << 20):F0} MB",
        _ => $"{bytes / 1024d:F0} KB",
    };
}

/// <summary>
/// Stops a running host before anything overwrites its files.
///
/// Windows will not overwrite the image of a running process, and an upgrade
/// writes over Caracal.exe, caracal_display_helper.exe and caracal_wgc_capture.exe.
/// Installing while the host was up failed on the first of those, which is the
/// state a machine is in whenever somebody updates the host they are using.
///
/// This existed in the NSIS script as a hidden Section wedged into
/// CPACK_NSIS_INSTALLATION_TYPES, because neither of CPack's install hooks ran
/// before the component sections that copy the files. Being an ordinary first
/// step in an ordinary list is the entire benefit of not generating the
/// installer from a packaging tool.
/// </summary>
public sealed class StopHostStep : InstallStep
{
    public override string Title => "Stopping Caracal";

    public override double Weight => 3d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        var info = ServiceControl.Query(ServiceFacts.Name);

        if (info.Exists && info.State != ServiceState.Stopped)
        {
            context.Log("Waiting for the Caracal service to stop.");

            bool stopped = await ServiceControl.StopAndWaitAsync(
                ServiceFacts.Name,
                TimeSpan.FromSeconds(45),
                waited => context.Report(Math.Min(waited.TotalSeconds / 45d, 0.9d)),
                context.CancellationToken).ConfigureAwait(false);

            if (!stopped)
            {
                context.Warn(
                    "The Caracal service did not stop within 45 seconds. Continuing; " +
                    "the file copy will report anything still locked.");
            }
            else
            {
                context.Detail("Service stopped.");
            }
        }
        else if (!info.Exists)
        {
            context.Detail("No Caracal service registered; this looks like a first install.");
        }

        // The service stop does not cover the settings window: it is the same
        // binary run as the logged-in user with --ui, and it is not the service's
        // child. The helpers are covered for the same reason.
        foreach (var image in new[] { "Caracal", "caracal_display_helper", "caracal_wgc_capture" })
        {
            int killed = await ProcessRunner.KillByNameAsync(
                image, TimeSpan.FromSeconds(10), context.CancellationToken).ConfigureAwait(false);

            if (killed > 0)
            {
                context.Detail($"Closed {killed} × {image}.exe");
            }
        }

        context.Report(1d);
        return StepStatus.Succeeded;
    }
}

/// <summary>
/// Writes the install tree. This is most of the install, and most of the bar.
/// </summary>
public sealed class ExtractPayloadStep : InstallStep
{
    public override string Title => "Copying files";

    /// <summary>
    /// Weighted to dominate the plan because it dominates the clock: roughly 250 MB
    /// of writes against a handful of registry values and process launches
    /// everywhere else. This number is the reason the bar tracks reality — the old
    /// script's nine equal steps put "add two firewall rules" and "unpack the
    /// program" on the same footing.
    /// </summary>
    public override double Weight => 100d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        var payload = PayloadSource.Current;
        if (payload is null)
        {
            context.Log("No payload attached to this setup executable.", LogLevel.Error);
            return StepStatus.Failed;
        }

        Directory.CreateDirectory(context.Paths.Root);

        long total = Math.Max(payload.TotalUncompressedBytes, 1);
        var clock = Stopwatch.StartNew();

        var progress = new Progress<long>(written =>
            context.Report(written / (double)total));

        try
        {
            await payload.ExtractAsync(context.Paths.Root, progress, context.CancellationToken)
                .ConfigureAwait(false);
        }
        catch (UnauthorizedAccessException ex)
        {
            context.Log(
                $"Could not write into {context.Paths.Root}: {ex.Message}. " +
                "Something is still holding a file open, or the directory is protected.",
                LogLevel.Error);

            return StepStatus.Failed;
        }
        catch (IOException ex)
        {
            context.Log($"Could not write the install files: {ex.Message}", LogLevel.Error);
            return StepStatus.Failed;
        }

        clock.Stop();

        double seconds = Math.Max(clock.Elapsed.TotalSeconds, 0.001);
        context.Log(
            $"Wrote {PreflightStep.Format(payload.TotalUncompressedBytes)} across {payload.EntryCount} files " +
            $"in {seconds:F1} s ({PreflightStep.Format((long)(payload.TotalUncompressedBytes / seconds))}/s).");

        return StepStatus.Succeeded;
    }
}

/// <summary>
/// Puts the installer itself in the install directory, so the entry in Installed
/// apps has something to run. NSIS generated an uninstaller executable; this is
/// the same file that just ran, copied, and it takes /uninstall.
/// </summary>
public sealed class StageSetupStep : InstallStep
{
    public override string Title => "Staging the uninstaller";

    public override double Weight => 2d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not stage the uninstaller", () =>
        {
            string source = Environment.ProcessPath
                            ?? throw new InvalidOperationException("No process path.");

            if (string.Equals(
                    Path.GetFullPath(source),
                    Path.GetFullPath(context.Paths.SetupExe),
                    StringComparison.OrdinalIgnoreCase))
            {
                // Running from the install directory already, which is what an
                // uninstall does. Nothing to copy.
                return Task.FromResult(StepStatus.Skipped);
            }

            File.Copy(source, context.Paths.SetupExe, overwrite: true);
            context.Detail($"Copied setup to {context.Paths.SetupExe}");
            return Task.FromResult(StepStatus.Succeeded);
        });
    }
}

/// <summary>
/// Resets inherited permissions on the install tree, as the old script did with
/// icacls /reset before anything else.
///
/// Still icacls: resetting an ACL to inherited across a tree of tens of thousands
/// of files is one call here and a recursive walk in managed code, and the walk
/// is both slower and easier to get subtly wrong.
/// </summary>
public sealed class ResetPermissionsStep : InstallStep
{
    public override string Title => "Resetting file permissions";

    public override double Weight => 4d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        var result = await ProcessRunner.RunAsync(
            "icacls.exe",
            new[] { context.Paths.Root, "/reset", "/T", "/C", "/Q" },
            context.Paths.Root,
            context.CancellationToken).ConfigureAwait(false);

        if (result.ExitCode != 0)
        {
            context.Warn($"icacls returned {result.ExitCode} resetting {context.Paths.Root}.");
            foreach (var line in result.AllLines)
            {
                context.Detail(line);
            }

            return StepStatus.Warned;
        }

        return StepStatus.Succeeded;
    }
}

/// <summary>Facts about the service that more than one step needs.</summary>
public static class ServiceFacts
{
    public const string Name = "CaracalService";

    public const string DisplayName = "Caracal";

    public const string Description = "Game streaming host for Serval.";

    /// <summary>
    /// The service the project was forked from, registered by installs before the
    /// rename. Removed by both the install and the uninstall, as the batch files
    /// did.
    /// </summary>
    public const string LegacyName = "sunshinesvc";
}
