using System;
using System.Security.Principal;

namespace Caracal.Installer.Engine.Native;

public static class Elevation
{
    /// <summary>
    /// True when this process is running with an elevated administrator token.
    ///
    /// The manifest asks for requireAdministrator, so a normal launch is already
    /// elevated by the time any of this runs and the check should never fail.
    /// It stays because the manifest is only honoured by ShellExecute paths: a
    /// setup exe started from an unelevated service, or from a build script that
    /// launched it through CreateProcess, arrives here without a manifest prompt.
    /// The old script handled that by relaunching itself with -Verb RunAs, which
    /// is not possible once a window is up, so it is checked and refused instead.
    /// </summary>
    public static bool IsElevated
    {
        get
        {
            try
            {
                using var identity = WindowsIdentity.GetCurrent();
                return new WindowsPrincipal(identity).IsInRole(WindowsBuiltInRole.Administrator);
            }
            catch
            {
                return false;
            }
        }
    }
}
