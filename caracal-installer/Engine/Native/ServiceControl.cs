using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;

namespace Caracal.Installer.Engine.Native;

public enum ServiceStartType
{
    Automatic = 2,
    AutomaticDelayed = -2,
    Manual = 3,
    Disabled = 4,
}

public enum ServiceState
{
    Absent = 0,
    Stopped = 1,
    StartPending = 2,
    StopPending = 3,
    Running = 4,
}

/// <summary>
/// Service registration through advapi32 rather than sc.exe and net.exe.
///
/// The old install shelled out to both, in a batch file, and parsed `sc qc`
/// output with findstr to recover the start type — which is why it needed to
/// write the start type to a text file at uninstall and read it back at install:
/// the two runs could not see each other, and screen-scraping sc was the only
/// reading it had. In one process the config is simply queried before it is
/// changed, and the file becomes a compatibility read for upgraders who still
/// have one.
///
/// The other reason for going native: `net stop` blocks with no way to report
/// how long it has been blocked. Polling the status directly is what lets the
/// step tell the user it is waiting on a service that is taking its time,
/// instead of the window appearing to hang.
/// </summary>
public static class ServiceControl
{
    private const uint SC_MANAGER_ALL_ACCESS = 0xF003F;
    private const uint SERVICE_ALL_ACCESS = 0xF01FF;
    private const uint SERVICE_QUERY_CONFIG = 0x0001;
    private const uint SERVICE_CHANGE_CONFIG = 0x0002;
    private const uint SERVICE_QUERY_STATUS = 0x0004;
    private const uint SERVICE_START = 0x0010;
    private const uint SERVICE_STOP = 0x0020;
    private const uint DELETE = 0x00010000;

    private const uint SERVICE_WIN32_OWN_PROCESS = 0x00000010;
    private const uint SERVICE_ERROR_NORMAL = 0x00000001;
    private const uint SERVICE_NO_CHANGE = 0xFFFFFFFF;

    private const uint SERVICE_CONTROL_STOP = 0x00000001;

    private const uint SERVICE_CONFIG_DESCRIPTION = 1;
    private const uint SERVICE_CONFIG_DELAYED_AUTO_START_INFO = 3;

    private const int ERROR_SERVICE_DOES_NOT_EXIST = 1060;
    private const int ERROR_SERVICE_NOT_ACTIVE = 1062;
    private const int ERROR_SERVICE_MARKED_FOR_DELETE = 1072;
    private const int ERROR_INSUFFICIENT_BUFFER = 122;

    public sealed record ServiceInfo(
        bool Exists,
        ServiceState State,
        ServiceStartType StartType,
        string BinaryPath);

    public static ServiceInfo Query(string name)
    {
        using var manager = OpenManager(SC_MANAGER_ALL_ACCESS);
        using var service = OpenServiceHandle(manager, name, SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS);

        if (service.IsInvalid)
        {
            return new ServiceInfo(false, ServiceState.Absent, ServiceStartType.Manual, string.Empty);
        }

        return new ServiceInfo(true, QueryState(service), QueryStartType(service, out string bin), bin);
    }

    public static bool Exists(string name) => Query(name).Exists;

    /// <summary>
    /// Creates the service, or reconfigures it if it is already there. Returns
    /// the start type it ended up with.
    /// </summary>
    public static void CreateOrUpdate(
        string name,
        string displayName,
        string description,
        string binaryPath,
        ServiceStartType startType)
    {
        using var manager = OpenManager(SC_MANAGER_ALL_ACCESS);

        uint win32StartType = startType == ServiceStartType.AutomaticDelayed
            ? (uint)ServiceStartType.Automatic
            : (uint)startType;

        using (var existing = OpenServiceHandle(manager, name, SERVICE_ALL_ACCESS))
        {
            if (!existing.IsInvalid)
            {
                if (!ChangeServiceConfig(
                        existing,
                        SERVICE_WIN32_OWN_PROCESS,
                        win32StartType,
                        SERVICE_ERROR_NORMAL,
                        binaryPath,
                        null, IntPtr.Zero, null, null, null,
                        displayName))
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error(),
                        $"Could not reconfigure the {name} service.");
                }

                ApplyDescription(existing, description);
                ApplyDelayedAutoStart(existing, startType == ServiceStartType.AutomaticDelayed);
                return;
            }
        }

        using var created = CreateService(
            manager,
            name,
            displayName,
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            win32StartType,
            SERVICE_ERROR_NORMAL,
            binaryPath,
            null, IntPtr.Zero, null, null, null);

        if (created.IsInvalid)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(),
                $"Could not register the {name} service.");
        }

        ApplyDescription(created, description);
        ApplyDelayedAutoStart(created, startType == ServiceStartType.AutomaticDelayed);
    }

    public static void SetStartType(string name, ServiceStartType startType)
    {
        using var manager = OpenManager(SC_MANAGER_ALL_ACCESS);
        using var service = OpenServiceHandle(manager, name, SERVICE_CHANGE_CONFIG | SERVICE_QUERY_CONFIG);
        if (service.IsInvalid)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(), $"No {name} service to configure.");
        }

        uint win32StartType = startType == ServiceStartType.AutomaticDelayed
            ? (uint)ServiceStartType.Automatic
            : (uint)startType;

        if (!ChangeServiceConfig(
                service, SERVICE_NO_CHANGE, win32StartType, SERVICE_NO_CHANGE,
                null, null, IntPtr.Zero, null, null, null, null))
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(),
                $"Could not set the start type of {name}.");
        }

        ApplyDelayedAutoStart(service, startType == ServiceStartType.AutomaticDelayed);
    }

    /// <summary>
    /// Stops the service and waits for it to actually be stopped, which is the
    /// behaviour `net stop` has and `sc stop` does not. Progress is reported as a
    /// fraction of the timeout so a slow stop looks like waiting rather than
    /// hanging.
    /// </summary>
    public static async Task<bool> StopAndWaitAsync(
        string name,
        TimeSpan timeout,
        Action<TimeSpan>? waiting,
        CancellationToken cancellationToken)
    {
        using var manager = OpenManager(SC_MANAGER_ALL_ACCESS);
        using var service = OpenServiceHandle(manager, name, SERVICE_STOP | SERVICE_QUERY_STATUS);
        if (service.IsInvalid)
        {
            return true;
        }

        var status = new SERVICE_STATUS();
        if (!ControlService(service, SERVICE_CONTROL_STOP, ref status))
        {
            int error = Marshal.GetLastWin32Error();
            if (error is ERROR_SERVICE_NOT_ACTIVE or ERROR_SERVICE_DOES_NOT_EXIST)
            {
                return true;
            }

            // Anything else is worth reporting, but a stop that could not be
            // requested is still worth waiting on: the service may be stopping
            // for a reason of its own.
        }

        return await WaitForStateAsync(service, ServiceState.Stopped, timeout, waiting, cancellationToken)
            .ConfigureAwait(false);
    }

    public static async Task<bool> StartAndWaitAsync(
        string name,
        TimeSpan timeout,
        Action<TimeSpan>? waiting,
        CancellationToken cancellationToken)
    {
        using var manager = OpenManager(SC_MANAGER_ALL_ACCESS);
        using var service = OpenServiceHandle(manager, name, SERVICE_START | SERVICE_QUERY_STATUS);
        if (service.IsInvalid)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(), $"No {name} service to start.");
        }

        if (QueryState(service) == ServiceState.Running)
        {
            return true;
        }

        if (!StartService(service, 0, null))
        {
            int error = Marshal.GetLastWin32Error();
            // 1056 is "already running", which is the outcome we wanted.
            if (error != 1056)
            {
                throw new Win32Exception(error, $"Could not start the {name} service.");
            }
        }

        return await WaitForStateAsync(service, ServiceState.Running, timeout, waiting, cancellationToken)
            .ConfigureAwait(false);
    }

    public static void Delete(string name)
    {
        using var manager = OpenManager(SC_MANAGER_ALL_ACCESS);
        using var service = OpenServiceHandle(manager, name, DELETE);
        if (service.IsInvalid)
        {
            return;
        }

        if (!DeleteService(service))
        {
            int error = Marshal.GetLastWin32Error();
            if (error is ERROR_SERVICE_DOES_NOT_EXIST or ERROR_SERVICE_MARKED_FOR_DELETE)
            {
                return;
            }

            throw new Win32Exception(error, $"Could not remove the {name} service.");
        }
    }

    private static async Task<bool> WaitForStateAsync(
        SafeServiceHandle service,
        ServiceState wanted,
        TimeSpan timeout,
        Action<TimeSpan>? waiting,
        CancellationToken cancellationToken)
    {
        var deadline = DateTime.UtcNow + timeout;
        var start = DateTime.UtcNow;

        while (DateTime.UtcNow < deadline)
        {
            cancellationToken.ThrowIfCancellationRequested();

            if (QueryState(service) == wanted)
            {
                return true;
            }

            waiting?.Invoke(DateTime.UtcNow - start);
            await Task.Delay(200, cancellationToken).ConfigureAwait(false);
        }

        return QueryState(service) == wanted;
    }

    private static ServiceState QueryState(SafeServiceHandle service)
    {
        var status = new SERVICE_STATUS();
        if (!QueryServiceStatus(service, ref status))
        {
            return ServiceState.Absent;
        }

        return status.dwCurrentState switch
        {
            1 => ServiceState.Stopped,
            2 => ServiceState.StartPending,
            3 => ServiceState.StopPending,
            4 => ServiceState.Running,
            _ => ServiceState.Stopped,
        };
    }

    private static ServiceStartType QueryStartType(SafeServiceHandle service, out string binaryPath)
    {
        binaryPath = string.Empty;

        QueryServiceConfig(service, IntPtr.Zero, 0, out uint needed);
        if (Marshal.GetLastWin32Error() != ERROR_INSUFFICIENT_BUFFER)
        {
            return ServiceStartType.Manual;
        }

        IntPtr buffer = Marshal.AllocHGlobal((int)needed);
        try
        {
            if (!QueryServiceConfig(service, buffer, needed, out _))
            {
                return ServiceStartType.Manual;
            }

            var config = Marshal.PtrToStructure<QUERY_SERVICE_CONFIG>(buffer);
            binaryPath = config.lpBinaryPathName ?? string.Empty;

            var startType = (ServiceStartType)config.dwStartType;

            // Delayed auto-start is not a start type in the Win32 sense: it is
            // auto-start plus a flag in a separate query. Collapsing the two into
            // one enum here is what lets an upgrade preserve "Automatic
            // (Delayed Start)", which the batch file handled by inventing the
            // string "2-delayed" in its text file.
            if (startType == ServiceStartType.Automatic && QueryDelayedAutoStart(service))
            {
                return ServiceStartType.AutomaticDelayed;
            }

            return startType;
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    private static bool QueryDelayedAutoStart(SafeServiceHandle service)
    {
        QueryServiceConfig2(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, IntPtr.Zero, 0, out uint needed);
        if (needed == 0)
        {
            return false;
        }

        IntPtr buffer = Marshal.AllocHGlobal((int)needed);
        try
        {
            if (!QueryServiceConfig2(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, buffer, needed, out _))
            {
                return false;
            }

            return Marshal.ReadInt32(buffer) != 0;
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    private static void ApplyDescription(SafeServiceHandle service, string description)
    {
        var info = new SERVICE_DESCRIPTION { lpDescription = description };
        IntPtr buffer = Marshal.AllocHGlobal(Marshal.SizeOf<SERVICE_DESCRIPTION>());
        try
        {
            Marshal.StructureToPtr(info, buffer, false);
            ChangeServiceConfig2(service, SERVICE_CONFIG_DESCRIPTION, buffer);
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    private static void ApplyDelayedAutoStart(SafeServiceHandle service, bool delayed)
    {
        var info = new SERVICE_DELAYED_AUTO_START_INFO { fDelayedAutostart = delayed };
        IntPtr buffer = Marshal.AllocHGlobal(Marshal.SizeOf<SERVICE_DELAYED_AUTO_START_INFO>());
        try
        {
            Marshal.StructureToPtr(info, buffer, false);
            ChangeServiceConfig2(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, buffer);
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    private static SafeServiceHandle OpenManager(uint access)
    {
        var handle = OpenSCManager(null, null, access);
        if (handle.IsInvalid)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(),
                "Could not open the service control manager. The installer needs to run as administrator.");
        }

        return handle;
    }

    private static SafeServiceHandle OpenServiceHandle(SafeServiceHandle manager, string name, uint access) =>
        OpenService(manager, name, access);

    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeServiceHandle OpenSCManager(string? machine, string? database, uint access);

    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeServiceHandle OpenService(SafeServiceHandle manager, string name, uint access);

    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeServiceHandle CreateService(
        SafeServiceHandle manager,
        string name,
        string displayName,
        uint desiredAccess,
        uint serviceType,
        uint startType,
        uint errorControl,
        string binaryPath,
        string? loadOrderGroup,
        IntPtr tagId,
        string? dependencies,
        string? account,
        string? password);

    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool ChangeServiceConfig(
        SafeServiceHandle service,
        uint serviceType,
        uint startType,
        uint errorControl,
        string? binaryPath,
        string? loadOrderGroup,
        IntPtr tagId,
        string? dependencies,
        string? account,
        string? password,
        string? displayName);

    [DllImport("advapi32.dll", EntryPoint = "ChangeServiceConfig2W", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool ChangeServiceConfig2(SafeServiceHandle service, uint infoLevel, IntPtr info);

    [DllImport("advapi32.dll", EntryPoint = "QueryServiceConfigW", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool QueryServiceConfig(
        SafeServiceHandle service, IntPtr config, uint bufferSize, out uint bytesNeeded);

    [DllImport("advapi32.dll", EntryPoint = "QueryServiceConfig2W", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool QueryServiceConfig2(
        SafeServiceHandle service, uint infoLevel, IntPtr buffer, uint bufferSize, out uint bytesNeeded);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool QueryServiceStatus(SafeServiceHandle service, ref SERVICE_STATUS status);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool ControlService(SafeServiceHandle service, uint control, ref SERVICE_STATUS status);

    [DllImport("advapi32.dll", EntryPoint = "StartServiceW", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool StartService(SafeServiceHandle service, uint argc, string[]? argv);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DeleteService(SafeServiceHandle service);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    internal static extern bool CloseServiceHandle(IntPtr handle);

    [StructLayout(LayoutKind.Sequential)]
    private struct SERVICE_STATUS
    {
        public uint dwServiceType;
        public uint dwCurrentState;
        public uint dwControlsAccepted;
        public uint dwWin32ExitCode;
        public uint dwServiceSpecificExitCode;
        public uint dwCheckPoint;
        public uint dwWaitHint;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct QUERY_SERVICE_CONFIG
    {
        public uint dwServiceType;
        public uint dwStartType;
        public uint dwErrorControl;
        [MarshalAs(UnmanagedType.LPWStr)] public string lpBinaryPathName;
        [MarshalAs(UnmanagedType.LPWStr)] public string lpLoadOrderGroup;
        public uint dwTagId;
        [MarshalAs(UnmanagedType.LPWStr)] public string lpDependencies;
        [MarshalAs(UnmanagedType.LPWStr)] public string lpServiceStartName;
        [MarshalAs(UnmanagedType.LPWStr)] public string lpDisplayName;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct SERVICE_DESCRIPTION
    {
        [MarshalAs(UnmanagedType.LPWStr)] public string lpDescription;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct SERVICE_DELAYED_AUTO_START_INFO
    {
        [MarshalAs(UnmanagedType.Bool)] public bool fDelayedAutostart;
    }
}

internal sealed class SafeServiceHandle : SafeHandle
{
    public SafeServiceHandle() : base(IntPtr.Zero, ownsHandle: true)
    {
    }

    public override bool IsInvalid => handle == IntPtr.Zero;

    protected override bool ReleaseHandle() => ServiceControl.CloseServiceHandle(handle);
}
