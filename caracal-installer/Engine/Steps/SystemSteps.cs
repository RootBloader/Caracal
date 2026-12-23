using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;
using Microsoft.Win32;

namespace Caracal.Installer.Engine.Steps;

/// <summary>
/// Adds the install directory and its tools directory to the system PATH.
///
/// update-path.bat did this by reading the registry with `reg query`, matching
/// with findstr /c: — a substring test, so C:\Program Files\Caracal counted as
/// present when C:\Program Files\Caracal2 was on the PATH — and writing the
/// whole string back with `reg add`. It also carried a comment about Chinese
/// Windows ignoring the trailing /f. Reading and writing the value directly
/// removes all of that: the entries are compared as entries, not as substrings.
///
/// The value stays REG_EXPAND_SZ, because the existing PATH almost always
/// contains %SystemRoot% and rewriting it as a plain string would freeze those.
/// </summary>
public sealed class UpdatePathStep : InstallStep
{
    private const string EnvironmentKey =
        @"SYSTEM\CurrentControlSet\Control\Session Manager\Environment";

    private readonly bool _add;

    public UpdatePathStep(bool add)
    {
        _add = add;
    }

    public override string Title => _add ? "Adding Caracal to PATH" : "Removing Caracal from PATH";

    public override double Weight => 2d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not update the system PATH", () =>
        {
            var wanted = new[] { context.Paths.Root, context.Paths.ToolsDir };

            using var key = Registry.LocalMachine.OpenSubKey(EnvironmentKey, writable: true)
                            ?? throw new InvalidOperationException("No system environment key.");

            // DoNotExpandEnvironmentNames is the point: read it expanded and the
            // %SystemRoot% entries come back as literal paths, and writing that
            // back bakes them in for every process started afterwards.
            string current = key.GetValue("Path", string.Empty,
                RegistryValueOptions.DoNotExpandEnvironmentNames) as string ?? string.Empty;

            var entries = current
                .Split(';', StringSplitOptions.RemoveEmptyEntries)
                .Select(e => e.Trim())
                .Where(e => e.Length > 0)
                .ToList();

            bool changed = false;

            foreach (var directory in wanted)
            {
                // Trailing separators and case both vary in a real PATH, so the
                // comparison normalises them rather than trusting the string.
                bool present = entries.Any(e => SamePath(e, directory));

                if (_add && !present)
                {
                    entries.Add(directory);
                    changed = true;
                    context.Detail($"Added {directory}");
                }
                else if (!_add && present)
                {
                    entries.RemoveAll(e => SamePath(e, directory));
                    changed = true;
                    context.Detail($"Removed {directory}");
                }
            }

            if (!changed)
            {
                context.Detail("PATH already correct.");
                return Task.FromResult(StepStatus.Skipped);
            }

            key.SetValue("Path", string.Join(';', entries), RegistryValueKind.ExpandString);
            BroadcastEnvironmentChange();

            return Task.FromResult(StepStatus.Succeeded);
        });
    }

    private static bool SamePath(string a, string b)
    {
        static string Normalise(string p) => p.TrimEnd('\\', '/').Trim();
        return string.Equals(Normalise(a), Normalise(b), StringComparison.OrdinalIgnoreCase);
    }

    /// <summary>
    /// Tells running processes the environment changed. Neither the batch file
    /// nor NSIS did this, which is why a PATH added by the old installer was
    /// invisible to every already-open shell and to Explorer until the next
    /// logon.
    /// </summary>
    private static void BroadcastEnvironmentChange()
    {
        const int HWND_BROADCAST = 0xFFFF;
        const uint WM_SETTINGCHANGE = 0x001A;
        const uint SMTO_ABORTIFHUNG = 0x0002;

        _ = NativeMethods.SendMessageTimeout(
            (IntPtr)HWND_BROADCAST, WM_SETTINGCHANGE, IntPtr.Zero, "Environment",
            SMTO_ABORTIFHUNG, 3000, out _);
    }

    private static class NativeMethods
    {
        [System.Runtime.InteropServices.DllImport("user32.dll", CharSet =
            System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
        public static extern IntPtr SendMessageTimeout(
            IntPtr hWnd, uint msg, IntPtr wParam, string lParam,
            uint flags, uint timeout, out IntPtr result);
    }
}

/// <summary>
/// Moves a pre-consolidation config layout into &lt;root&gt;\config, and locks
/// down the credentials directory.
///
/// Same moves migrate-config.bat made, with one behaviour deliberately kept: the
/// credentials ACL is set from SIDs rather than names, because "Users" and
/// "Administrators" are localised and a German or Japanese Windows has neither.
/// </summary>
public sealed class MigrateConfigStep : InstallStep
{
    public override string Title => "Migrating configuration";

    public override double Weight => 3d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not migrate the configuration", () =>
        {
            string root = context.Paths.Root;
            string config = context.Paths.ConfigDir;

            Directory.CreateDirectory(config);

            // Files the pre-consolidation layout kept beside the executable.
            // Moved only when the new location does not already have one, so a
            // reinstall never overwrites live configuration with a stale copy.
            foreach (var name in new[] { "sunshine.conf", "sunshine_state.json" })
            {
                string from = Path.Combine(root, name);
                string to = Path.Combine(config, name);

                if (File.Exists(from) && !File.Exists(to))
                {
                    File.Move(from, to);
                    context.Detail($"Moved {name} into config\\");
                }
            }

            foreach (var name in new[] { "credentials" })
            {
                string from = Path.Combine(root, name);
                string to = Path.Combine(config, name);

                if (Directory.Exists(from) && !Directory.Exists(to))
                {
                    Directory.Move(from, to);
                    context.Detail($"Moved {name}\\ into config\\");

                }
            }

            Directory.CreateDirectory(context.Paths.CredentialsDir);
            SecureCredentials(context);

            // The old script deleted every .txt and .log in the install root at
            // this point. Kept, and kept narrow: it is there to clear logs the
            // pre-consolidation layout wrote beside the binary.
            foreach (var stale in Directory.EnumerateFiles(root, "*.log")
                         .Concat(Directory.EnumerateFiles(root, "*.txt")))
            {
                try
                {
                    File.Delete(stale);
                }
                catch
                {
                    // A log we cannot delete is not worth stopping for.
                }
            }

            return Task.FromResult(StepStatus.Succeeded);
        });
    }

    /// <summary>
    /// Administrators get full control, Users get read, and inheritance is off.
    /// Written with well-known SIDs for the reason the batch file gave in a
    /// comment: the group names are localised.
    /// </summary>
    private static void SecureCredentials(StepContext context)
    {
        var directory = new DirectoryInfo(context.Paths.CredentialsDir);
        var security = directory.GetAccessControl();

        security.SetAccessRuleProtection(isProtected: true, preserveInheritance: false);

        var administrators = new SecurityIdentifier(WellKnownSidType.BuiltinAdministratorsSid, null);
        var users = new SecurityIdentifier(WellKnownSidType.BuiltinUsersSid, null);

        foreach (var existing in security
                     .GetAccessRules(true, false, typeof(SecurityIdentifier))
                     .Cast<FileSystemAccessRule>())
        {
            security.RemoveAccessRuleAll(existing);
        }

        security.AddAccessRule(new FileSystemAccessRule(
            administrators,
            FileSystemRights.FullControl,
            InheritanceFlags.ObjectInherit | InheritanceFlags.ContainerInherit,
            PropagationFlags.None,
            AccessControlType.Allow));

        security.AddAccessRule(new FileSystemAccessRule(
            users,
            FileSystemRights.Read,
            InheritanceFlags.None,
            PropagationFlags.None,
            AccessControlType.Allow));

        directory.SetAccessControl(security);
        context.Detail("Restricted config\\credentials to administrators.");
    }
}

/// <summary>
/// The two exact inbound firewall exceptions Caracal needs.
///
/// TCP is limited to the API and RTSP listeners. UDP is limited to control,
/// video, and audio. Deleting by name before adding keeps upgrades idempotent.
/// </summary>
public sealed class FirewallStep : InstallStep
{
    private const string TcpRuleName = "Caracal TCP 9411-9412";
    private const string UdpRuleName = "Caracal UDP 9413-9415";
    private const string LegacyRuleName = "Caracal";

    private readonly bool _add;

    public FirewallStep(bool add)
    {
        _add = add;
    }

    public override string Title => _add ? "Adding firewall rules" : "Removing firewall rules";

    public override double Weight => 3d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        // Removed on both paths. On install it is the idempotency; on uninstall
        // it is the point. "Sunshine" goes too, because versions before the
        // rename added the exception under that name and an uninstall that left
        // it behind would leave a hole pointing at a path with nothing in it.
        foreach (var name in new[] { TcpRuleName, UdpRuleName, LegacyRuleName, "Sunshine" })
        {
            var deleted = await Netsh(context, "delete", "rule", $"name={name}").ConfigureAwait(false);
            if (deleted.ExitCode == 0)
            {
                context.Detail($"Removed the existing {name} rule.");
            }
        }

        if (!_add)
        {
            return StepStatus.Succeeded;
        }

        string program = context.Paths.HostExe;
        bool allAdded = true;

        var rules = new[]
        {
            (Name: TcpRuleName, Protocol: "tcp", Ports: "9411-9412"),
            (Name: UdpRuleName, Protocol: "udp", Ports: "9413-9415"),
        };

        foreach (var rule in rules)
        {
            var result = await Netsh(
                context, "add", "rule",
                $"name={rule.Name}",
                "dir=in",
                "action=allow",
                $"protocol={rule.Protocol}",
                $"localport={rule.Ports}",
                $"program={program}",
                "enable=yes").ConfigureAwait(false);

            if (result.ExitCode != 0)
            {
                allAdded = false;
                context.Warn($"netsh returned {result.ExitCode} adding {rule.Name}.");
                foreach (var line in result.AllLines)
                {
                    context.Detail(line);
                }
            }
            else
            {
                context.Detail($"Allowed inbound {rule.Protocol.ToUpperInvariant()} {rule.Ports} for {program}");
            }
        }

        return allAdded ? StepStatus.Succeeded : StepStatus.Warned;
    }

    private static Task<ProcessResult> Netsh(StepContext context, params string[] arguments) =>
        ProcessRunner.RunAsync(
            "netsh.exe",
            new[] { "advfirewall", "firewall" }.Concat(arguments),
            context.Paths.Root,
            context.CancellationToken);
}

/// <summary>
/// Registers the service, preserving the start type an existing install had.
///
/// The old pair of batch files carried the start type between runs in
/// &lt;root&gt;\config\service_start_type.txt, because uninstall-service.bat and
/// install-service.bat were separate processes that could not see each other and
/// screen-scraped `sc qc` with findstr to read it. In one process the live
/// service is simply queried. The file is still read when it exists, because an
/// upgrade from a version that wrote one will find it there, and it is deleted
/// once read.
///
/// Components were removable in the old package and "Launch on Startup" was one
/// of them, which is why autostart-service.bat existed as a separate optional
/// script that flipped the service to auto afterwards. Nothing is optional now:
/// a fresh install is Automatic, and an upgrade keeps whatever the machine had.
/// </summary>
public sealed class ServiceStep : InstallStep
{
    public override string Title => "Registering the Caracal service";

    public override double Weight => 6d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        // Registered by installs from before the rename. Removed here, as
        // install-service.bat did, so the two do not both hold the ports.
        if (ServiceControl.Exists(ServiceFacts.LegacyName))
        {
            context.Log($"Removing the legacy {ServiceFacts.LegacyName} service.");

            await ServiceControl.StopAndWaitAsync(
                ServiceFacts.LegacyName, TimeSpan.FromSeconds(30), null, context.CancellationToken)
                .ConfigureAwait(false);

            try
            {
                ServiceControl.Delete(ServiceFacts.LegacyName);
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove {ServiceFacts.LegacyName}: {ex.Message}");
            }
        }

        var startType = ResolveStartType(context);
        context.Shared["service.startType"] = startType;

        string binaryPath = $"\"{context.Paths.HostExe}\" --service";

        try
        {
            await RegisterAsync(context, binaryPath, startType).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            // Cancel pressed during the wait for the old service to go: the
            // engine reports that as a cancel, not as a failed registration.
            throw;
        }
        catch (Exception ex)
        {
            // The service is the product. An install that cannot register it has
            // not installed anything usable, so this is the one configuration
            // step that is fatal rather than a warning.
            string hint = ex is Win32Exception { NativeErrorCode: ErrorServiceMarkedForDelete }
                ? " Something still has the old service open (Services, or the Services tab of Task Manager). " +
                  "Close it and run setup again."
                : string.Empty;

            context.Log($"Could not register the Caracal service: {ex.Message}{hint}", LogLevel.Error);
            return StepStatus.Failed;
        }

        context.Log($"Registered {ServiceFacts.Name}, start type {Describe(startType)}.");
        return StepStatus.Succeeded;
    }

    /// <summary>ERROR_SERVICE_MARKED_FOR_DELETE.</summary>
    private const int ErrorServiceMarkedForDelete = 1072;

    /// <summary>
    /// Registers the service, waiting out a deletion that has not finished.
    ///
    /// The scrub deletes the old service just before this runs, and the service
    /// control manager keeps a deleted service until the last handle to it
    /// closes: its own process exiting, or a tool that listed services a moment
    /// ago. Until then the name is taken, and reconfiguring it fails with
    /// ERROR_SERVICE_MARKED_FOR_DELETE. By this point the old files and the
    /// driver are already gone, so giving up on the first try left a machine
    /// with no service for what is usually a half second of delay.
    /// </summary>
    private static async Task RegisterAsync(
        StepContext context, string binaryPath, ServiceStartType startType)
    {
        var deadline = DateTime.UtcNow + TimeSpan.FromSeconds(30);

        while (true)
        {
            try
            {
                ServiceControl.CreateOrUpdate(
                    ServiceFacts.Name,
                    ServiceFacts.DisplayName,
                    ServiceFacts.Description,
                    binaryPath,
                    startType);
                return;
            }
            catch (Win32Exception ex) when (ex.NativeErrorCode == ErrorServiceMarkedForDelete
                                            && DateTime.UtcNow < deadline)
            {
                context.Detail("The old service is still marked for deletion; waiting for it to go.");
                await Task.Delay(500, context.CancellationToken).ConfigureAwait(false);
            }
        }
    }

    private static ServiceStartType ResolveStartType(StepContext context)
    {
        var existing = ServiceControl.Query(ServiceFacts.Name);
        if (existing.Exists)
        {
            context.Detail($"Keeping the existing start type: {Describe(existing.StartType)}.");
            return existing.StartType;
        }

        // Left by an uninstall from a version that carried the setting in a file.
        string remembered = Path.Combine(context.Paths.ConfigDir, "service_start_type.txt");
        if (File.Exists(remembered))
        {
            try
            {
                string text = File.ReadAllText(remembered).Trim();
                File.Delete(remembered);

                var recovered = text switch
                {
                    "2-delayed" => (ServiceStartType?)ServiceStartType.AutomaticDelayed,
                    "2" => ServiceStartType.Automatic,
                    "3" => ServiceStartType.Manual,
                    "4" => ServiceStartType.Disabled,
                    _ => null,
                };

                if (recovered is not null)
                {
                    context.Detail($"Recovered the start type from a previous install: {Describe(recovered.Value)}.");
                    return recovered.Value;
                }
            }
            catch (Exception ex)
            {
                context.Warn($"Could not read the remembered start type: {ex.Message}");
            }
        }

        // A fresh install starts with the host running at boot, with no choice
        // offered, because that is what a host is for.
        return ServiceStartType.Automatic;
    }

    private static string Describe(ServiceStartType type) => type switch
    {
        ServiceStartType.Automatic => "Automatic",
        ServiceStartType.AutomaticDelayed => "Automatic (Delayed Start)",
        ServiceStartType.Manual => "Manual",
        ServiceStartType.Disabled => "Disabled",
        _ => type.ToString(),
    };
}
