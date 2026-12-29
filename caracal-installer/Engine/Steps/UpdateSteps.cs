using System;
using System.Collections.Generic;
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

/// <summary>
/// Clears what the flat layout of Caracal 2.4.9 and earlier left in the install
/// root. Those builds put the settings app's .NET publish beside Caracal.exe:
/// 238 DLLs, createdump.exe, two JSON files and 13 culture folders. They also
/// installed seven batch files in scripts\, which the install steps replaced.
/// This build puts the publish in app\ and ships no scripts.
///
/// A leftover matters because the root is the application directory, which
/// Windows searches before app\ for a DLL loaded by bare name, so an old runtime
/// file there would be found ahead of the one that shipped with this build.
///
/// An update usually leaves nothing here: the scrub runs the previous version's
/// uninstaller, which empties its root apart from config\, and then deletes
/// C:\Program Files\Caracal. Neither covers an install in another folder whose
/// uninstaller is missing or fails, so this runs on every install, after the
/// payload is written, and removes the old files by name.
/// </summary>
public sealed class RemoveOldLayoutStep : InstallStep
{
    public override string Title => "Removing files from the old layout";

    public override Task<StepStatus> RunAsync(StepContext context) =>
        TolerateAsync(context, "Could not remove every file the old layout left", () =>
        {
            var result = OldLayout.Remove(context.Paths.Root);

            foreach (string path in result.Failed)
            {
                context.Warn($"Could not remove {path}, left over from the old layout.");
            }

            foreach (string path in result.Kept)
            {
                context.Detail($"Left {path} in place: it holds files the old layout did not install.");
            }

            if (result.Removed == 0 && result.Failed.Count == 0)
            {
                return Task.FromResult(StepStatus.Skipped);
            }

            context.Log($"Removed {result.Removed} files left by the old layout.");
            return Task.FromResult(result.Failed.Count == 0 ? StepStatus.Succeeded : StepStatus.Warned);
        });
}

/// <summary>The old layout's files, and the removal <see cref="RemoveOldLayoutStep"/> runs.</summary>
internal static class OldLayout
{
    /// <summary>The satellite assembly folders the old layout put in the root.</summary>
    internal static readonly string[] CultureFolders =
    {
        "cs", "de", "es", "fr", "it", "ja", "ko", "pl", "pt-BR", "ru", "tr", "zh-Hans", "zh-Hant",
    };

    /// <summary>The batch files the old layout installed in scripts\.</summary>
    internal static readonly string[] Scripts =
    {
        "add-firewall-rule.bat", "autostart-service.bat", "delete-firewall-rule.bat", "install-service.bat",
        "migrate-config.bat", "uninstall-service.bat", "update-path.bat",
    };

    /// <summary>
    /// Root files the current layout keeps. A file in app\ with one of these
    /// names does not make the root copy a leftover.
    /// </summary>
    private static readonly string[] RootFiles =
    {
        "Caracal.exe", "CaracalSetup.exe", "zlib1.dll", "LICENSE", "NOTICE",
    };

    internal sealed record Result(int Removed, IReadOnlyList<string> Failed, IReadOnlyList<string> Kept);

    internal static Result Remove(string root)
    {
        int removed = 0;
        var failed = new List<string>();
        var kept = new List<string>();

        void DeleteFile(string path)
        {
            try
            {
                File.Delete(path);
                removed++;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                failed.Add(path);
            }
        }

        // A root file with the same name as one in app\ is the old copy of it.
        // The old publish had no subfolders apart from the culture folders below.
        string app = Path.Combine(root, "app");
        if (Directory.Exists(app))
        {
            foreach (string file in Directory.EnumerateFiles(app))
            {
                string name = Path.GetFileName(file);
                string old = Path.Combine(root, name);
                if (!RootFiles.Contains(name, StringComparer.OrdinalIgnoreCase) && File.Exists(old))
                {
                    DeleteFile(old);
                }
            }
        }

        // A culture folder goes only while it holds nothing but satellite
        // assemblies, so a same-named folder with anything else in it stays.
        foreach (string culture in CultureFolders)
        {
            string folder = Path.Combine(root, culture);
            if (!Directory.Exists(folder))
            {
                continue;
            }

            string[] entries = Directory.GetFileSystemEntries(folder);
            if (entries.Any(entry => Directory.Exists(entry)
                                     || !entry.EndsWith(".resources.dll", StringComparison.OrdinalIgnoreCase)))
            {
                kept.Add(folder);
                continue;
            }

            foreach (string entry in entries)
            {
                DeleteFile(entry);
            }

            try
            {
                Directory.Delete(folder);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                failed.Add(folder);
            }
        }

        // scripts\ goes once the known batch files are out of it. Anything else
        // in it didn't come from the old layout, so the folder stays with that.
        string scripts = Path.Combine(root, "scripts");
        if (Directory.Exists(scripts))
        {
            foreach (string script in Scripts)
            {
                string path = Path.Combine(scripts, script);
                if (File.Exists(path))
                {
                    DeleteFile(path);
                }
            }

            if (Directory.EnumerateFileSystemEntries(scripts).Any())
            {
                kept.Add(scripts);
            }
            else
            {
                try
                {
                    Directory.Delete(scripts);
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                    failed.Add(scripts);
                }
            }
        }

        return new Result(removed, failed, kept);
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
