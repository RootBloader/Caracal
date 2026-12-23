using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;

namespace Caracal.Installer.Engine.Native;

/// <summary>
/// Which programs have files in a directory open, asked of Windows' Restart
/// Manager.
///
/// A file that is open or loaded elsewhere cannot be overwritten or deleted,
/// and the removal and the copy both need to do one or the other to every file
/// in the install. Restart Manager counts loaded modules as well as open
/// handles, which is the case that matters: every Vulkan program loads
/// Caracal's HDR layer from the install directory.
/// </summary>
public static class FileLocks
{
    public sealed record Holder(int ProcessId, string Name, string? ImagePath, string? ServiceName)
    {
        /// <summary>
        /// Files under the directory this process has loaded as modules. Empty
        /// when the files are open as handles instead, or the process could not
        /// be read.
        /// </summary>
        public IReadOnlyList<string> LoadedFiles { get; init; } = Array.Empty<string>();
    }

    /// <summary>
    /// Every process holding a file under <paramref name="directory"/>. Empty
    /// when nothing is held.
    /// </summary>
    public static IReadOnlyList<Holder> Holders(string directory)
    {
        // Only the files that refuse a write are asked about. Restart Manager
        // compares each registered file against every process, and nearly all
        // of an install is closed.
        var held = Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories)
            .Where(IsHeld)
            .ToArray();
        if (held.Length == 0)
        {
            return Array.Empty<Holder>();
        }

        var key = new StringBuilder(CchRmSessionKey + 1);
        int error = RmStartSession(out uint session, 0, key);
        if (error != 0)
        {
            throw new Win32Exception(error, "Could not start a Restart Manager session.");
        }

        try
        {
            error = RmRegisterResources(session, (uint)held.Length, held, 0, null, 0, null);
            if (error != 0)
            {
                throw new Win32Exception(error, "Could not ask Restart Manager about the install files.");
            }

            RmProcessInfo[] infos = Array.Empty<RmProcessInfo>();
            uint count;
            while (true)
            {
                count = (uint)infos.Length;
                uint reasons = 0;
                error = RmGetList(session, out uint needed, ref count, infos, ref reasons);
                if (error == 0)
                {
                    break;
                }

                if (error != ErrorMoreData)
                {
                    throw new Win32Exception(error, "Could not list the programs holding install files.");
                }

                infos = new RmProcessInfo[needed];
            }

            var holders = new List<Holder>((int)count);
            for (int index = 0; index < count; index++)
            {
                var info = infos[index];
                int pid = info.Process.ProcessId;
                holders.Add(new Holder(
                    pid,
                    info.AppName,
                    ImagePath(pid),
                    string.IsNullOrEmpty(info.ServiceShortName) ? null : info.ServiceShortName)
                {
                    LoadedFiles = LoadedUnder(pid, directory),
                });
            }

            return holders;
        }
        finally
        {
            RmEndSession(session);
        }
    }

    /// <summary>
    /// True when <paramref name="path"/> is inside <paramref name="directory"/>.
    /// </summary>
    public static bool IsUnder(string path, string directory)
    {
        string root = Path.TrimEndingDirectorySeparator(Path.GetFullPath(directory))
            + Path.DirectorySeparatorChar;
        return Path.GetFullPath(path).StartsWith(root, StringComparison.OrdinalIgnoreCase);
    }

    /// <summary>
    /// Opens the file for writing without changing it. A sharing or lock
    /// violation means another process has it; anything else, a read-only
    /// attribute included, is left for the steps that follow to report.
    /// </summary>
    private static bool IsHeld(string path)
    {
        try
        {
            using var stream = new FileStream(
                path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
            return false;
        }
        catch (IOException ex) when ((ex.HResult & 0xFFFF) is ErrorSharingViolation
                                         or ErrorLockViolation or ErrorUserMappedFile)
        {
            return true;
        }
        catch (Exception)
        {
            return false;
        }
    }

    private static string? ImagePath(int pid)
    {
        IntPtr process = OpenProcess(ProcessQueryLimitedInformation, false, pid);
        if (process == IntPtr.Zero)
        {
            return null;
        }

        try
        {
            var buffer = new StringBuilder(1024);
            uint size = (uint)buffer.Capacity;
            return QueryFullProcessImageName(process, 0, buffer, ref size) ? buffer.ToString() : null;
        }
        finally
        {
            CloseHandle(process);
        }
    }

    private static IReadOnlyList<string> LoadedUnder(int pid, string directory)
    {
        try
        {
            using var process = Process.GetProcessById(pid);
            return process.Modules.Cast<ProcessModule>()
                .Select(module => module.FileName)
                .Where(file => !string.IsNullOrEmpty(file) && IsUnder(file, directory))
                .Distinct(StringComparer.OrdinalIgnoreCase)
                .ToArray();
        }
        catch (Exception)
        {
            return Array.Empty<string>();
        }
    }

    private const int CchRmSessionKey = 32;
    private const int CchRmMaxAppName = 255;
    private const int CchRmMaxSvcName = 63;
    private const int ErrorMoreData = 234;
    private const int ErrorSharingViolation = 32;
    private const int ErrorLockViolation = 33;
    private const int ErrorUserMappedFile = 1224;
    private const uint ProcessQueryLimitedInformation = 0x1000;

    [StructLayout(LayoutKind.Sequential)]
    private struct RmUniqueProcess
    {
        public int ProcessId;
        public System.Runtime.InteropServices.ComTypes.FILETIME ProcessStartTime;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct RmProcessInfo
    {
        public RmUniqueProcess Process;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = CchRmMaxAppName + 1)]
        public string AppName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = CchRmMaxSvcName + 1)]
        public string ServiceShortName;
        public int ApplicationType;
        public uint AppStatus;
        public uint TSSessionId;
        [MarshalAs(UnmanagedType.Bool)]
        public bool Restartable;
    }

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    private static extern int RmStartSession(out uint session, int flags, StringBuilder sessionKey);

    [DllImport("rstrtmgr.dll")]
    private static extern int RmEndSession(uint session);

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    private static extern int RmRegisterResources(
        uint session,
        uint fileCount,
        string[] files,
        uint applicationCount,
        RmUniqueProcess[]? applications,
        uint serviceCount,
        string[]? services);

    [DllImport("rstrtmgr.dll")]
    private static extern int RmGetList(
        uint session,
        out uint needed,
        ref uint count,
        [In, Out] RmProcessInfo[] processes,
        ref uint rebootReasons);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint access, bool inherit, int processId);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool QueryFullProcessImageName(
        IntPtr process, uint flags, StringBuilder name, ref uint size);

    [DllImport("kernel32.dll")]
    private static extern bool CloseHandle(IntPtr handle);
}
