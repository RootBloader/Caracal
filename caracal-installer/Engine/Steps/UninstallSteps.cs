using System;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;
using Microsoft.Win32;

namespace Caracal.Installer.Engine.Steps;

/// <summary>
/// Stops the service, remembers how it was configured, and removes it.
///
/// The remembered start type is written to &lt;root&gt;\config\service_start_type.txt,
/// which is the file the old uninstall-service.bat wrote and install-service.bat
/// read. It is kept — not because this installer needs it, since an upgrade in a
/// single process reads the live service directly, but because an uninstall
/// followed by an install of an older build still expects to find it.
/// </summary>
public sealed class RemoveServiceStep : InstallStep
{
    public override string Title => "Removing the Caracal service";

    public override double Weight => 8d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        var info = ServiceControl.Query(ServiceFacts.Name);

        if (info.Exists)
        {
            RememberStartType(context, info.StartType);

            context.Log("Stopping the Caracal service.");
            await ServiceControl.StopAndWaitAsync(
                ServiceFacts.Name,
                TimeSpan.FromSeconds(45),
                waited => context.Report(Math.Min(waited.TotalSeconds / 45d, 0.8d)),
                context.CancellationToken).ConfigureAwait(false);

            try
            {
                ServiceControl.Delete(ServiceFacts.Name);
                context.Log("Removed the Caracal service.");
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove the Caracal service: {ex.Message}");
                context.Report(1d);
                return StepStatus.Warned;
            }
        }
        else
        {
            context.Detail("No Caracal service registered.");
        }

        // The pre-rename service, removed here as uninstall-service.bat did.
        if (ServiceControl.Exists(ServiceFacts.LegacyName))
        {
            await ServiceControl.StopAndWaitAsync(
                ServiceFacts.LegacyName, TimeSpan.FromSeconds(30), null, context.CancellationToken)
                .ConfigureAwait(false);

            try
            {
                ServiceControl.Delete(ServiceFacts.LegacyName);
                context.Detail($"Removed the legacy {ServiceFacts.LegacyName} service.");
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove {ServiceFacts.LegacyName}: {ex.Message}");
            }
        }

        // Whatever the service stop did not cover.
        foreach (var image in new[] { "Caracal", "caracal_display_helper", "caracal_wgc_capture" })
        {
            await ProcessRunner.KillByNameAsync(image, TimeSpan.FromSeconds(10), context.CancellationToken)
                .ConfigureAwait(false);
        }

        context.Report(1d);
        return StepStatus.Succeeded;
    }

    private static void RememberStartType(StepContext context, ServiceStartType startType)
    {
        try
        {
            Directory.CreateDirectory(context.Paths.ConfigDir);

            string text = startType switch
            {
                ServiceStartType.AutomaticDelayed => "2-delayed",
                ServiceStartType.Automatic => "2",
                ServiceStartType.Manual => "3",
                ServiceStartType.Disabled => "4",
                _ => "unknown",
            };

            File.WriteAllText(
                Path.Combine(context.Paths.ConfigDir, "service_start_type.txt"), text);

            context.Detail($"Remembered the start type ({text}) for a later install.");
        }
        catch (Exception ex)
        {
            context.Warn($"Could not record the service start type: {ex.Message}");
        }
    }
}

/// <summary>
/// Asks the host to put back the NVIDIA control-panel settings it changed.
///
/// Runs before the files are removed, for the obvious reason that it is the host
/// binary that does the work.
/// </summary>
public sealed class RestoreNvidiaPreferencesStep : InstallStep
{
    public override string Title => "Restoring NVIDIA settings";

    public override double Weight => 3d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        if (!File.Exists(context.Paths.HostExe))
        {
            context.Detail("No host binary to ask; skipping.");
            return StepStatus.Skipped;
        }

        // Bounded: this is the host binary started with a flag, and a host that
        // never returns from it would hold the uninstall for ever.
        var result = await ProcessRunner.RunAsync(
            context.Paths.HostExe,
            new[] { "--restore-nvprefs-undo" },
            context.Paths.Root,
            context.CancellationToken,
            TimeSpan.FromSeconds(60)).ConfigureAwait(false);

        foreach (var line in result.AllLines)
        {
            context.Detail(line);
        }

        if (result.ExitCode != 0)
        {
            context.Warn($"Caracal returned {result.ExitCode} restoring NVIDIA settings.");
            return StepStatus.Warned;
        }

        return StepStatus.Succeeded;
    }
}

/// <summary>
/// Takes the logon entry back out and closes the window it starts, and removes
/// the Start Menu folder and the Installed apps entry.
/// </summary>
public sealed class RemoveRegistrationsStep : InstallStep
{
    public override string Title => "Removing Windows registrations";

    public override double Weight => 2d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        try
        {
            using var run = Registry.LocalMachine.OpenSubKey(RegisterLogonUiStep.RunKey, writable: true);
            run?.DeleteValue("Caracal", throwOnMissingValue: false);
            context.Detail("Removed the logon entry for the settings window.");
        }
        catch (Exception ex)
        {
            context.Warn($"Could not remove the logon entry: {ex.Message}");
        }

        await ProcessRunner.KillByNameAsync("Caracal", TimeSpan.FromSeconds(10), context.CancellationToken)
            .ConfigureAwait(false);

        try
        {
            string folder = Path.Combine(Shortcuts.ProgramsFolder, "Caracal");
            if (Directory.Exists(folder))
            {
                Directory.Delete(folder, recursive: true);
                context.Detail("Removed the Start Menu folder.");
            }
        }
        catch (Exception ex)
        {
            context.Warn($"Could not remove the Start Menu folder: {ex.Message}");
        }

        try
        {
            Registry.LocalMachine.DeleteSubKeyTree(RegisterUninstallStep.UninstallKey, throwOnMissingSubKey: false);
            context.Detail("Removed the Installed apps entry.");
        }
        catch (Exception ex)
        {
            context.Warn($"Could not remove the Installed apps entry: {ex.Message}");
        }

        return StepStatus.Succeeded;
    }
}

/// <summary>
/// Deletes the install directory.
///
/// The old uninstaller asked, with a MessageBox defaulting to No, whether to
/// remove the directory including its configuration and settings. That
/// question is asked on the uninstall page now instead, and the
/// answer arrives here as <see cref="_removeEverything"/>. When it is false the
/// binaries go and config\ stays, which is what somebody reinstalling wants and
/// what the old default silently did.
/// </summary>
public sealed class RemoveFilesStep : InstallStep
{
    private readonly bool _removeEverything;

    public RemoveFilesStep(bool removeEverything)
    {
        _removeEverything = removeEverything;
    }

    public override string Title =>
        _removeEverything ? "Removing all Caracal files" : "Removing program files";

    public override double Weight => 20d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not fully remove the install directory", () =>
        {
            string root = context.Paths.Root;
            if (!Directory.Exists(root))
            {
                return Task.FromResult(StepStatus.Skipped);
            }

            // The running setup executable lives in this directory, so it cannot
            // delete itself while it is running. It is scheduled for deletion on
            // the next boot instead, which is what MoveFileEx with
            // DELAY_UNTIL_REBOOT is for.
            string? self = Environment.ProcessPath;

            var entries = Directory.EnumerateFileSystemEntries(root).ToArray();
            int done = 0;

            foreach (var entry in entries)
            {
                context.CancellationToken.ThrowIfCancellationRequested();

                bool isConfig = string.Equals(
                    Path.GetFileName(entry), "config", StringComparison.OrdinalIgnoreCase);

                if (!_removeEverything && isConfig)
                {
                    context.Detail("Keeping config\\ — settings and credentials.");
                    done++;
                    continue;
                }

                TryDelete(context, entry, self);
                context.Report(++done / (double)entries.Length);
            }

            if (_removeEverything)
            {
                TryDelete(context, root, self);
            }

            return Task.FromResult(StepStatus.Succeeded);
        });
    }

    private static void TryDelete(StepContext context, string path, string? self)
    {
        try
        {
            if (self is not null &&
                string.Equals(Path.GetFullPath(path), Path.GetFullPath(self), StringComparison.OrdinalIgnoreCase))
            {
                ScheduleDeleteOnReboot(context, path);
                return;
            }

            if (Directory.Exists(path))
            {
                Directory.Delete(path, recursive: true);
            }
            else if (File.Exists(path))
            {
                File.Delete(path);
            }
        }
        catch (Exception ex)
        {
            context.Warn($"Could not remove {Path.GetFileName(path)}: {ex.Message}");
            ScheduleDeleteOnReboot(context, path);
        }
    }

    private static void ScheduleDeleteOnReboot(StepContext context, string path)
    {
        const uint MOVEFILE_DELAY_UNTIL_REBOOT = 0x4;

        if (NativeMethods.MoveFileEx(path, null, MOVEFILE_DELAY_UNTIL_REBOOT))
        {
            context.Detail($"{Path.GetFileName(path)} will be removed on the next restart.");
        }
    }

    private static class NativeMethods
    {
        [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet =
            System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
        [return: System.Runtime.InteropServices.MarshalAs(
            System.Runtime.InteropServices.UnmanagedType.Bool)]
        public static extern bool MoveFileEx(string existing, string? newName, uint flags);
    }
}
