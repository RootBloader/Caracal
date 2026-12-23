using System;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;

namespace Caracal.Installer.Engine.Steps;

/// <summary>
/// Stops the old Caracal host and copies its complete config outside every
/// directory the scrub removes. The service stop makes the state JSON and
/// private key a coherent snapshot even when setup was started over a stream.
/// </summary>
public sealed class PreserveCaracalConfigStep : InstallStep
{
    public override string Title => "Saving settings and paired clients";

    public override double Weight => 5d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        ServiceStartType? startType = null;

        foreach (string serviceName in new[] { ServiceFacts.Name, "Caracal" })
        {
            var info = ServiceControl.Query(serviceName);
            if (!info.Exists)
            {
                continue;
            }

            startType ??= info.StartType;

            if (info.State != ServiceState.Stopped)
            {
                context.Log($"Stopping {serviceName} before saving its configuration.");
                bool stopped = await ServiceControl.StopAndWaitAsync(
                    serviceName,
                    TimeSpan.FromSeconds(45),
                    waited => context.Report(Math.Min(waited.TotalSeconds / 90d, 0.45d)),
                    context.CancellationToken).ConfigureAwait(false);

                if (!stopped)
                {
                    context.Log(
                        $"{serviceName} did not stop, so setup did not copy files that may still be changing.",
                        LogLevel.Error);
                    return StepStatus.Failed;
                }
            }
        }

        foreach (string image in new[] { "Caracal", "caracal_display_helper", "caracal_wgc_capture" })
        {
            await ProcessRunner.KillByNameAsync(
                image, TimeSpan.FromSeconds(10), context.CancellationToken).ConfigureAwait(false);
        }

        if (!Directory.Exists(context.Paths.ConfigDir))
        {
            context.Detail("The existing install has no config directory to preserve.");
            return StepStatus.Skipped;
        }

        try
        {
            ConfigPreserver.CopyDirectory(context.Paths.ConfigDir, context.Paths.UpdateBackupDir);

            if (startType is not null)
            {
                File.WriteAllText(
                    Path.Combine(context.Paths.UpdateBackupDir, "service_start_type.txt"),
                    StartTypeText(startType.Value));
            }

            int files = Directory.EnumerateFiles(
                context.Paths.UpdateBackupDir, "*", SearchOption.AllDirectories).Count();

            context.Log($"Saved {files} config files, including the host identity and paired clients.");
            context.Detail($"Temporary config backup: {context.Paths.UpdateBackupDir}");
            context.Report(1d);
            return StepStatus.Succeeded;
        }
        catch (Exception ex)
        {
            string cleanupNote = string.Empty;
            try
            {
                if (Directory.Exists(context.Paths.UpdateBackupDir))
                {
                    Directory.Delete(context.Paths.UpdateBackupDir, recursive: true);
                }
            }
            catch (Exception cleanupError)
            {
                cleanupNote =
                    $" A partial backup may remain at {context.Paths.UpdateBackupDir}: {cleanupError.Message}";
            }

            context.Log(
                $"Could not save the existing Caracal configuration: {ex.Message}. " +
                $"Nothing has been removed.{cleanupNote}",
                LogLevel.Error);
            return StepStatus.Failed;
        }
    }

    private static string StartTypeText(ServiceStartType startType) => startType switch
    {
        ServiceStartType.AutomaticDelayed => "2-delayed",
        ServiceStartType.Automatic => "2",
        ServiceStartType.Manual => "3",
        ServiceStartType.Disabled => "4",
        _ => "unknown",
    };
}

/// <summary>
/// Restores the saved config after the clean payload has been written and its
/// inherited permissions reset, but before migration and service activation.
/// </summary>
public sealed class RestoreCaracalConfigStep : InstallStep
{
    public override string Title => "Restoring settings and paired clients";

    public override double Weight => 5d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        if (!Directory.Exists(context.Paths.UpdateBackupDir))
        {
            context.Detail("There was no existing config directory to restore.");
            return Task.FromResult(StepStatus.Skipped);
        }

        try
        {
            ConfigPreserver.CopyDirectory(context.Paths.UpdateBackupDir, context.Paths.ConfigDir);
            context.Log("Restored the previous settings, host identity, and paired clients.");
        }
        catch (Exception ex)
        {
            context.Log(
                $"Could not restore the saved Caracal configuration: {ex.Message}. " +
                $"The backup remains at {context.Paths.UpdateBackupDir}.",
                LogLevel.Error);
            return Task.FromResult(StepStatus.Failed);
        }

        try
        {
            Directory.Delete(context.Paths.UpdateBackupDir, recursive: true);
            string? parent = Path.GetDirectoryName(context.Paths.UpdateBackupDir);
            if (parent is not null && Directory.Exists(parent)
                && !Directory.EnumerateFileSystemEntries(parent).Any())
            {
                Directory.Delete(parent);
            }
        }
        catch (Exception ex)
        {
            context.Warn($"The temporary config backup could not be removed: {ex.Message}");
            return Task.FromResult(StepStatus.Warned);
        }

        return Task.FromResult(StepStatus.Succeeded);
    }
}

internal static class ConfigPreserver
{
    public static void CopyDirectory(string source, string destination)
    {
        string sourceFull = Path.GetFullPath(source);
        string destinationFull = Path.GetFullPath(destination);

        if (destinationFull.StartsWith(
                sourceFull.TrimEnd(Path.DirectorySeparatorChar) + Path.DirectorySeparatorChar,
                StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidOperationException("The config backup cannot be stored inside the config directory.");
        }

        Directory.CreateDirectory(destinationFull);

        var options = new EnumerationOptions
        {
            RecurseSubdirectories = true,
            AttributesToSkip = FileAttributes.ReparsePoint,
            IgnoreInaccessible = false,
        };

        foreach (string directory in Directory.EnumerateDirectories(sourceFull, "*", options))
        {
            string relative = Path.GetRelativePath(sourceFull, directory);
            Directory.CreateDirectory(Path.Combine(destinationFull, relative));
        }

        foreach (string file in Directory.EnumerateFiles(sourceFull, "*", options))
        {
            string relative = Path.GetRelativePath(sourceFull, file);
            string target = Path.Combine(destinationFull, relative);
            Directory.CreateDirectory(Path.GetDirectoryName(target)!);
            File.Copy(file, target, overwrite: true);
        }
    }
}
