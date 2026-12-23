using System;
using System.IO;
using System.Linq;
using System.Threading;
using System.Windows;
using Caracal.Installer.Engine;
using Caracal.Installer.Engine.Native;
using Caracal.Installer.UI;

namespace Caracal.Installer;

/// <summary>
/// Command line, as parsed. Deliberately small: there is no /components and no
/// feature switch, because there are no optional components.
/// </summary>
public sealed record Options
{
    public bool Uninstall { get; init; }

    public bool Silent { get; init; }

    /// <summary>
    /// Where to install. Defaults to Program Files\Caracal, and on an upgrade to
    /// wherever the existing install already is, so an install that was moved
    /// stays where it was put.
    /// </summary>
    public string Root { get; init; } = string.Empty;

    /// <summary>
    /// Uninstall only: whether config\ goes too. The old uninstaller asked this
    /// with a MessageBox defaulting to No, so the default here is also to keep it.
    /// </summary>
    public bool RemoveEverything { get; init; }

    /// <summary>
    /// Existing-host behavior. Null means the interactive UI asks, while a
    /// silent run defaults to a fresh install and refuses to make a destructive
    /// choice on the caller's behalf.
    /// </summary>
    public InstallMode? InstallMode { get; init; }

    /// <summary>
    /// Unpack the payload to a directory and do nothing else. Not an install: it
    /// registers nothing and starts nothing. It is here because the payload is
    /// the one part of this installer with no other way to inspect it, and
    /// because "what is actually in the package" was a question the NSIS build
    /// could only answer by running it.
    /// </summary>
    public string? ExtractTo { get; init; }

    public static Options Parse(string[] args)
    {
        bool uninstall = false;
        bool silent = false;
        bool removeEverything = false;
        InstallMode? installMode = null;
        string? root = null;
        string? extractTo = null;

        for (int i = 0; i < args.Length; i++)
        {
            string arg = args[i].TrimStart('-', '/').ToLowerInvariant();

            switch (arg)
            {
                case "uninstall" or "u":
                    uninstall = true;
                    break;

                case "silent" or "s" or "quiet" or "q":
                    silent = true;
                    break;

                case "purge":
                    removeEverything = true;
                    break;

                case "update":
                    installMode = Engine.InstallMode.Update;
                    break;

                case "reinstall":
                    installMode = Engine.InstallMode.Reinstall;
                    break;

                case "dir" or "d":
                    if (i + 1 < args.Length)
                    {
                        root = args[++i];
                    }

                    break;

                case "extract":
                    if (i + 1 < args.Length)
                    {
                        extractTo = args[++i];
                    }

                    break;
            }
        }

        return new Options
        {
            Uninstall = uninstall,
            Silent = silent,
            RemoveEverything = removeEverything,
            InstallMode = installMode,
            ExtractTo = extractTo,
            Root = root ?? DefaultRoot(uninstall),
        };
    }

    private static string DefaultRoot(bool uninstall)
    {
        // On an uninstall the installer is running from inside the install
        // directory, which is the most reliable answer available.
        if (uninstall)
        {
            string? here = Path.GetDirectoryName(Environment.ProcessPath);
            if (!string.IsNullOrEmpty(here) && File.Exists(Path.Combine(here, "Caracal.exe")))
            {
                return here;
            }
        }

        // An upgrade goes wherever the machine already has it.
        try
        {
            using var key = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(
                Engine.Steps.RegisterUninstallStep.UninstallKey);

            if (key?.GetValue("InstallLocation") is string existing &&
                !string.IsNullOrWhiteSpace(existing))
            {
                return existing;
            }
        }
        catch
        {
            // No prior install, or a key we cannot read. Fall through.
        }

        // A damaged or hand-made install may have lost its Installed apps entry
        // while its service and config are still live. Follow the service image
        // path so Update does not silently look in the default directory and
        // miss the identity it was asked to preserve.
        try
        {
            foreach (string serviceName in new[] { Engine.Steps.ServiceFacts.Name, "Caracal" })
            {
                var service = ServiceControl.Query(serviceName);
                string? serviceRoot = RootFromServiceBinaryPath(service.BinaryPath);
                if (service.Exists && !string.IsNullOrWhiteSpace(serviceRoot))
                {
                    return serviceRoot;
                }
            }
        }
        catch
        {
            // No readable Caracal service. Use the normal location below.
        }

        return Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Caracal");
    }

    internal static string? RootFromServiceBinaryPath(string command)
    {
        string text = command.Trim();
        if (text.Length == 0)
        {
            return null;
        }

        string executable;
        if (text[0] == '"')
        {
            int closingQuote = text.IndexOf('"', 1);
            if (closingQuote < 0)
            {
                return null;
            }

            executable = text[1..closingQuote];
        }
        else
        {
            int extension = text.IndexOf(".exe", StringComparison.OrdinalIgnoreCase);
            if (extension < 0)
            {
                return null;
            }

            executable = text[..(extension + 4)].Trim();
        }

        return Path.GetDirectoryName(executable);
    }
}

public partial class App : Application
{
    [STAThread]
    public static int Main(string[] args)
    {
        var options = Options.Parse(args);

        // A WinExe is built with the GUI subsystem, so it starts with no console
        // and everything written to stdout goes nowhere. Both headless paths
        // borrow the console of whatever launched them, which is what makes
        // `CaracalSetup.exe /silent` behave like a command in a shell rather than
        // a program that returns an exit code and says nothing.
        if (options.Silent || options.ExtractTo is not null)
        {
            AttachParentConsole();
        }

        if (options.ExtractTo is not null)
        {
            return RunExtract(options.ExtractTo);
        }

        var paths = new InstallPaths(options.Root)
        {
            LogPath = Path.Combine(
                Path.GetTempPath(),
                "Caracal",
                "logs",
                options.Uninstall ? "uninstall" : "install",
                $"{DateTime.Now:yyyyMMdd_HHmmss}.log"),
        };

        if (options.Silent)
        {
            return RunSilent(options, paths);
        }

        var app = new App();
        app.InitializeComponent();

        var existing = options.Uninstall ? ExistingInstallInfo.None : ExistingInstallInfo.Detect(paths);
        var installMode = existing.HasOtherHost
            ? Engine.InstallMode.Reinstall
            : options.InstallMode
              ?? (existing.HasCaracal ? Engine.InstallMode.Update : Engine.InstallMode.Fresh);

        var model = new InstallViewModel(
            paths, options.Uninstall, options.RemoveEverything, installMode, existing);
        var window = new MainWindow(model);

        app.MainWindow = window;
        window.Show();

        return app.Run();
    }

    private static void AttachParentConsole()
    {
        const uint ATTACH_PARENT_PROCESS = 0xFFFFFFFF;

        if (!NativeConsole.AttachConsole(ATTACH_PARENT_PROCESS))
        {
            return;
        }

        // Console.Out was bound to a null writer when the process started with no
        // console, and attaching one afterwards does not rebind it. Both streams
        // are reopened by hand onto the console that now exists.
        try
        {
            var stdout = Console.OpenStandardOutput();
            var stderr = Console.OpenStandardError();

            Console.SetOut(new StreamWriter(stdout) { AutoFlush = true });
            Console.SetError(new StreamWriter(stderr) { AutoFlush = true });
        }
        catch
        {
            // Nothing useful to do if the console cannot be reopened; the log
            // file still has every line.
        }
    }

    private static class NativeConsole
    {
        [System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError = true)]
        [return: System.Runtime.InteropServices.MarshalAs(
            System.Runtime.InteropServices.UnmanagedType.Bool)]
        public static extern bool AttachConsole(uint processId);
    }

    /// <summary>
    /// Unpacks the payload and stops. Needs no elevation, because it touches
    /// nothing outside the directory it was given.
    /// </summary>
    private static int RunExtract(string destination)
    {
        try
        {
            if (!PayloadSource.TryOpen(out string? error))
            {
                Console.Error.WriteLine(
                    error ?? "This setup executable has no payload attached.");

                return 1;
            }

            var payload = PayloadSource.Current!;
            Directory.CreateDirectory(destination);

            Console.WriteLine(
                $"{payload.EntryCount} files, {payload.TotalUncompressedBytes / (1024 * 1024)} MB -> {destination}");

            var clock = System.Diagnostics.Stopwatch.StartNew();
            long lastPercent = -1;

            var progress = new Progress<long>(written =>
            {
                long percent = written * 100 / Math.Max(payload.TotalUncompressedBytes, 1);
                if (percent != lastPercent && percent % 10 == 0)
                {
                    lastPercent = percent;
                    Console.WriteLine($"  {percent}%");
                }
            });

            payload.ExtractAsync(destination, progress, CancellationToken.None)
                .GetAwaiter().GetResult();

            clock.Stop();
            Console.WriteLine($"Done in {clock.Elapsed.TotalSeconds:F1} s.");
            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine(ex.ToString());
            return 1;
        }
    }

    /// <summary>
    /// No window, no prompts, exit code says what happened. This is the path CI
    /// and any management tool takes, and it is the same engine and the same plan
    /// as the windowed run — the old arrangement had NSIS branch on IfSilent and
    /// pass -Silent through to a script that then behaved slightly differently.
    /// </summary>
    private static int RunSilent(Options options, InstallPaths paths)
    {
        if (!Elevation.IsElevated)
        {
            Console.Error.WriteLine("Caracal setup must run as administrator.");
            return 5;
        }

        var plan = options.Uninstall
            ? Plans.Uninstall(paths, options.RemoveEverything)
            : Plans.Install(paths, options.InstallMode ?? Engine.InstallMode.Fresh);

        var engine = new InstallEngine(plan, paths, silent: true);

        engine.Logged += line =>
        {
            var writer = line.Level == LogLevel.Error ? Console.Error : Console.Out;
            writer.WriteLine($"[{line.Level.ToString().ToUpperInvariant()}] {line.Text}");
        };

        try
        {
            var result = engine.RunAsync(CancellationToken.None).GetAwaiter().GetResult();

            if (!result.Succeeded)
            {
                return 1;
            }

            // 3010 is the Windows convention for "succeeded, a restart is needed",
            // which management tools act on. Warnings that mention a reboot are
            // the driver's, and they are the only ones that can produce it.
            bool wantsReboot = result.Warnings.Any(
                w => w.Note?.Contains("reboot", StringComparison.OrdinalIgnoreCase) == true);

            return wantsReboot ? 3010 : 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine(ex.Message);
            return 1;
        }
    }
}
