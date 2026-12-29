using System.Collections.Generic;
using Caracal.Installer.Engine.Steps;

namespace Caracal.Installer.Engine;

/// <summary>
/// The two orderings the installer knows.
///
/// This is the whole of what used to be spread across project.nsi's generated
/// sections, caracal-setup.ps1's two branches and seven batch files. Adding a
/// thing the installer does means writing one <see cref="IInstallStep"/> and
/// adding a line here.
///
/// There is no component selection and nothing here is conditional on one. The
/// old package offered eight CPack components — tools, the ViGEmBus installer,
/// the display driver, the Steam audio drivers, "Launch on Startup" — and a user
/// who unticked one got a host missing a feature with nothing to explain why it
/// was missing. Everything installs.
/// </summary>
public static class Plans
{
    /// <summary>
    /// Install order, which is the old script's order with the file copy folded
    /// in where NSIS used to do it and the two service scripts merged.
    ///
    /// Sequenced rather than sorted: the permissions reset has to follow the
    /// copy, the config migration has to follow the permissions reset, and the
    /// activation has to be last because it is what makes the install live.
    /// </summary>
    public static InstallPlan Install(InstallPaths paths, InstallMode mode)
    {
        var steps = new List<IInstallStep>
        {
            new PreflightStep(mode),
        };

        if (mode == InstallMode.Update)
        {
            steps.Add(new PreserveCaracalConfigStep());
        }

        steps.AddRange(new IInstallStep[]
        {
            // An update keeps the gamepad driver; see the step.
            new ScrubPriorInstallsStep(keepGamepadDriver: mode == InstallMode.Update),
            new StopHostStep(),
            new ExtractPayloadStep(),
            // After the extract, because it reads app\ to know what moved there.
            new RemoveOldLayoutStep(),
            new StageSetupStep(),
            new ResetPermissionsStep(),
        });

        if (mode == InstallMode.Update)
        {
            steps.Add(new RestoreCaracalConfigStep());
        }

        steps.AddRange(new IInstallStep[]
        {
            new UpdatePathStep(add: true),
            new MigrateConfigStep(),
            new FirewallStep(add: true),
            new ServiceStep(),
            new RemoveLegacyIdentityStep(),
            new InstallDisplayDriverStep(),
            new ShortcutsStep(),
            new RegisterLogonUiStep(),
            new RegisterUninstallStep(),
            new ActivateStep(),
        });

        return new InstallPlan(mode == InstallMode.Update ? "Update" : "Install", steps);
    }

    /// <summary>
    /// Uninstall order. The NVIDIA restore and the driver removal both need files
    /// that the last step deletes, so the file removal is last; the service goes
    /// first so nothing is holding those files open.
    /// </summary>
    public static InstallPlan Uninstall(InstallPaths paths, bool removeEverything) =>
        new("Uninstall", new List<IInstallStep>
        {
            new RemoveServiceStep(),
            new FirewallStep(add: false),
            new RestoreNvidiaPreferencesStep(),
            new UpdatePathStep(add: false),
            new RemoveDisplayDriverStep(),
            new RemoveRegistrationsStep(),
            new RemoveFilesStep(removeEverything),
        });
}
