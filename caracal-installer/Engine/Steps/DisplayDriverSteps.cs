using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Management;
using System.Security.Cryptography.X509Certificates;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using Caracal.Installer.Engine.Native;
using Microsoft.Win32;

namespace Caracal.Installer.Engine.Steps;

internal static class DisplayDriverFacts
{
    public const string HardwareId = @"Root\SunshineVirtualDisplay";

    public const string ClassGuid = "{4d36e968-e325-11ce-bfc1-08002be10318}";

    public const string InstanceId = @"ROOT\DISPLAY\0000";

    public const string InfName = "SunshineVirtualDisplayDriver.inf";

    public const string CertificateSubject = "CN=Sunshine Virtual Display Release Signing";

    public const string VulkanLayerKey = @"SOFTWARE\Khronos\Vulkan\ImplicitLayers";
}

/// <summary>
/// Installs the virtual display driver.
///
/// Shipped exactly as libvirtualdisplay publishes it, so Caracal and Sunshine
/// share one driver identity rather than installing two that collide. Its catalog
/// is signed by CN=Sunshine Virtual Display Release Signing, which is self-signed:
/// subject equals issuer and the chain is one element long. Windows will not
/// install the package unless that certificate is trusted, so it is imported into
/// Root, because a self-signed chain has nowhere else to terminate, and into
/// TrustedPublisher so the driver installs without prompting.
///
/// The first pnputil pass stages the package. Exit code 259 means the
/// display node doesn't exist yet. After node creation, the second pass
/// binds the driver. Without it the stream starts with no picture.
/// </summary>
public sealed class InstallDisplayDriverStep : InstallStep
{
    public override string Title => "Installing the virtual display driver";

    /// <summary>
    /// pnputil runs twice and each pass talks to PnP, which is slow and variable —
    /// seconds, not milliseconds. Weighted well above the registry steps for that
    /// reason, and it is the second-largest slice of the bar after the file copy.
    /// </summary>
    public override double Weight => 20d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        string driverDir = context.Paths.DisplayDriverDir;
        string inf = Path.Combine(driverDir, DisplayDriverFacts.InfName);
        string cer = Path.Combine(driverDir, "SunshineVirtualDisplayDriver.cer");
        string nefconc = Path.Combine(driverDir, "nefconc.exe");

        if (!File.Exists(inf))
        {
            context.Warn(
                $"No driver package at {driverDir}. Caracal will still stream your real monitor; " +
                "headless and client-resolution modes need this driver.");

            return StepStatus.Warned;
        }

        context.Report(0.05d);

        try
        {
            TrustCertificate(context, cer);
        }
        catch (Exception ex)
        {
            context.Warn(
                $"Could not trust the driver certificate: {ex.Message}. " +
                "Windows will refuse to install the driver package without it.");

            return StepStatus.Warned;
        }

        context.Report(0.2d);

        // First pass: stage the package in the driver store.
        await StageAsync(context, inf, "Staging the driver package").ConfigureAwait(false);
        context.Report(0.45d);

        // Never a second node. Two bound to one hardware id fight each other (the
        // failure ScrubPriorInstallsStep documents), and nefconc will happily make
        // another. The scrub is what normally clears the old one, but it finds it
        // through pnputil's English labels and a description that is only there
        // while a driver is bound, so on another language, or for a node left
        // without a driver, it can miss. WMI is asked for the hardware id itself,
        // which neither depends on.
        var existingNodes = OurNodes(context);
        if (existingNodes.Count > 0)
        {
            context.Log(
                $"A virtual display device node is already present ({existingNodes[0].Id}); " +
                "binding the driver to it instead of creating another.");

            if (existingNodes.Count > 1)
            {
                context.Warn(
                    $"{existingNodes.Count} virtual display device nodes carry {DisplayDriverFacts.HardwareId}. " +
                    "Two of them fight over the display; remove the extra ones in Device Manager.");
            }
        }
        else
        {
            if (!File.Exists(nefconc))
            {
                context.Warn("nefconc.exe is missing; the driver is staged but no display device was created.");
                return StepStatus.Warned;
            }

            var create = await ProcessRunner.RunAsync(
                nefconc,
                new[]
                {
                    "--create-device-node",
                    "--class-name", "Display",
                    "--class-guid", DisplayDriverFacts.ClassGuid,
                    "--hardware-id", DisplayDriverFacts.HardwareId,
                },
                driverDir,
                context.CancellationToken).ConfigureAwait(false);

            foreach (var line in create.AllLines)
            {
                context.Detail(line);
            }

            if (create.ExitCode != 0)
            {
                context.Warn($"nefconc returned {create.ExitCode} creating the device node.");
            }
        }

        context.Report(0.6d);

        // Second pass: bind the staged driver to the node that now exists.
        await StageAsync(context, inf, "Binding the driver to the new device node").ConfigureAwait(false);
        context.Report(0.8d);

        var scan = await ProcessRunner.RunAsync(
            "pnputil.exe", new[] { "/scan-devices" }, driverDir, context.CancellationToken)
            .ConfigureAwait(false);

        foreach (var line in scan.AllLines)
        {
            context.Detail(line);
        }

        RegisterVulkanLayer(context, driverDir);
        context.Report(0.95d);

        // Say what actually happened rather than assuming it worked. A node whose
        // driver did not bind reports Stopped here, and that is the failure the
        // double install exists to prevent, so it is worth confirming rather than
        // discovering during the first stream.
        var device = QueryDevice(context);
        if (device is { Ok: true })
        {
            context.Log($"Virtual display ready: {device.Name}");
            context.Report(1d);
            return StepStatus.Succeeded;
        }

        context.Warn(
            device is null
                ? "The virtual display device was not found after installing. A reboot may be needed."
                : $"The virtual display device was created but reports {device.Status}. A reboot may be needed.");

        context.Report(1d);
        return StepStatus.Warned;
    }

    private static void TrustCertificate(StepContext context, string cerPath)
    {
        if (!File.Exists(cerPath))
        {
            throw new FileNotFoundException("The driver certificate is missing.", cerPath);
        }

        using var certificate = new X509Certificate2(cerPath);

        foreach (var storeName in new[] { StoreName.Root, StoreName.TrustedPublisher })
        {
            using var store = new X509Store(storeName, StoreLocation.LocalMachine);
            store.Open(OpenFlags.ReadWrite);

            // Adding a certificate already present is a no-op in the store API,
            // but checking first keeps the log honest about what changed.
            bool present = store.Certificates
                .Find(X509FindType.FindByThumbprint, certificate.Thumbprint, validOnly: false)
                .Count > 0;

            if (!present)
            {
                store.Add(certificate);
                context.Detail($"Trusted the driver certificate in LocalMachine\\{storeName}.");
            }
            else
            {
                context.Detail($"The driver certificate was already trusted in LocalMachine\\{storeName}.");
            }
        }
    }

    private static async Task StageAsync(StepContext context, string inf, string label)
    {
        context.Detail(label);

        var result = await ProcessRunner.RunAsync(
            "pnputil.exe",
            new[] { "/add-driver", inf, "/install" },
            Path.GetDirectoryName(inf),
            context.CancellationToken).ConfigureAwait(false);

        foreach (var line in result.AllLines)
        {
            context.Detail(line);
        }

        // 259 is "no devices matched", which is the expected result of the first
        // pass. 3010 is "a reboot is required", which is a success. Neither is
        // worth a warning.
        if (result.ExitCode is not (0 or 259 or 3010))
        {
            context.Warn($"pnputil returned {result.ExitCode}.");
        }
    }

    private static void RegisterVulkanLayer(StepContext context, string driverDir)
    {
        string layerJson = Path.Combine(driverDir, "vulkan-layer", "VkLayer_sunshine_hdr.json");
        if (!File.Exists(layerJson))
        {
            return;
        }

        try
        {
            // Registered by path, so it points at the installed copy. The value
            // name is the full path and the data is 0, which is how Khronos
            // specifies an enabled implicit layer.
            using var key = Registry.LocalMachine.CreateSubKey(DisplayDriverFacts.VulkanLayerKey, writable: true);
            key.SetValue(layerJson, 0, RegistryValueKind.DWord);
            context.Detail("Registered the Vulkan HDR layer.");
        }
        catch (Exception ex)
        {
            context.Warn($"Could not register the Vulkan HDR layer: {ex.Message}");
        }
    }

    private sealed record DeviceState(bool Ok, string Name, string Status, string Id = "");

    /// <summary>
    /// Every root-enumerated display node that carries this driver's hardware id,
    /// wherever it sits in the ROOT\DISPLAY numbering. Empty when there is none
    /// or WMI cannot be read.
    /// </summary>
    private static List<DeviceState> OurNodes(StepContext context)
    {
        var found = new List<DeviceState>();
        try
        {
            // The doubled backslashes are WQL's escape for one.
            using var searcher = new ManagementObjectSearcher(
                "SELECT DeviceID, Name, Status, ConfigManagerErrorCode, HardwareID FROM Win32_PnPEntity " +
                "WHERE DeviceID LIKE 'ROOT\\\\DISPLAY\\\\%'");

            foreach (var item in searcher.Get().Cast<ManagementObject>())
            {
                using (item)
                {
                    if (item["HardwareID"] is not string[] ids
                        || !ids.Any(id => string.Equals(id, DisplayDriverFacts.HardwareId, StringComparison.OrdinalIgnoreCase)))
                    {
                        continue;
                    }

                    string status = item["Status"] as string ?? "unknown";
                    uint error = item["ConfigManagerErrorCode"] as uint? ?? 1;

                    // Two states installing the driver cannot revive, so a new node
                    // is still created beside them, as before this check existed:
                    // 21 (CM_PROB_WILL_BE_REMOVED) is removed from the live tree
                    // already and only listed until the next restart, and 22
                    // (CM_PROB_DISABLED) is switched off in Device Manager and stays
                    // off. Binding to either would leave no working display.
                    if (error is 21 or 22)
                    {
                        continue;
                    }

                    found.Add(new DeviceState(
                        string.Equals(status, "OK", StringComparison.OrdinalIgnoreCase) && error == 0,
                        item["Name"] as string ?? "(unnamed)",
                        status,
                        item["DeviceID"] as string ?? string.Empty));
                }
            }
        }
        catch (Exception ex)
        {
            context.Detail($"Could not list the virtual display device nodes: {ex.Message}");
        }

        return found;
    }

    /// <summary>
    /// Reads the PnP device's status. The old script used Get-PnpDevice, which is
    /// a PowerShell CIM wrapper; the same data comes off Win32_PnPEntity.
    /// </summary>
    private static DeviceState? QueryDevice(StepContext context)
    {
        // By hardware id first. The node is ROOT\DISPLAY\0000 only when it is the
        // first root display device on the machine; asking for that instance id
        // alone reports on some other device, or on none, when it is not.
        var ours = OurNodes(context);
        if (ours.Count > 0)
        {
            return ours.FirstOrDefault(node => node.Ok) ?? ours[0];
        }

        try
        {
            using var searcher = new ManagementObjectSearcher(
                "SELECT Name, Status, ConfigManagerErrorCode FROM Win32_PnPEntity " +
                $"WHERE DeviceID = '{DisplayDriverFacts.InstanceId.Replace(@"\", @"\\")}'");

            foreach (var item in searcher.Get().Cast<ManagementObject>())
            {
                using (item)
                {
                    string name = item["Name"] as string ?? "(unnamed)";
                    string status = item["Status"] as string ?? "unknown";
                    uint error = item["ConfigManagerErrorCode"] as uint? ?? 1;

                    return new DeviceState(
                        string.Equals(status, "OK", StringComparison.OrdinalIgnoreCase) && error == 0,
                        name,
                        status);
                }
            }
        }
        catch (Exception ex)
        {
            context.Detail($"Could not read the virtual display device state: {ex.Message}");
        }

        return null;
    }
}

/// <summary>
/// Removes the virtual display driver, its device node, the Vulkan layer entry,
/// and the certificate that had to be trusted to install it.
///
/// The certificate removal is the half upstream's uninstaller skips, which is how
/// a machine that once tried Sunshine ends up trusting a ten-year self-signed root
/// long after the software is gone. Taking it out is the whole reason this step
/// exists as more than a pnputil call.
/// </summary>
public sealed class RemoveDisplayDriverStep : InstallStep
{
    public override string Title => "Removing the virtual display driver";

    public override double Weight => 15d;

    public override async Task<StepStatus> RunAsync(StepContext context)
    {
        string driverDir = context.Paths.DisplayDriverDir;
        string nefconc = Path.Combine(driverDir, "nefconc.exe");

        // Device node first, then the package. Deleting a driver still bound to a
        // live device leaves the node behind as an unknown device.
        if (File.Exists(nefconc))
        {
            var remove = await ProcessRunner.RunAsync(
                nefconc,
                new[]
                {
                    "--remove-device-node",
                    "--hardware-id", DisplayDriverFacts.HardwareId,
                    "--class-guid", DisplayDriverFacts.ClassGuid,
                },
                driverDir,
                context.CancellationToken).ConfigureAwait(false);

            foreach (var line in remove.AllLines)
            {
                context.Detail(line);
            }
        }

        context.Report(0.3d);

        await RemovePackageAsync(context).ConfigureAwait(false);
        context.Report(0.7d);

        RemoveVulkanLayer(context);
        RemoveCertificate(context);

        context.Report(1d);
        return StepStatus.Succeeded;
    }

    /// <summary>
    /// pnputil renames published copies to oemNN.inf, so the installed name is not
    /// the one that shipped. The enumeration is paired: a "Published Name" line
    /// sets the candidate, and the "Original Name" line that follows decides
    /// whether that candidate is ours.
    /// </summary>
    private static async Task RemovePackageAsync(StepContext context)
    {
        var listed = await ProcessRunner.RunAsync(
            "pnputil.exe", new[] { "/enum-drivers" }, null, context.CancellationToken)
            .ConfigureAwait(false);

        string? published = null;

        foreach (var line in listed.StandardOutput.Split('\n'))
        {
            var match = Regex.Match(line, @"Published Name\s*:\s*(oem\d+\.inf)", RegexOptions.IgnoreCase);
            if (match.Success)
            {
                published = match.Groups[1].Value;
                continue;
            }

            if (published is null)
            {
                continue;
            }

            if (!Regex.IsMatch(line,
                    $@"Original Name\s*:\s*{Regex.Escape(DisplayDriverFacts.InfName)}",
                    RegexOptions.IgnoreCase))
            {
                continue;
            }

            context.Log($"Removing driver package {published}.");

            var deleted = await ProcessRunner.RunAsync(
                "pnputil.exe",
                new[] { "/delete-driver", published, "/uninstall", "/force" },
                null,
                context.CancellationToken).ConfigureAwait(false);

            foreach (var text in deleted.AllLines)
            {
                context.Detail(text);
            }

            published = null;
        }
    }

    private static void RemoveVulkanLayer(StepContext context)
    {
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(DisplayDriverFacts.VulkanLayerKey, writable: true);
            if (key is null)
            {
                return;
            }

            foreach (var name in key.GetValueNames()
                         .Where(n => n.EndsWith("VkLayer_sunshine_hdr.json", StringComparison.OrdinalIgnoreCase)))
            {
                key.DeleteValue(name, throwOnMissingValue: false);
                context.Detail("Removed the Vulkan HDR layer registration.");
            }
        }
        catch (Exception ex)
        {
            context.Warn($"Could not remove the Vulkan HDR layer registration: {ex.Message}");
        }
    }

    private static void RemoveCertificate(StepContext context)
    {
        foreach (var storeName in new[] { StoreName.Root, StoreName.TrustedPublisher })
        {
            try
            {
                using var store = new X509Store(storeName, StoreLocation.LocalMachine);
                store.Open(OpenFlags.ReadWrite);

                var ours = store.Certificates
                    .Cast<X509Certificate2>()
                    .Where(c => string.Equals(
                        c.Subject, DisplayDriverFacts.CertificateSubject, StringComparison.OrdinalIgnoreCase))
                    .ToArray();

                foreach (var certificate in ours)
                {
                    store.Remove(certificate);
                    context.Log($"Removed the driver certificate from LocalMachine\\{storeName}.");
                }
            }
            catch (Exception ex)
            {
                context.Warn($"Could not remove the driver certificate from {storeName}: {ex.Message}");
            }
        }
    }
}
