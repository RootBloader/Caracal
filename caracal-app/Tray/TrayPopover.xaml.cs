using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Animation;
using Caracal.App.Config;
using Caracal.App.Interop;
using Drawing = System.Drawing;
using Forms = System.Windows.Forms;

namespace Caracal.App.Tray;

/// <summary>
/// Small popover shown at the tray icon. Content is fixed and non-scrolling by
/// design: four rows, nothing more.
///
/// It is placed from the pointer rather than from the primary screen's corner.
/// A NotifyIcon exposes no icon rectangle without reaching into the shell, but
/// the pointer is over the icon at the moment of the click, and the screen the
/// pointer is on is the screen whose taskbar holds the icon. That is what makes
/// the popover land in the right place when the taskbar is on the left, on the
/// top, or on a second monitor at a different scale.
/// </summary>
public partial class TrayPopover : Window
{
    private enum TrayEdge
    {
        Bottom,
        Top,
        Left,
        Right,
    }

    private readonly Action _open;
    private readonly Action _pair;
    private readonly Action _quit;
    private readonly Action _restart;
    private bool _hiding;

    public TrayPopover(Action open, Action pair, Action quit, Action restart)
    {
        _open = open;
        _pair = pair;
        _quit = quit;
        _restart = restart;
        InitializeComponent();
    }

    /// <summary>On screen and not already on its way out.</summary>
    public bool IsOpen => IsVisible && !_hiding;

    /// <summary>
    /// When the popover last started to close. The tray reads it: clicking the
    /// icon while the popover is up takes focus away first, so the popover has
    /// already begun hiding by the time the click arrives, and without this the
    /// click that should close it would reopen it instead.
    /// </summary>
    public DateTime DismissedAt { get; private set; } = DateTime.MinValue;

    /// <summary>
    /// Renders only what the app can honestly say. Running and can't-read-its-
    /// settings are two different things and always were; not running at all is
    /// the third, and it used to be drawn as the first, because this UI can
    /// outlive the host it was started by.
    /// </summary>
    public void RefreshStatus(SettingsSession.HostState state)
    {
        var (text, brushKey) = state switch
        {
            SettingsSession.HostState.Ready => ("Caracal is running", "GreenBrush"),
            SettingsSession.HostState.Failed => ("Caracal can't read its settings", "RedBrush"),
            SettingsSession.HostState.Detached => ("Caracal isn't running", "RedBrush"),

            // Unknown: the window has never been opened, so nothing has read
            // the settings yet. The bridge still answers the narrower question
            // the tray is being asked, which is whether there is a host at all.
            _ => HostBridge.Attached
                ? ("Caracal is running", "GreenBrush")
                : ("Caracal isn't running", "RedBrush"),
        };
        StatusText.Text = text;
        StatusDot.Fill = (Brush)Application.Current.Resources[brushKey];
    }

    /// <summary>
    /// Puts the popover against the taskbar edge of the screen the pointer is
    /// on, lined up with the pointer along that edge, and plays it in.
    /// </summary>
    /// <param name="cursor">Pointer position in physical pixels.</param>
    public void ShowNear(Drawing.Point cursor)
    {
        _hiding = false;

        // Clear whatever the last close left holding Opacity. A held animation
        // outranks a plain assignment, so without this a reopen during the
        // fade-out would keep the old value.
        Card.BeginAnimation(OpacityProperty, null);
        Card.Opacity = 0;

        // Shown before it is placed, on purpose. Showing creates the window
        // handle and runs the first layout pass, which is what makes
        // ActualHeight a real number to place from. The card is transparent
        // until PlayEnter, so the frame at the old position is not visible.
        Show();
        UpdateLayout();

        var screen = Forms.Screen.FromPoint(cursor);
        var edge = EdgeOf(screen);
        var work = screen.WorkingArea;

        double scale = MonitorScale(cursor);
        int w = (int)Math.Round(Width * scale);
        int h = (int)Math.Round(ActualHeight * scale);

        int x;
        int y;
        switch (edge)
        {
            case TrayEdge.Top:
                x = cursor.X - (w / 2);
                y = work.Top;
                break;
            case TrayEdge.Left:
                x = work.Left;
                y = cursor.Y - (h / 2);
                break;
            case TrayEdge.Right:
                x = work.Right - w;
                y = cursor.Y - (h / 2);
                break;
            default:
                x = cursor.X - (w / 2);
                y = work.Bottom - h;
                break;
        }

        x = Fit(x, work.Left, work.Right - w);
        y = Fit(y, work.Top, work.Bottom - h);

        var handle = new WindowInteropHelper(this).Handle;
        if (handle != IntPtr.Zero)
        {
            // Placed in physical pixels rather than through Left and Top, which
            // are device-independent units measured against the primary
            // monitor. On a second monitor at a different scale those two
            // things are not the same number.
            SetWindowPos(handle, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        Activate();

        // Keyboard focus has to land somewhere inside the window or nothing
        // routes PreviewKeyDown to it, and Escape does nothing. Activating a
        // window does not by itself focus anything in it. Measured: without
        // this, Escape left the popover on screen.
        Focus();

        PlayEnter(edge);
    }

    /// <summary>Plays it out, then hides. Safe to call twice.</summary>
    public void BeginHide()
    {
        if (_hiding || !IsVisible)
        {
            return;
        }
        _hiding = true;
        DismissedAt = DateTime.UtcNow;

        var fade = new DoubleAnimation
        {
            To = 0,
            Duration = TimeSpan.FromMilliseconds(100),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseIn },
        };
        fade.Completed += (_, _) =>
        {
            if (_hiding)
            {
                // Quit and Restart start this fade and then the tray may dispose the
                // popover before it ends. Hide throws on a window that has closed.
                if (IsVisible)
                {
                    Hide();
                }
                _hiding = false;
            }
        };
        Card.BeginAnimation(OpacityProperty, fade);
    }

    /// <summary>
    /// Gone this frame, no animation. For the rows that open something else:
    /// watching a menu fade out in front of the window it just opened is worse
    /// than watching it vanish.
    ///
    /// This deliberately clears the dismissal stamp rather than setting it. The
    /// stamp exists to swallow the click that closed the popover, and nothing
    /// clicked the tray here; leaving it set meant the next tray click after
    /// Open Caracal did nothing.
    /// </summary>
    public void HideNow()
    {
        _hiding = false;
        DismissedAt = DateTime.MinValue;
        Card.BeginAnimation(OpacityProperty, null);
        Card.Opacity = 0;
        Hide();
    }

    /// <summary>
    /// 150ms in, cubic ease-out, sliding 10px off the edge it is anchored to.
    /// Short enough that it never delays the click that asked for it.
    /// </summary>
    private void PlayEnter(TrayEdge edge)
    {
        double fromX = edge switch
        {
            TrayEdge.Left => -10,
            TrayEdge.Right => 10,
            _ => 0,
        };
        double fromY = edge switch
        {
            TrayEdge.Top => -10,
            TrayEdge.Bottom => 10,
            _ => 0,
        };

        Slide.BeginAnimation(TranslateTransform.XProperty, Move(fromX));
        Slide.BeginAnimation(TranslateTransform.YProperty, Move(fromY));
        Card.BeginAnimation(OpacityProperty, new DoubleAnimation
        {
            From = 0,
            To = 1,
            Duration = TimeSpan.FromMilliseconds(110),
        });
    }

    private static DoubleAnimation Move(double from)
    {
        return new DoubleAnimation
        {
            From = from,
            To = 0,
            Duration = TimeSpan.FromMilliseconds(150),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
        };
    }

    /// <summary>Which side of this screen the taskbar is on.</summary>
    private static TrayEdge EdgeOf(Forms.Screen screen)
    {
        var b = screen.Bounds;
        var w = screen.WorkingArea;
        if (w.Bottom < b.Bottom)
        {
            return TrayEdge.Bottom;
        }
        if (w.Top > b.Top)
        {
            return TrayEdge.Top;
        }
        if (w.Right < b.Right)
        {
            return TrayEdge.Right;
        }
        if (w.Left > b.Left)
        {
            return TrayEdge.Left;
        }
        return TrayEdge.Bottom;
    }

    private static int Fit(int value, int min, int max)
    {
        if (max < min)
        {
            return min;
        }
        return value < min ? min : value > max ? max : value;
    }

    private static double MonitorScale(Drawing.Point pt)
    {
        try
        {
            var monitor = MonitorFromPoint(new POINT { X = pt.X, Y = pt.Y }, MONITOR_DEFAULTTONEAREST);
            if (monitor != IntPtr.Zero && GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, out uint dpiX, out _) == 0 && dpiX > 0)
            {
                return dpiX / 96.0;
            }
        }
        catch (DllNotFoundException)
        {
            // Pre-8.1 has no shcore. Nothing this app runs on, but a missing
            // export is not a reason to lose the popover.
        }
        catch (EntryPointNotFoundException)
        {
        }
        return 1.0;
    }

    private void TrayPopover_Deactivated(object sender, EventArgs e)
    {
        BeginHide();
    }

    private void TrayPopover_PreviewKeyDown(object sender, KeyEventArgs e)
    {
        if (e.Key == Key.Escape)
        {
            e.Handled = true;
            BeginHide();
        }
    }

    private void PairRow_Click(object sender, RoutedEventArgs e)
    {
        _pair();
    }

    private void OpenRow_Click(object sender, RoutedEventArgs e)
    {
        _open();
    }

    // Every row closes the menu: Pair and Open hide it outright because they put
    // a window up, and these two used to leave it on screen showing a host status
    // that stopped being true the moment they were clicked.
    private void RestartRow_Click(object sender, RoutedEventArgs e)
    {
        BeginHide();
        _restart();
    }

    private void QuitRow_Click(object sender, RoutedEventArgs e)
    {
        BeginHide();
        _quit();
    }

    private const uint MONITOR_DEFAULTTONEAREST = 2;
    private const int MDT_EFFECTIVE_DPI = 0;
    private const uint SWP_NOACTIVATE = 0x0010;
    private const uint SWP_SHOWWINDOW = 0x0040;
    private static readonly IntPtr HWND_TOPMOST = new(-1);

    [StructLayout(LayoutKind.Sequential)]
    private struct POINT
    {
        public int X;
        public int Y;
    }

    [DllImport("user32.dll")]
    private static extern IntPtr MonitorFromPoint(POINT pt, uint flags);

    [DllImport("shcore.dll")]
    private static extern int GetDpiForMonitor(IntPtr monitor, int type, out uint dpiX, out uint dpiY);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetWindowPos(IntPtr hwnd, IntPtr insertAfter, int x, int y, int cx, int cy, uint flags);
}
