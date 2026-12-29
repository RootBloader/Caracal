using Caracal.Installer.Engine;
using Caracal.Installer.Engine.Native;
using Caracal.Installer.Engine.Steps;
using Caracal.Installer;

static void Assert(bool condition, string message)
{
    if (!condition)
    {
        throw new InvalidOperationException(message);
    }
}

var caracal = ExistingInstallInfo.Classify(
    new[] { "CaracalService" }, Array.Empty<string>(), caracalFiles: false);
Assert(caracal.HasCaracal && !caracal.HasOtherHost, "Caracal service must permit update.");

var sunshine = ExistingInstallInfo.Classify(
    new[] { "SunshineService" }, Array.Empty<string>(), caracalFiles: false);
Assert(!sunshine.HasCaracal && sunshine.HasOtherHost, "Sunshine service must require reinstall.");

var registeredCaracal = ExistingInstallInfo.Classify(
    Array.Empty<string>(), new[] { "Caracal" }, caracalFiles: false);
Assert(registeredCaracal.HasCaracal, "A registered but stopped Caracal install must be detected.");

var mixed = ExistingInstallInfo.Classify(
    new[] { "CaracalService", "ApolloService" }, Array.Empty<string>(), caracalFiles: true);
Assert(mixed.HasCaracal && mixed.HasOtherHost, "A mixed install must require destructive replacement.");

Assert(
    Options.RootFromServiceBinaryPath("\"D:\\Streaming Host\\Caracal.exe\" --service")
        == @"D:\Streaming Host",
    "A quoted custom service path must select its real install directory.");
Assert(
    Options.RootFromServiceBinaryPath(@"D:\Caracal\Caracal.exe --service") == @"D:\Caracal",
    "An unquoted service path must select its real install directory.");

var updateOptions = Options.Parse(new[] { "/silent", "/update" });
Assert(updateOptions.Silent && updateOptions.InstallMode == InstallMode.Update, "/update must be explicit.");
var reinstallOptions = Options.Parse(new[] { "/silent", "/reinstall" });
Assert(reinstallOptions.InstallMode == InstallMode.Reinstall, "/reinstall must be explicit.");

var planPaths = new InstallPaths(@"C:\Program Files\Caracal", @"C:\Temp\CaracalBackup");
var updateSteps = Plans.Install(planPaths, InstallMode.Update).Steps;
int preserveAt = updateSteps.ToList().FindIndex(step => step is PreserveCaracalConfigStep);
int scrubAt = updateSteps.ToList().FindIndex(step => step is ScrubPriorInstallsStep);
int restoreAt = updateSteps.ToList().FindIndex(step => step is RestoreCaracalConfigStep);
int serviceAt = updateSteps.ToList().FindIndex(step => step is ServiceStep);
Assert(preserveAt >= 0 && preserveAt < scrubAt, "Update must save config before the full scrub.");
Assert(restoreAt > scrubAt && restoreAt < serviceAt, "Update must restore config before service activation.");

var reinstallSteps = Plans.Install(planPaths, InstallMode.Reinstall).Steps;
Assert(
    reinstallSteps.All(step => step is not PreserveCaracalConfigStep and not RestoreCaracalConfigStep),
    "Reinstall must not preserve Caracal or Sunshine-family configuration.");

// The gamepad driver survives an update and nothing else.
Assert(
    updateSteps.OfType<ScrubPriorInstallsStep>().Single().KeepsGamepadDriver,
    "Update must keep the ViGEmBus gamepad driver.");
Assert(
    !reinstallSteps.OfType<ScrubPriorInstallsStep>().Single().KeepsGamepadDriver,
    "Reinstall must still remove the gamepad driver.");
Assert(
    !Plans.Install(planPaths, InstallMode.Fresh).Steps.OfType<ScrubPriorInstallsStep>().Single().KeepsGamepadDriver,
    "A fresh install must still remove the gamepad driver.");

// What each pass sees of ViGEmBus is kept, and nothing that only looks similar.
Assert(ScrubFacts.KeptForGamepad(true, "ViGEm Bus Driver"), "The ViGEmBus uninstall entry must be kept.");
Assert(
    ScrubFacts.KeptForGamepad(true, "vigembus.inf Nefarius Software Solutions e.U."),
    "The ViGEmBus driver package must be kept.");
Assert(
    ScrubFacts.KeptForGamepad(true, "Nefarius Virtual Gamepad Emulation Bus"),
    "The ViGEmBus bus device must be kept.");
Assert(
    !ScrubFacts.KeptForGamepad(true, "sunshinevirtualdisplaydriver.inf Sunshine"),
    "The display driver must still be removed on update.");
Assert(!ScrubFacts.KeptForGamepad(true, "Caracal"), "Caracal's own uninstall entry must still run.");
Assert(!ScrubFacts.KeptForGamepad(false, "ViGEm Bus Driver"), "Without the flag, ViGEmBus is removed as before.");

string testRoot = Path.Combine(Path.GetTempPath(), "CaracalInstallerTests", Guid.NewGuid().ToString("N"));
string source = Path.Combine(testRoot, "source");
string backup = Path.Combine(testRoot, "backup");
string restored = Path.Combine(testRoot, "restored");

try
{
    Directory.CreateDirectory(Path.Combine(source, "credentials"));
    File.WriteAllText(Path.Combine(source, "sunshine.conf"), "sunshine_name = Test Host");
    File.WriteAllText(Path.Combine(source, "sunshine_state.json"), "{\"root\":{\"named_devices\":[]}}");
    File.WriteAllText(Path.Combine(source, "credentials", "cakey.pem"), "private-key");

    ConfigPreserver.CopyDirectory(source, backup);

    Directory.CreateDirectory(restored);
    File.WriteAllText(Path.Combine(restored, "sunshine.conf"), "new default");
    ConfigPreserver.CopyDirectory(backup, restored);

    Assert(
        File.ReadAllText(Path.Combine(restored, "sunshine.conf")) == "sunshine_name = Test Host",
        "Restore must overwrite packaged defaults with the user's config.");
    Assert(
        File.ReadAllText(Path.Combine(restored, "credentials", "cakey.pem")) == "private-key",
        "Restore must preserve the host private key.");
    Assert(
        File.Exists(Path.Combine(restored, "sunshine_state.json")),
        "Restore must preserve paired-client state.");
}
finally
{
    if (Directory.Exists(testRoot))
    {
        Directory.Delete(testRoot, recursive: true);
    }
}

// The old-layout cleanup runs on every install, right after the payload is written.
foreach (var mode in new[] { InstallMode.Fresh, InstallMode.Update, InstallMode.Reinstall })
{
    var modeSteps = Plans.Install(planPaths, mode).Steps.ToList();
    int extractAt = modeSteps.FindIndex(step => step is ExtractPayloadStep);
    int oldLayoutAt = modeSteps.FindIndex(step => step is RemoveOldLayoutStep);
    Assert(
        extractAt >= 0 && oldLayoutAt == extractAt + 1,
        $"{mode} must remove the old layout straight after writing the payload.");
}

// An install over the flat layout loses the old copies of what moved into app\, and nothing else.
string layoutRoot = Path.Combine(Path.GetTempPath(), "CaracalInstallerTests", Guid.NewGuid().ToString("N"));
try
{
    void Touch(string relative)
    {
        string path = Path.Combine(layoutRoot, relative);
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, relative);
    }

    string[] moved =
    {
        "hostfxr.dll", "hostpolicy.dll", "coreclr.dll", "wpfgfx_cor3.dll", "Caracal.dll",
        "Caracal.deps.json", "Caracal.runtimeconfig.json", "createdump.exe",
    };
    foreach (string name in moved)
    {
        Touch(name);
        Touch(Path.Combine("app", name));
    }

    foreach (string name in new[] { "Caracal.exe", "CaracalSetup.exe", "zlib1.dll", "LICENSE", "NOTICE" })
    {
        Touch(name);
    }

    // A name the current layout keeps in the root stays there even if app\ has one.
    Touch(Path.Combine("app", "zlib1.dll"));
    Touch(Path.Combine("de", "PresentationCore.resources.dll"));
    Touch(Path.Combine("de", "WindowsBase.resources.dll"));
    Touch(Path.Combine("zh-Hant", "System.Xaml.resources.dll"));
    // A culture-named folder with anything else in it is not the old layout's.
    Touch(Path.Combine("ja", "notes.txt"));
    Touch(Path.Combine("ja", "PresentationCore.resources.dll"));
    Touch(Path.Combine("config", "sunshine.conf"));
    Touch(Path.Combine("tools", "dxgi-info.exe"));
    Touch("plugin.dll");
    foreach (string script in OldLayout.Scripts)
    {
        Touch(Path.Combine("scripts", script));
    }

    var layoutRun = new InstallEngine(
            new InstallPlan("Old layout", new IInstallStep[] { new RemoveOldLayoutStep() }),
            new InstallPaths(layoutRoot), silent: true)
        .RunAsync(CancellationToken.None).GetAwaiter().GetResult();
    Assert(layoutRun.Succeeded, "Removing the old layout must succeed.");

    foreach (string name in moved)
    {
        Assert(!File.Exists(Path.Combine(layoutRoot, name)), $"The old root copy of {name} must be removed.");
        Assert(File.Exists(Path.Combine(layoutRoot, "app", name)), $"app\\{name} must stay.");
    }

    foreach (string name in new[] { "Caracal.exe", "CaracalSetup.exe", "zlib1.dll", "LICENSE", "NOTICE", "plugin.dll" })
    {
        Assert(File.Exists(Path.Combine(layoutRoot, name)), $"{name} must stay in the root.");
    }

    Assert(!Directory.Exists(Path.Combine(layoutRoot, "de")), "A culture folder of satellite assemblies must go.");
    Assert(!Directory.Exists(Path.Combine(layoutRoot, "zh-Hant")), "zh-Hant must go like de.");
    Assert(
        File.Exists(Path.Combine(layoutRoot, "ja", "notes.txt"))
            && File.Exists(Path.Combine(layoutRoot, "ja", "PresentationCore.resources.dll")),
        "A culture folder holding other files must be left whole.");
    Assert(!Directory.Exists(Path.Combine(layoutRoot, "scripts")), "scripts\\ must go with its batch files.");
    Assert(File.Exists(Path.Combine(layoutRoot, "config", "sunshine.conf")), "config\\ must stay.");
    Assert(File.Exists(Path.Combine(layoutRoot, "tools", "dxgi-info.exe")), "tools\\ must stay.");

    var secondRun = new InstallEngine(
            new InstallPlan("Old layout again", new IInstallStep[] { new RemoveOldLayoutStep() }),
            new InstallPaths(layoutRoot), silent: true)
        .RunAsync(CancellationToken.None).GetAwaiter().GetResult();
    Assert(
        secondRun.Succeeded && secondRun.Steps.Single().Status == StepStatus.Skipped,
        "An install that already has the app\\ layout must find nothing to remove.");

    // A scripts\ folder with something of its own in it keeps that file.
    foreach (string script in OldLayout.Scripts)
    {
        Touch(Path.Combine("scripts", script));
    }

    Touch(Path.Combine("scripts", "do-before-stream.cmd"));
    new InstallEngine(
            new InstallPlan("Old scripts", new IInstallStep[] { new RemoveOldLayoutStep() }),
            new InstallPaths(layoutRoot), silent: true)
        .RunAsync(CancellationToken.None).GetAwaiter().GetResult();
    Assert(
        OldLayout.Scripts.All(script => !File.Exists(Path.Combine(layoutRoot, "scripts", script)))
            && File.Exists(Path.Combine(layoutRoot, "scripts", "do-before-stream.cmd")),
        "Only the old layout's batch files may be removed from scripts\\.");
}
finally
{
    if (Directory.Exists(layoutRoot))
    {
        Directory.Delete(layoutRoot, recursive: true);
    }
}

// Payload entries are written under the install root and nowhere else.
string payloadRoot = Path.Combine(Path.GetTempPath(), "CaracalPayloadRoot");
string payloadRootFull = Path.GetFullPath(payloadRoot);
Assert(
    PayloadArchive.ResolveTarget(payloadRoot, "config/sunshine.conf")
        == Path.Combine(payloadRootFull, "config", "sunshine.conf"),
    "A plain payload entry must land under the root.");
Assert(
    PayloadArchive.ResolveTarget(payloadRoot, "a/../b.txt") == Path.Combine(payloadRootFull, "b.txt"),
    "An entry that climbs and comes back inside the root is allowed.");
foreach (var hostile in new[]
         {
             "../evil.dll", @"..\..\evil.dll", "a/../../evil.dll",
             @"C:\Windows\evil.dll", "/evil.dll", @"\\server\share\evil.dll",
         })
{
    bool refused = false;
    try
    {
        PayloadArchive.ResolveTarget(payloadRoot, hostile);
    }
    catch (InvalidDataException)
    {
        refused = true;
    }

    Assert(refused, $"The payload entry \"{hostile}\" must be refused.");
}

// A tool that outlives its limit is ended and reported; one that finishes keeps its own exit code.
var slow = ProcessRunner.RunAsync(
        "cmd.exe", new[] { "/c", "ping -n 30 127.0.0.1 >nul" }, null,
        CancellationToken.None, TimeSpan.FromSeconds(1))
    .GetAwaiter().GetResult();
Assert(slow.TimedOut && slow.ExitCode == -1, "A process that outlives its limit must be ended and reported.");
var quick = ProcessRunner.RunAsync(
        "cmd.exe", new[] { "/c", "exit 7" }, null,
        CancellationToken.None, TimeSpan.FromSeconds(30))
    .GetAwaiter().GetResult();
Assert(!quick.TimedOut && quick.ExitCode == 7, "A process inside its limit must keep its own exit code.");

// What one step stores is there for the steps after it.
var sharedPlan = new InstallPlan("Shared state", new IInstallStep[] { new StoreSharedStep(), new ReadSharedStep() });
var sharedRun = new InstallEngine(
        sharedPlan, new InstallPaths(Path.Combine(Path.GetTempPath(), "CaracalSharedProbe")), silent: true)
    .RunAsync(CancellationToken.None).GetAwaiter().GetResult();
Assert(sharedRun.Succeeded && ReadSharedStep.Seen == 42, "A step's context must share its dictionary with the next step.");

Console.WriteLine("Installer update tests passed.");

sealed class StoreSharedStep : IInstallStep
{
    public string Title => "Store a value";

    public double Weight => 1d;

    public Task<StepStatus> RunAsync(StepContext context)
    {
        context.Shared["probe"] = 42;
        return Task.FromResult(StepStatus.Succeeded);
    }
}

sealed class ReadSharedStep : IInstallStep
{
    public static int Seen { get; private set; } = -1;

    public string Title => "Read it back";

    public double Weight => 1d;

    public Task<StepStatus> RunAsync(StepContext context)
    {
        Seen = context.Shared.TryGetValue("probe", out var value) ? (int)value : -1;
        return Task.FromResult(StepStatus.Succeeded);
    }
}
