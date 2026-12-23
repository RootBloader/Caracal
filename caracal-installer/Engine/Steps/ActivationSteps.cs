using System;
using System.Diagnostics;
using System.IO;
using System.Security.Cryptography;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;
using Microsoft.Win32;

namespace Caracal.Installer.Engine.Steps;

/// <summary>
/// Removes the client certificate the standalone Caracal app used to keep so it
/// could pair with the local host.
///
/// Before the app moved into the host process it configured the host by pairing
/// with it as if it were a remote Moonlight client, so it generated an RSA key,
/// wrote it unprotected to %LOCALAPPDATA%\Caracal\client.pfx and persisted a copy
/// in the Windows key store. Nothing presents that key any more, and it would
/// still open a full streaming session if anything did.
///
/// Order matters: keyname.txt is the only record of which key container in the
/// Windows store is ours, so the container goes first. Deleting the name file
/// first would orphan a key nobody can identify again.
///
/// This runs from the installer rather than from the app because the installed
/// host runs as LocalSystem, where %LOCALAPPDATA% is the service account's
/// profile. The installer runs as the person installing, so it sees the real one.
/// The pairing rows those certificates created are cleared separately, by the
/// host itself at startup.
/// </summary>
public sealed class RemoveLegacyIdentityStep : InstallStep
{
    public override string Title => "Removing the old app credential";

    public override double Weight => 1d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not remove the old app credential", () =>
        {
            string stateDir = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Caracal");

            if (!Directory.Exists(stateDir))
            {
                context.Detail("Nothing to remove.");
                return Task.FromResult(StepStatus.Skipped);
            }

            string keyNameFile = Path.Combine(stateDir, "keyname.txt");
            if (File.Exists(keyNameFile))
            {
                try
                {
                    string keyName = File.ReadAllText(keyNameFile).Trim();
                    if (keyName.Length > 0)
                    {
                        using var key = CngKey.Open(keyName);
                        key.Delete();
                        context.Detail("Deleted the stored private key.");
                    }
                }
                catch
                {
                    // Already gone, or not ours to open. The name file goes either
                    // way, because it names nothing useful now.
                    context.Detail("No stored private key to delete.");
                }
            }

            int removed = 0;
            foreach (var name in new[] { "client.pfx", "keyname.txt", "uniqueid.txt", "servercert.pem" })
            {
                string path = Path.Combine(stateDir, name);
                if (!File.Exists(path))
                {
                    continue;
                }

                try
                {
                    File.Delete(path);
                    removed++;
                }
                catch (Exception ex)
                {
                    context.Warn($"Could not remove {name}: {ex.Message}");
                }
            }

            context.Detail(removed > 0
                ? $"Removed {removed} file(s) the old app used to pair with this host."
                : "Nothing to remove.");

            return Task.FromResult(removed > 0 ? StepStatus.Succeeded : StepStatus.Skipped);
        });
    }
}

/// <summary>
/// Start Menu entries.
///
/// --shortcut starts the service if it is not running, elevating through
/// --shortcut-admin to do it, then brings the window up. The log entry beside it
/// points at a text file, so Windows would give it whatever icon .log happens to
/// be associated with — Notepad's on a stock machine, anything at all on a
/// developer's — which is why it is given caracal-log.ico explicitly.
/// </summary>
public sealed class ShortcutsStep : InstallStep
{
    public override string Title => "Creating Start Menu entries";

    public override double Weight => 2d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not create the Start Menu entries", () =>
        {
            string folder = Path.Combine(Shortcuts.ProgramsFolder, "Caracal");

            Shortcuts.Create(
                Path.Combine(folder, "Caracal.lnk"),
                context.Paths.HostExe,
                arguments: "--shortcut",
                workingDirectory: context.Paths.Root,
                description: "Caracal game stream host");

            Shortcuts.Create(
                Path.Combine(folder, "Caracal Log.lnk"),
                Path.Combine(context.Paths.ConfigDir, "sunshine.log"),
                workingDirectory: context.Paths.Root,
                iconPath: Path.Combine(context.Paths.Root, "assets", "icons", "caracal-log.ico"),
                description: "Caracal host log");

            // Names earlier versions used. Deleting them here is what takes them
            // off an upgrader's Start Menu.
            foreach (var stale in new[]
                     {
                         "Caracal Host.lnk",
                         "Sunshine documentation.url",
                         "LizardByte Web Site.url",
                         "LizardByte Support.url",
                     })
            {
                if (Shortcuts.Delete(Path.Combine(folder, stale)))
                {
                    context.Detail($"Removed the stale {stale} entry.");
                }
            }

            return Task.FromResult(StepStatus.Succeeded);
        });
    }
}

/// <summary>
/// Registers the product in Installed apps, so Windows has an uninstall entry
/// pointing at the staged copy of this installer. NSIS wrote these values itself;
/// with NSIS gone they are written here.
/// </summary>
public sealed class RegisterUninstallStep : InstallStep
{
    public const string UninstallKey =
        @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Caracal";

    public override string Title => "Registering with Windows";

    public override double Weight => 1d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not register with Installed apps", () =>
        {
            using var key = Registry.LocalMachine.CreateSubKey(UninstallKey, writable: true);

            key.SetValue("DisplayName", "Caracal");
            key.SetValue("DisplayVersion", BuildInfo.Version);
            key.SetValue("Publisher", "Caracal");
            key.SetValue("InstallLocation", context.Paths.Root);
            key.SetValue("DisplayIcon", context.Paths.HostExe);
            key.SetValue("UninstallString", $"\"{context.Paths.SetupExe}\" /uninstall");
            key.SetValue("QuietUninstallString", $"\"{context.Paths.SetupExe}\" /uninstall /silent");
            key.SetValue("NoModify", 1, RegistryValueKind.DWord);
            key.SetValue("NoRepair", 1, RegistryValueKind.DWord);

            // Shown as the size in Installed apps, in KB, which is the unit the
            // key is defined in.
            try
            {
                long bytes = PayloadSource.Current?.TotalUncompressedBytes ?? 0;
                if (bytes > 0)
                {
                    key.SetValue("EstimatedSize", (int)(bytes / 1024), RegistryValueKind.DWord);
                }
            }
            catch
            {
                // A missing size costs a blank column and nothing else.
            }

            return Task.FromResult(StepStatus.Succeeded);
        });
    }
}

/// <summary>
/// Starts the settings window at logon, in the session the person is in.
///
/// The service runs the host in the console session, because that is the only
/// desktop capture can read. Windows session isolation means a window created
/// there is invisible to anyone connected over RDP, so the host cannot simply
/// open one. Letting Windows start the UI at logon puts it in the right session
/// as the right user with no token juggling at all, which is both simpler and
/// more reliable than a service reaching across sessions. The UI attaches to the
/// host over a named pipe once it is up.
/// </summary>
public sealed class RegisterLogonUiStep : InstallStep
{
    public const string RunKey = @"SOFTWARE\Microsoft\Windows\CurrentVersion\Run";

    public override string Title => "Setting up the settings window";

    public override double Weight => 1d;

    public override Task<StepStatus> RunAsync(StepContext context)
    {
        return TolerateAsync(context, "Could not register the settings window", () =>
        {
            string command = $"\"{context.Paths.HostExe}\" --ui";

            using var key = Registry.LocalMachine.CreateSubKey(RunKey, writable: true);
            key.SetValue("Caracal", command);
            context.Detail($"Registered: {command}");

            return Task.FromResult(StepStatus.Succeeded);
        });
    }
}

/// <summary>
/// Starts the service and opens the settings window — the post-install
/// activation, kept as it was.
///
/// The person installing is already logged in, so their logon has been and gone;
/// the window is started now rather than making them sign out to see it.
///
/// Known wart, carried over deliberately rather than changed under the user: the
/// installer runs elevated, so the window it starts here inherits that token and
/// runs as administrator until the next logon starts it normally. The old script
/// had the same behaviour for the same reason. Fixing it means launching through
/// the shell's token, which is a behaviour change and belongs in its own commit.
/// </summary>
public sealed class ActivateStep : InstallStep
{
    public override string Title => "Starting Caracal";

    public override double Weight => 8d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        var startType = context.Shared.TryGetValue("service.startType", out var value)
            ? (ServiceStartType)value
            : ServiceStartType.Automatic;

        if (startType == ServiceStartType.Disabled)
        {
            // An upgrade of a machine where somebody deliberately disabled the
            // service should not quietly start it.
            context.Log("The service is set to Disabled on this machine; leaving it stopped.");
        }
        else
        {
            try
            {
                bool started = await ServiceControl.StartAndWaitAsync(
                    ServiceFacts.Name,
                    TimeSpan.FromSeconds(60),
                    waited => context.Report(Math.Min(waited.TotalSeconds / 60d, 0.8d)),
                    context.CancellationToken).ConfigureAwait(false);

                if (started)
                {
                    context.Log("The Caracal service is running.");
                }
                else
                {
                    context.Warn(
                        "The Caracal service did not reach Running within 60 seconds. " +
                        "Check config\\sunshine.log for what it reported.");
                }
            }
            catch (Exception ex)
            {
                context.Warn($"Could not start the Caracal service: {ex.Message}");
            }
        }

        context.Report(0.85d);

        if (!context.Silent)
        {
            try
            {
                Process.Start(new ProcessStartInfo
                {
                    FileName = context.Paths.HostExe,
                    Arguments = "--ui",
                    WorkingDirectory = context.Paths.Root,
                    UseShellExecute = false,
                });

                context.Detail("Opened the settings window.");
            }
            catch (Exception ex)
            {
                context.Warn($"Could not open the settings window: {ex.Message}");
            }
        }

        context.Report(1d);
        return StepStatus.Succeeded;
    }
}

/// <summary>Version stamped in at build time by the packaging step.</summary>
public static class BuildInfo
{
    public static string Version =>
        System.Reflection.Assembly.GetExecutingAssembly()
            .GetCustomAttributes(typeof(System.Reflection.AssemblyInformationalVersionAttribute), false)
            is System.Reflection.AssemblyInformationalVersionAttribute[] { Length: > 0 } attributes
            ? attributes[0].InformationalVersion.Split('+')[0]
            : "0.0.0";
}
