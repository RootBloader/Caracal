using System;
using System.IO;
using System.Runtime.InteropServices;

namespace Caracal.Installer.Engine.Native;

/// <summary>
/// Start Menu shortcuts, through IShellLink.
///
/// NSIS created these with CreateShortCut and its own uninstaller deleted them.
/// Both halves move here, including the deletes for the names earlier versions
/// used, which is what takes "Caracal Host.lnk" and the three LizardByte .url
/// files off an upgrader's Start Menu.
/// </summary>
public static class Shortcuts
{
    public static string ProgramsFolder =>
        Environment.GetFolderPath(Environment.SpecialFolder.CommonPrograms);

    public static void Create(
        string linkPath,
        string target,
        string? arguments = null,
        string? workingDirectory = null,
        string? iconPath = null,
        int iconIndex = 0,
        string? description = null)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(linkPath)!);

        var link = (IShellLinkW)new ShellLink();

        link.SetPath(target);

        if (!string.IsNullOrEmpty(arguments))
        {
            link.SetArguments(arguments);
        }

        link.SetWorkingDirectory(
            workingDirectory ?? Path.GetDirectoryName(target) ?? string.Empty);

        if (!string.IsNullOrEmpty(iconPath))
        {
            link.SetIconLocation(iconPath, iconIndex);
        }

        if (!string.IsNullOrEmpty(description))
        {
            link.SetDescription(description);
        }

        ((IPersistFile)link).Save(linkPath, fRemember: true);
        Marshal.FinalReleaseComObject(link);
    }

    public static bool Delete(string linkPath)
    {
        try
        {
            if (File.Exists(linkPath))
            {
                File.Delete(linkPath);
                return true;
            }
        }
        catch
        {
            // A shortcut we cannot delete is cosmetic. Reported by the caller if
            // it cares; never fatal.
        }

        return false;
    }

    [ComImport]
    [Guid("00021401-0000-0000-C000-000000000046")]
    private class ShellLink
    {
    }

    [ComImport]
    [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    [Guid("000214F9-0000-0000-C000-000000000046")]
    private interface IShellLinkW
    {
        void GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder file,
            int maxPath, IntPtr findData, int flags);

        void GetIDList(out IntPtr idList);

        void SetIDList(IntPtr idList);

        void GetDescription([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder name, int maxName);

        void SetDescription([MarshalAs(UnmanagedType.LPWStr)] string name);

        void GetWorkingDirectory([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder dir, int maxPath);

        void SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string dir);

        void GetArguments([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder args, int maxArgs);

        void SetArguments([MarshalAs(UnmanagedType.LPWStr)] string args);

        void GetHotkey(out short hotkey);

        void SetHotkey(short hotkey);

        void GetShowCmd(out int showCmd);

        void SetShowCmd(int showCmd);

        void GetIconLocation([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder iconPath,
            int iconPathLength, out int iconIndex);

        void SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string iconPath, int iconIndex);

        void SetRelativePath([MarshalAs(UnmanagedType.LPWStr)] string relative, int reserved);

        void Resolve(IntPtr hwnd, int flags);

        void SetPath([MarshalAs(UnmanagedType.LPWStr)] string file);
    }

    [ComImport]
    [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    [Guid("0000010b-0000-0000-C000-000000000046")]
    private interface IPersistFile
    {
        void GetClassID(out Guid classId);

        [PreserveSig]
        int IsDirty();

        void Load([MarshalAs(UnmanagedType.LPWStr)] string fileName, uint mode);

        void Save([MarshalAs(UnmanagedType.LPWStr)] string fileName,
            [MarshalAs(UnmanagedType.Bool)] bool fRemember);

        void SaveCompleted([MarshalAs(UnmanagedType.LPWStr)] string fileName);

        void GetCurFile([MarshalAs(UnmanagedType.LPWStr)] out string fileName);
    }
}
