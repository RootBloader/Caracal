using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Caracal.Installer.Engine.Native;
using Caracal.Installer.Engine.Steps;
using Microsoft.Win32;

namespace Caracal.Installer.Engine;

public enum InstallMode
{
    Fresh,
    Update,
    Reinstall,
}

/// <summary>
/// The Sunshine-family host setup found before it changes the machine.
/// Caracal can preserve its own config because its layout and identity files
/// are known. Other forks deliberately require a clean replacement.
/// </summary>
public sealed class ExistingInstallInfo
{
    private static readonly string[] CaracalServiceNames = { "CaracalService", "Caracal" };

    private ExistingInstallInfo(bool hasCaracal, IReadOnlyList<string> otherHosts)
    {
        HasCaracal = hasCaracal;
        OtherHosts = otherHosts;
    }

    public bool HasCaracal { get; }

    public IReadOnlyList<string> OtherHosts { get; }

    public bool HasOtherHost => OtherHosts.Count > 0;

    public bool Any => HasCaracal || HasOtherHost;

    public string OtherHostDescription => string.Join(", ", OtherHosts);

    public static ExistingInstallInfo None { get; } = new(false, Array.Empty<string>());

    public static ExistingInstallInfo Detect(InstallPaths paths)
    {
        var services = ScrubFacts.ServiceNames.Where(ServiceControl.Exists).ToArray();
        var registrations = ReadRegisteredHostNames().ToArray();

        bool caracalFiles = File.Exists(paths.HostExe) || Directory.Exists(paths.ConfigDir);
        return Classify(services, registrations, caracalFiles);
    }

    internal static ExistingInstallInfo Classify(
        IEnumerable<string> serviceNames,
        IEnumerable<string> registeredHostNames,
        bool caracalFiles)
    {
        var services = serviceNames.ToArray();
        var registrations = registeredHostNames.ToArray();

        bool hasCaracal = caracalFiles
                          || services.Any(IsCaracalService)
                          || registrations.Any(IsCaracalName);

        var otherHosts = services
            .Where(name => !IsCaracalService(name))
            .Select(FriendlyServiceName)
            .Concat(registrations.Where(name => !IsCaracalName(name)))
            .Where(name => !string.IsNullOrWhiteSpace(name))
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .OrderBy(name => name, StringComparer.OrdinalIgnoreCase)
            .ToArray();

        return new ExistingInstallInfo(hasCaracal, otherHosts);
    }

    private static bool IsCaracalService(string name) =>
        CaracalServiceNames.Contains(name, StringComparer.OrdinalIgnoreCase);

    private static bool IsCaracalName(string name) =>
        name.Contains("Caracal", StringComparison.OrdinalIgnoreCase);

    private static string FriendlyServiceName(string name)
    {
        if (name.Contains("Sunshine", StringComparison.OrdinalIgnoreCase)
            || name.Equals("sunshinesvc", StringComparison.OrdinalIgnoreCase))
        {
            return "Sunshine";
        }

        if (name.Contains("Vibeshine", StringComparison.OrdinalIgnoreCase))
        {
            return "Vibeshine";
        }

        if (name.Contains("Apollo", StringComparison.OrdinalIgnoreCase))
        {
            return "Apollo";
        }

        return name;
    }

    private static IReadOnlyList<string> ReadRegisteredHostNames()
    {
        var names = new List<string>();
        var roots = new (RegistryKey Hive, string Path)[]
        {
            (Registry.LocalMachine, @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
            (Registry.LocalMachine, @"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall"),
            (Registry.CurrentUser, @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
        };

        foreach (var (hive, path) in roots)
        {
            try
            {
                using var root = hive.OpenSubKey(path);
                foreach (string child in root?.GetSubKeyNames() ?? Array.Empty<string>())
                {
                    try
                    {
                        using var entry = root!.OpenSubKey(child);
                        if (entry?.GetValue("DisplayName") is not string display)
                        {
                            continue;
                        }

                        if (display.Contains("Caracal", StringComparison.OrdinalIgnoreCase)
                            || display.Contains("Sunshine", StringComparison.OrdinalIgnoreCase)
                            || display.Contains("Vibeshine", StringComparison.OrdinalIgnoreCase)
                            || display.Contains("Apollo", StringComparison.OrdinalIgnoreCase))
                        {
                            names.Add(display);
                        }
                    }
                    catch
                    {
                        // One broken registration must not hide the others.
                    }
                }
            }
            catch
            {
                // An unreadable hive is treated as having no registration.
            }
        }

        return names;
    }
}
