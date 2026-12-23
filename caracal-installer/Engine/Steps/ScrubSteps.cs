using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;
using Microsoft.Win32;

namespace Caracal.Installer.Engine.Steps;

/// <summary>
/// Facts about what a prior Sunshine-family install leaves behind.
///
/// Kept beside the step rather than inline so preflight detection and removal
/// cannot drift apart. The interactive installer now reaches this step for an
/// explicitly confirmed update or replacement as well as orphaned residue.
/// </summary>
public static class ScrubFacts
{
    /// <summary>
    /// Every service name a Sunshine-family host has registered itself under.
    ///
    /// Caracal's own service is in the list on purpose. An update must remove it
    /// and its device node before the driver step creates the replacement.
    /// </summary>
    public static readonly string[] ServiceNames =
    {
        "CaracalService", "Caracal",
        "SunshineService", "sunshinesvc", "Sunshine",
        "VibeshineService", "Vibeshine",
        "ApolloService", "Apollo",
    };

    /// <summary>Processes that hold the files or the driver open.</summary>
    public static readonly string[] ProcessNames =
    {
        "sunshine", "sunshinesvc", "sunshine_display_helper", "sunshine_wgc_capture",
        "vibeshine", "caracal", "Caracal.App", "apollo",
        "caracal_display_helper", "caracal_wgc_capture",
    };

    /// <summary>
    /// Device description / instance fragments for the indirect display and
    /// gamepad devices these hosts install. <c>Sunshine</c> is matched because
    /// the virtual display node presents as "Sunshine Virtual Display Driver"
    /// under a plain <c>ROOT\DISPLAY\nnnn</c> instance id that carries no other
    /// distinguishing text.
    /// </summary>
    public static readonly Regex DeviceMatch = new(
        @"ViGEm|Virtual\s*Display|IddSample|SudoVDA|SunshineVirtualDisplay|Sunshine|MttVDD|\bVDD\b",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);

    /// <summary>Driver package INF / provider fragments for the same set.</summary>
    public static readonly Regex DriverMatch = new(
        @"vigem|nefarius|iddsampledriver|idd_|sudovda|sudomaker|virtual.?display|mttvdd|vdd|sunshinevirtualdisplay",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);

    /// <summary>
    /// Steam's streaming speaker and microphone drivers. Steam owns these and
    /// Remote Play needs them, so they are only removed when Steam itself is
    /// absent and they are therefore orphaned residue.
    /// </summary>
    public static readonly Regex SteamAudioMatch = new(
        @"steamstreaming", RegexOptions.IgnoreCase | RegexOptions.Compiled);

    /// <summary>Uninstall-entry display names worth running silently.</summary>
    public static readonly Regex UninstallMatch = new(
        @"Sunshine|Vibeshine|Caracal|Apollo|ViGEm Bus", RegexOptions.IgnoreCase | RegexOptions.Compiled);

    /// <summary>
    /// The virtual gamepad bus, ViGEmBus, by what each pass sees of it: the
    /// uninstall entry ("ViGEm Bus Driver"), the driver package
    /// (<c>vigembus.inf</c>) and the bus device ("Nefarius Virtual Gamepad
    /// Emulation Bus"). An update leaves everything this matches alone.
    /// </summary>
    public static readonly Regex GamepadDriverMatch = new(
        @"ViGEm|Nefarius Virtual Gamepad", RegexOptions.IgnoreCase | RegexOptions.Compiled);

    /// <summary>
    /// Whether a scrub that keeps the gamepad driver leaves this entry,
    /// package or device alone. Pulled out so the choice can be tested without
    /// a registry or pnputil.
    /// </summary>
    public static bool KeptForGamepad(bool keepGamepadDriver, string text) =>
        keepGamepadDriver && GamepadDriverMatch.IsMatch(text);
}

/// <summary>
/// Removes every trace of a previous Sunshine, Vibeshine, Apollo or Caracal
/// install before anything is written.
///
/// <para>
/// This exists because of a specific failure. The display driver step calls
/// <c>nefconc --create-device-node</c> unconditionally, so a machine that
/// already had the driver ended up with a second <c>ROOT\DISPLAY\nnnn</c> node.
/// Two indirect display drivers bound to the same hardware id fight: display
/// creation fails with <c>transport_failed error=31</c>, DXGI then finds no
/// output at all, encoder probing finds nothing, and the host reports "failed
/// to initialize video capture/encode" on a machine that was working minutes
/// earlier. Nothing downstream of that is diagnosable from the host's own logs.
/// </para>
/// <para>
/// Preflight reaches this step only for a fresh machine, an explicitly confirmed
/// update or replacement, or orphaned residue. The prompt belongs before the
/// engine starts; once this step runs, the requested operation is a full scrub.
/// </para>
/// <para>
/// Failures are warnings, never errors. A stale registry key or an
/// undeletable folder must not stop an install; the parts that actually matter
/// (devices and driver packages) are retried by the driver step's own
/// <c>/scan-devices</c> pass afterwards.
/// </para>
/// </summary>
public sealed class ScrubPriorInstallsStep : InstallStep
{
    /// <param name="keepGamepadDriver">
    /// Leave ViGEmBus installed. An update sets it: the driver is not what the
    /// scrub exists for, nothing about it changes between Caracal versions,
    /// and removing it meant reinstalling it from the Extensions panel after
    /// every update. A fresh install and a reinstall still remove it.
    /// </param>
    public ScrubPriorInstallsStep(bool keepGamepadDriver = false)
    {
        KeepsGamepadDriver = keepGamepadDriver;
    }

    /// <summary>Whether this scrub leaves ViGEmBus installed.</summary>
    public bool KeepsGamepadDriver { get; }

    public override string Title => "Removing previous installs";

    public override double Weight => 3d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        bool steamPresent = IsSteamInstalled();
        context.Detail(steamPresent
            ? "Steam is installed; its streaming audio drivers will be left alone."
            : "Steam is not installed; orphaned Steam streaming audio drivers will be removed.");

        bool keepGamepad = KeepsGamepadDriver;
        if (keepGamepad)
        {
            context.Detail("This is an update, so the ViGEmBus gamepad driver stays installed.");
        }

        StopProcesses(context);
        RemoveServices(context);
        await RunRegisteredUninstallersAsync(context, keepGamepad).ConfigureAwait(false);
        context.Report(0.35d);

        await RemoveDevicesAsync(context, steamPresent, keepGamepad).ConfigureAwait(false);
        context.Report(0.6d);

        await RemoveDriverPackagesAsync(context, steamPresent, keepGamepad).ConfigureAwait(false);
        context.Report(0.8d);

        RemoveDirectories(context, keepGamepad);
        RemoveRegistryKeys(context, keepGamepad);
        await RemoveFirewallRulesAsync(context).ConfigureAwait(false);
        await RemoveScheduledTasksAsync(context).ConfigureAwait(false);
        RemoveShortcuts(context);

        return StepStatus.Succeeded;
    }

    private static bool IsSteamInstalled()
    {
        foreach (var root in new[]
                 {
                     Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
                     Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles),
                 })
        {
            if (!string.IsNullOrEmpty(root) && File.Exists(Path.Combine(root, "Steam", "steam.exe")))
            {
                return true;
            }
        }

        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\WOW6432Node\Valve\Steam");
            if (key?.GetValue("InstallPath") is string path && File.Exists(Path.Combine(path, "steam.exe")))
            {
                return true;
            }
        }
        catch
        {
            // A missing or unreadable key just means "not installed here".
        }

        return false;
    }

    private static void StopProcesses(StepContext context)
    {
        foreach (string name in ScrubFacts.ProcessNames)
        {
            Process[] found;
            try
            {
                found = Process.GetProcessesByName(name);
            }
            catch
            {
                continue;
            }

            foreach (var process in found)
            {
                try
                {
                    context.Detail($"Stopping {process.ProcessName} (pid {process.Id}).");
                    process.Kill(entireProcessTree: true);
                    process.WaitForExit(10_000);
                }
                catch (Exception ex)
                {
                    context.Warn($"Could not stop {name}: {ex.Message}");
                }
                finally
                {
                    process.Dispose();
                }
            }
        }
    }

    private static void RemoveServices(StepContext context)
    {
        // The fixed list plus anything whose ImagePath points at one of these
        // binaries, which catches a service registered under a name we do not
        // know (a rename, a fork, or a hand-made service).
        var names = new HashSet<string>(ScrubFacts.ServiceNames, StringComparer.OrdinalIgnoreCase);

        try
        {
            using var services = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Services");
            foreach (string child in services?.GetSubKeyNames() ?? Array.Empty<string>())
            {
                using var key = services!.OpenSubKey(child);
                if (key?.GetValue("ImagePath") is not string image)
                {
                    continue;
                }

                if (Regex.IsMatch(image, @"\\(sunshine|vibeshine|caracal|apollo)\.exe", RegexOptions.IgnoreCase))
                {
                    names.Add(child);
                }
            }
        }
        catch (Exception ex)
        {
            context.Warn($"Could not enumerate services: {ex.Message}");
        }

        foreach (string name in names)
        {
            try
            {
                if (!ServiceControl.Exists(name))
                {
                    continue;
                }

                context.Detail($"Removing service {name}.");
                ServiceControl.Delete(name);
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove service {name}: {ex.Message}");
            }
        }
    }

    private static async Task RunRegisteredUninstallersAsync(StepContext context, bool keepGamepad)
    {
        var roots = new (RegistryKey Hive, string Path)[]
        {
            (Registry.LocalMachine, @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall"),
            (Registry.CurrentUser, @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
        };

        foreach (var (hive, path) in roots)
        {
            RegistryKey? root = null;
            try
            {
                root = hive.OpenSubKey(path, writable: true);
            }
            catch
            {
                // Unreadable hive: the residue removal below still covers it.
            }

            if (root is null)
            {
                continue;
            }

            using (root)
            {
                foreach (string child in root.GetSubKeyNames())
                {
                    string? command = null;
                    string? display = null;

                    try
                    {
                        using var entry = root.OpenSubKey(child);
                        display = entry?.GetValue("DisplayName") as string;
                        if (display is null || !ScrubFacts.UninstallMatch.IsMatch(display))
                        {
                            continue;
                        }

                        // Its own entry stays too: deleting the key would leave
                        // the driver installed with no way to remove it from
                        // Programs and Features.
                        if (ScrubFacts.KeptForGamepad(keepGamepad, display))
                        {
                            context.Detail($"Leaving {display} installed.");
                            continue;
                        }

                        command = (entry!.GetValue("QuietUninstallString") as string)
                                  ?? entry.GetValue("UninstallString") as string;
                    }
                    catch
                    {
                        continue;
                    }

                    if (!string.IsNullOrWhiteSpace(command))
                    {
                        context.Detail($"Running the uninstaller for {display}.");
                        await RunSilentUninstallerAsync(context, command!).ConfigureAwait(false);
                    }

                    try
                    {
                        root.DeleteSubKeyTree(child, throwOnMissingSubKey: false);
                    }
                    catch (Exception ex)
                    {
                        context.Warn($"Could not remove the uninstall entry for {display}: {ex.Message}");
                    }
                }
            }
        }
    }

    /// <summary>
    /// How long a registered uninstaller gets. Long enough for an MSI removal on
    /// a slow disk, short enough that one waiting on a dialog nobody can see
    /// does not hold an unattended install for ever.
    /// </summary>
    private static readonly TimeSpan UninstallerTimeout = TimeSpan.FromMinutes(5);

    private static async Task RunSilentUninstallerAsync(StepContext context, string command)
    {
        // MSI entries are turned into an unattended removal; NSIS (Sunshine's
        // own) takes /S. Anything else is run as-is and given a bounded wait,
        // because an uninstaller that opens a window would otherwise hang the
        // install behind a dialog nobody is looking at.
        string line = command;

        if (line.Contains("msiexec", StringComparison.OrdinalIgnoreCase))
        {
            line = Regex.Replace(line, @"/I", "/X", RegexOptions.IgnoreCase);
            if (!line.Contains("/qn", StringComparison.OrdinalIgnoreCase))
            {
                line += " /qn /norestart";
            }
        }
        else if (!Regex.IsMatch(line, @"/S\b", RegexOptions.IgnoreCase))
        {
            line += " /S";
        }

        try
        {
            var result = await ProcessRunner.RunAsync(
                "cmd.exe",
                new[] { "/c", line },
                workingDirectory: null,
                context.CancellationToken,
                UninstallerTimeout).ConfigureAwait(false);

            if (result.TimedOut)
            {
                context.Warn(
                    $"The uninstaller did not finish within {UninstallerTimeout.TotalMinutes:F0} minutes and was ended; " +
                    "residue removal below covers it.");
            }
            else if (result.ExitCode is not (0 or 3010))
            {
                context.Detail($"The uninstaller returned {result.ExitCode}; residue removal below covers it.");
            }
        }
        catch (Exception ex)
        {
            context.Warn($"The uninstaller could not be run: {ex.Message}");
        }
    }

    private static async Task RemoveDevicesAsync(StepContext context, bool steamPresent, bool keepGamepad)
    {
        // Devices go before driver packages: a package with a device still bound
        // to it will not delete, and /uninstall on the package would then be the
        // only thing that could remove it, which also unbinds drivers we did not
        // mean to touch.
        var devices = await EnumerateAsync(
            context, new[] { "/enum-devices", "/connected" },
            "Instance ID:", "Device Description:").ConfigureAwait(false);

        foreach (var (instance, description) in devices)
        {
            bool steamAudio = ScrubFacts.SteamAudioMatch.IsMatch(description)
                              || description.Contains("Steam Streaming", StringComparison.OrdinalIgnoreCase);

            if (steamAudio && steamPresent)
            {
                continue;
            }

            if (ScrubFacts.KeptForGamepad(keepGamepad, description))
            {
                continue;
            }

            if (!steamAudio && !ScrubFacts.DeviceMatch.IsMatch(description) && !ScrubFacts.DeviceMatch.IsMatch(instance))
            {
                continue;
            }

            context.Detail($"Removing device: {description} [{instance}]");
            await RunPnpUtilAsync(context, new[] { "/remove-device", instance }).ConfigureAwait(false);
        }
    }

    private static async Task RemoveDriverPackagesAsync(StepContext context, bool steamPresent, bool keepGamepad)
    {
        var drivers = await EnumerateAsync(
            context, new[] { "/enum-drivers" },
            "Published Name:", "Original Name:", "Provider Name:").ConfigureAwait(false);

        foreach (var (published, rest) in drivers)
        {
            bool steamAudio = ScrubFacts.SteamAudioMatch.IsMatch(rest);
            if (steamAudio && steamPresent)
            {
                context.Detail($"Leaving Steam's audio driver in place: {published}");
                continue;
            }

            if (ScrubFacts.KeptForGamepad(keepGamepad, rest))
            {
                context.Detail($"Leaving the gamepad driver in place: {published}");
                continue;
            }

            if (!steamAudio && !ScrubFacts.DriverMatch.IsMatch(rest))
            {
                continue;
            }

            context.Detail($"Deleting driver package {published} ({rest.Trim()}).");
            await RunPnpUtilAsync(context, new[] { "/delete-driver", published, "/uninstall", "/force" })
                .ConfigureAwait(false);
        }
    }

    /// <summary>
    /// Runs a pnputil enumeration and returns one pair per record: the value of
    /// <paramref name="keyField"/> and the joined values of the remaining
    /// fields, which is all the matching below needs.
    /// </summary>
    private static async Task<List<(string Key, string Fields)>> EnumerateAsync(
        StepContext context, string[] arguments, string keyField, params string[] otherFields)
    {
        var records = new List<(string, string)>();

        ProcessResult result;
        try
        {
            result = await ProcessRunner.RunAsync(
                "pnputil.exe", arguments, workingDirectory: null, context.CancellationToken).ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            context.Warn($"pnputil {string.Join(' ', arguments)} could not be run: {ex.Message}");
            return records;
        }

        string? key = null;
        var rest = new List<string>();

        foreach (string raw in result.AllLines)
        {
            string line = raw.Trim();

            if (line.StartsWith(keyField, StringComparison.OrdinalIgnoreCase))
            {
                if (key is not null)
                {
                    records.Add((key, string.Join(' ', rest)));
                    rest.Clear();
                }

                key = line[keyField.Length..].Trim();
                continue;
            }

            foreach (string field in otherFields)
            {
                if (line.StartsWith(field, StringComparison.OrdinalIgnoreCase))
                {
                    rest.Add(line[field.Length..].Trim());
                    break;
                }
            }
        }

        if (key is not null)
        {
            records.Add((key, string.Join(' ', rest)));
        }

        return records;
    }

    private static async Task RunPnpUtilAsync(StepContext context, string[] arguments)
    {
        try
        {
            var result = await ProcessRunner.RunAsync(
                "pnputil.exe", arguments, workingDirectory: null, context.CancellationToken).ConfigureAwait(false);

            // 3010 is "reboot required to finish", which is a success here: the
            // node is already gone from the live device tree.
            if (result.ExitCode is not (0 or 3010))
            {
                context.Detail($"pnputil {arguments[0]} returned {result.ExitCode}.");
            }
        }
        catch (Exception ex)
        {
            context.Warn($"pnputil {arguments[0]} failed: {ex.Message}");
        }
    }

    private static void RemoveDirectories(StepContext context, bool keepGamepad)
    {
        string programFiles = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
        string programFilesX86 = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86);
        string programData = Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData);
        string appData = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
        string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string systemProfile = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.Windows), "System32", "config", "systemprofile");

        var names = new[] { "Sunshine", "Vibeshine", "Caracal", "Apollo" };
        var targets = new List<string>();

        foreach (string name in names)
        {
            targets.Add(Path.Combine(programFiles, name));
            targets.Add(Path.Combine(programFilesX86, name));
            targets.Add(Path.Combine(programData, name));
            targets.Add(Path.Combine(appData, name));
            targets.Add(Path.Combine(localAppData, name));
            targets.Add(Path.Combine(systemProfile, "AppData", "Roaming", name));
            targets.Add(Path.Combine(systemProfile, "AppData", "Local", name));
            targets.Add(Path.Combine(programData, "Microsoft", "Windows", "Start Menu", "Programs", name));
            targets.Add(Path.Combine(appData, "Microsoft", "Windows", "Start Menu", "Programs", name));
        }

        // ViGEmBus's installed files, which its own uninstaller needs.
        if (!keepGamepad)
        {
            targets.Add(Path.Combine(programFiles, "Nefarius Software Solutions"));
            targets.Add(Path.Combine(programFilesX86, "Nefarius Software Solutions"));
        }

        // The loose driver folders the community IDD builds unpack to.
        targets.Add(@"C:\IddSampleDriver");
        targets.Add(@"C:\VirtualDisplayDriver");
        targets.Add(@"C:\MttVDD");

        foreach (string target in targets)
        {
            RemoveTree(context, target);
        }
    }

    private static void RemoveTree(StepContext context, string path)
    {
        if (!Directory.Exists(path))
        {
            return;
        }

        try
        {
            Directory.Delete(path, recursive: true);
            context.Detail($"Removed {path}.");
            return;
        }
        catch
        {
            // Fall through to the ownership path below.
        }

        // Sunshine's service wrote parts of its tree as SYSTEM, so an
        // administrator can be denied on its own machine. Take ownership, grant,
        // retry once.
        try
        {
            Process.Start(new ProcessStartInfo("takeown.exe", $"/f \"{path}\" /r /d y")
            {
                CreateNoWindow = true, UseShellExecute = false,
            })?.WaitForExit(60_000);

            Process.Start(new ProcessStartInfo("icacls.exe", $"\"{path}\" /grant Administrators:(OI)(CI)F /t /c /q")
            {
                CreateNoWindow = true, UseShellExecute = false,
            })?.WaitForExit(60_000);

            Directory.Delete(path, recursive: true);
            context.Detail($"Removed {path} after taking ownership.");
        }
        catch (Exception ex)
        {
            context.Warn($"Could not remove {path}: {ex.Message}. It will not stop the install.");
        }
    }

    private static void RemoveRegistryKeys(StepContext context, bool keepGamepad)
    {
        var targets = new List<(RegistryKey Hive, string Path)>
        {
            (Registry.LocalMachine, @"SOFTWARE\LizardByte"),
            (Registry.LocalMachine, @"SOFTWARE\Sunshine"),
            (Registry.LocalMachine, @"SOFTWARE\Vibeshine"),
            (Registry.LocalMachine, @"SOFTWARE\Caracal"),
            (Registry.LocalMachine, @"SOFTWARE\Apollo"),
            (Registry.LocalMachine, @"SOFTWARE\RootBloader"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\LizardByte"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Sunshine"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Vibeshine"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Caracal"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\RootBloader"),
            (Registry.LocalMachine, @"SYSTEM\CurrentControlSet\Services\EventLog\Application\Sunshine"),
            (Registry.LocalMachine, @"SYSTEM\CurrentControlSet\Services\EventLog\Application\Vibeshine"),
            (Registry.LocalMachine, @"SYSTEM\CurrentControlSet\Services\EventLog\Application\Caracal"),
            (Registry.CurrentUser, @"SOFTWARE\LizardByte"),
            (Registry.CurrentUser, @"SOFTWARE\Sunshine"),
            (Registry.CurrentUser, @"SOFTWARE\Vibeshine"),
            (Registry.CurrentUser, @"SOFTWARE\Caracal"),
            (Registry.CurrentUser, @"SOFTWARE\RootBloader"),
        };

        if (!keepGamepad)
        {
            targets.Add((Registry.LocalMachine, @"SOFTWARE\Nefarius Software Solutions e.U."));
            targets.Add((Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Nefarius Software Solutions e.U."));
        }

        foreach (var (hive, path) in targets)
        {
            try
            {
                hive.DeleteSubKeyTree(path, throwOnMissingSubKey: false);
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove {hive.Name}\\{path}: {ex.Message}");
            }
        }
    }

    private static async Task RemoveFirewallRulesAsync(StepContext context)
    {
        // netsh deletes by exact name, so the names are read back first. Deleting
        // by a wildcard is not supported and deleting by port would take out
        // rules that have nothing to do with these hosts.
        List<string> names;
        try
        {
            var result = await ProcessRunner.RunAsync(
                "netsh.exe",
                new[] { "advfirewall", "firewall", "show", "rule", "name=all" },
                workingDirectory: null,
                context.CancellationToken).ConfigureAwait(false);

            names = result.AllLines
                .Select(line => line.Trim())
                .Where(line => line.StartsWith("Rule Name:", StringComparison.OrdinalIgnoreCase))
                .Select(line => line["Rule Name:".Length..].Trim())
                .Where(name => name.Length > 0
                               && Regex.IsMatch(name, @"Sunshine|Vibeshine|Caracal|Apollo|ViGEm|Virtual Display",
                                   RegexOptions.IgnoreCase))
                .Distinct(StringComparer.OrdinalIgnoreCase)
                .ToList();
        }
        catch (Exception ex)
        {
            context.Warn($"Could not read the firewall rules: {ex.Message}");
            return;
        }

        foreach (string name in names)
        {
            context.Detail($"Removing firewall rule: {name}");
            try
            {
                await ProcessRunner.RunAsync(
                    "netsh.exe",
                    new[] { "advfirewall", "firewall", "delete", "rule", $"name={name}" },
                    workingDirectory: null,
                    context.CancellationToken).ConfigureAwait(false);
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove the firewall rule {name}: {ex.Message}");
            }
        }
    }

    private static async Task RemoveScheduledTasksAsync(StepContext context)
    {
        // CaracalDisplayRestore and its Sunshine equivalent are armed before a
        // mode change and disarmed after. One left behind from a killed host
        // will restore a display configuration underneath the new install.
        List<string> tasks;
        try
        {
            var result = await ProcessRunner.RunAsync(
                "schtasks.exe",
                new[] { "/query", "/fo", "csv", "/nh" },
                workingDirectory: null,
                context.CancellationToken).ConfigureAwait(false);

            tasks = result.AllLines
                .Select(line => line.Split(',').FirstOrDefault()?.Trim('"', ' ') ?? string.Empty)
                .Where(name => name.Length > 0
                               && Regex.IsMatch(name, @"Sunshine|Vibeshine|Caracal|Apollo",
                                   RegexOptions.IgnoreCase))
                .Distinct(StringComparer.OrdinalIgnoreCase)
                .ToList();
        }
        catch (Exception ex)
        {
            context.Warn($"Could not read the scheduled tasks: {ex.Message}");
            return;
        }

        foreach (string task in tasks)
        {
            context.Detail($"Removing scheduled task: {task}");
            try
            {
                await ProcessRunner.RunAsync(
                    "schtasks.exe",
                    new[] { "/delete", "/tn", task, "/f" },
                    workingDirectory: null,
                    context.CancellationToken).ConfigureAwait(false);
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove the scheduled task {task}: {ex.Message}");
            }
        }
    }

    private static void RemoveShortcuts(StepContext context)
    {
        var directories = new[]
        {
            Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory),
            Environment.GetFolderPath(Environment.SpecialFolder.CommonDesktopDirectory),
        };

        foreach (string directory in directories)
        {
            if (string.IsNullOrEmpty(directory) || !Directory.Exists(directory))
            {
                continue;
            }

            foreach (string pattern in new[] { "Sunshine*.lnk", "Vibeshine*.lnk", "Caracal*.lnk", "Apollo*.lnk" })
            {
                foreach (string file in Directory.EnumerateFiles(directory, pattern))
                {
                    try
                    {
                        File.Delete(file);
                        context.Detail($"Removed shortcut {Path.GetFileName(file)}.");
                    }
                    catch (Exception ex)
                    {
                        context.Warn($"Could not remove {file}: {ex.Message}");
                    }
                }
            }
        }
    }
}
