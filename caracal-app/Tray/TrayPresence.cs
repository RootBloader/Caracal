using System.Runtime.InteropServices;
using Drawing = System.Drawing;
using Forms = System.Windows.Forms;

namespace Caracal.App.Tray;

/// <summary>
/// The system tray icon and its popover: a Pair row, an Open row, a host status
/// readout, and Quit. WPF has no tray API, so this wraps a WinForms NotifyIcon
/// (the standard, dependency-free interop pattern) instead of pulling in a
/// package. NotifyIcon's native message-only window rides the same Win32
/// message loop the WPF Dispatcher already pumps on this thread, so no
/// System.Windows.Forms.Application.Run() is needed. It also re-registers the
/// icon when Explorer restarts, which the host's own C++ tray did not.
///
/// Both mouse buttons open the popover. Windows expects a menu on right click
/// and this app's idiom is a popover, so the popover is the menu; a user of
/// either platform gets what they reached for. Double click opens the window,
/// which is the other thing Windows users expect a tray icon to do.
/// </summary>
public sealed class TrayPresence : IDisposable
{
    /// <summary>
    /// How long after the popover starts closing a tray click is ignored.
    /// Clicking the icon while the popover is up moves focus off it on the
    /// mouse-down, so the popover is already closing by the time the click
    /// arrives; without this the click that should close it reopens it.
    /// </summary>
    private const int ReopenGuardMs = 250;

    private readonly Forms.NotifyIcon _icon;
    private readonly MainWindow _mainWindow;
    private readonly Action _quit;
    private readonly Action _pair;
    private readonly Action _restart;
    private TrayPopover? _popover;
    private bool _disposed;

    public TrayPresence(MainWindow mainWindow, Action quit, Action pair, Action restart)
    {
        _mainWindow = mainWindow;
        _quit = quit;
        _pair = pair;
        _restart = restart;
        var icon = LoadTrayIcon();
        Interop.HostBridge.Log(2, $"tray icon {icon.Width}x{icon.Height}, "
            + $"shell wants {Forms.SystemInformation.SmallIconSize.Width}px");

        _icon = new Forms.NotifyIcon
        {
            Icon = icon,
            Text = "Caracal",
            Visible = true,
        };
        _icon.MouseClick += OnTrayMouseClick;
        _icon.MouseDoubleClick += OnTrayMouseDoubleClick;
    }

    /// <summary>
    /// Puts the one thing worth knowing at a glance into the tooltip. A tooltip
    /// that only repeats the app name tells somebody who hovered it nothing
    /// they did not already know from the icon.
    /// </summary>
    public void SetStreamActive(bool active)
    {
        if (_disposed)
        {
            return;
        }
        _icon.Text = active ? "Caracal, streaming" : "Caracal";
    }

    /// <summary>
    /// Takes the small-icon frame out of the running exe, at whatever size the
    /// shell wants for the notification area at this DPI. The old code asked
    /// for the associated icon, which always hands back the 32px frame, so the
    /// tray was showing a downscaled large icon instead of the 16px art that is
    /// drawn in the file for exactly this spot.
    /// </summary>
    private static Drawing.Icon LoadTrayIcon()
    {
        var path = Environment.ProcessPath;
        if (path is null)
        {
            return Drawing.SystemIcons.Application;
        }

        var large = new IntPtr[1];
        var small = new IntPtr[1];
        try
        {
            if (ExtractIconExW(path, 0, large, small, 1) > 0 && small[0] != IntPtr.Zero)
            {
                return (Drawing.Icon)Drawing.Icon.FromHandle(small[0]).Clone();
            }
        }
        catch (Exception)
        {
            // Fall through to the framework path below.
        }
        finally
        {
            foreach (var handle in new[] { large[0], small[0] })
            {
                if (handle != IntPtr.Zero)
                {
                    DestroyIcon(handle);
                }
            }
        }

        return Drawing.Icon.ExtractAssociatedIcon(path) ?? Drawing.SystemIcons.Application;
    }

    private void OnTrayMouseClick(object? sender, Forms.MouseEventArgs e)
    {
        if (e.Button is not (Forms.MouseButtons.Left or Forms.MouseButtons.Right))
        {
            return;
        }

        // The second click of a double click never reaches here: NotifyIcon
        // suppresses MouseClick once it has raised MouseDoubleClick, so the
        // popover the first click opened is closed by the double-click handler
        // rather than reopened by a stray click.
        var now = DateTime.UtcNow;
        if (_popover is not null && (now - _popover.DismissedAt).TotalMilliseconds < ReopenGuardMs)
        {
            return;
        }

        if (_popover is { IsOpen: true })
        {
            _popover.BeginHide();
            return;
        }

        _popover ??= new TrayPopover(OpenWindow, PairFromTray, _quit, _restart);
        _popover.RefreshStatus(_mainWindow.HostStatus);
        _popover.ShowNear(Forms.Cursor.Position);
    }

    private void OnTrayMouseDoubleClick(object? sender, Forms.MouseEventArgs e)
    {
        if (e.Button != Forms.MouseButtons.Left)
        {
            return;
        }
        OpenWindow();
    }

    /// <summary>Straight to the PIN sheet, without opening the window first
    /// and making somebody hunt for the button.</summary>
    private void PairFromTray()
    {
        _popover?.HideNow();
        _pair();
    }

    private void OpenWindow()
    {
        _popover?.HideNow();
        _mainWindow.Show();
        _mainWindow.WindowState = System.Windows.WindowState.Normal;
        _mainWindow.Activate();
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        _icon.MouseClick -= OnTrayMouseClick;
        _icon.MouseDoubleClick -= OnTrayMouseDoubleClick;

        // Visible = false is what sends the shell NIM_DELETE. Without it the
        // icon stays in the notification area as a dead slot until something
        // makes the shell notice the window is gone, which is usually the
        // pointer passing over it.
        _icon.Visible = false;
        _icon.Dispose();
        _popover?.Close();
        _popover = null;
    }

    [DllImport("shell32.dll", CharSet = CharSet.Unicode, EntryPoint = "ExtractIconExW")]
    private static extern uint ExtractIconExW(string file, int index, IntPtr[] large, IntPtr[] small, uint count);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DestroyIcon(IntPtr icon);
}
