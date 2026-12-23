using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text.Json.Nodes;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Navigation;
using System.Windows.Threading;
using Caracal.App.Config;
using Caracal.App.Interop;

namespace Caracal.App;

public partial class MainWindow : Window
{
    /// <summary>
    /// What this window can honestly claim about the host behind it. It used to
    /// claim nothing: the page could sit there with a rendered form, an enabled
    /// Apply button and a green dot while there was no host left to save to.
    /// </summary>
    private enum BridgeLink
    {
        /// <summary>Up, but the host has not answered yet. Not a fault.</summary>
        Connecting,

        /// <summary>The host answered. Everything on the page means something.</summary>
        Live,

        /// <summary>There is no host. Nothing on the page can do anything.</summary>
        Lost,
    }

    private BridgeLink _link = BridgeLink.Connecting;

    private SettingsSession? _session;
    private readonly ExtensionsSession _extensions = new();
    private readonly PairingSession _pairing = new();
    private PairingSheet? _sheet;
    private DispatcherTimer? _pairingTimer;
    private bool _advancedOpen;
    /// <summary>Whether the paired-device list is open. Kept here because the
    /// panel is rebuilt on every render.</summary>
    private bool _devicesExpanded;
    private readonly HashSet<string> _expandedEncoderSections = [];
    private bool _busy;
    private bool _initialized;
    private bool _pollingPairing;
    private bool _closeToTray = true;
    private bool _streamActive;
    private string? _hostMessage;

    public MainWindow()
    {
        InitializeComponent();

        var runningVersion = GetRunningVersion();
        if (runningVersion is not null)
        {
            if (Version.TryParse(runningVersion, out var version) && version.Build >= 0)
            {
                SourceLink.NavigateUri = new Uri($"{SourceLink.NavigateUri}/tag/caracal-v{version.ToString(3)}");
            }
            TitleVersion.Text = runningVersion;
            Title = $"Caracal {runningVersion}";
        }
        else
        {
            TitleVersion.Visibility = Visibility.Collapsed;
        }

        // Loaded is raised again whenever the window's visual tree is re-attached,
        // which Windows does on a theme or high-contrast change. A second
        // InitAsync would swap in a fresh session and drop every staged edit.
        Loaded += async (_, _) =>
        {
            if (_initialized)
            {
                return;
            }
            _initialized = true;
            await InitAsync();
        };

        // Every appearance and disappearance, whoever caused it, in the host's
        // own log. Without it, a window that goes away while the host stays up
        // and answering is indistinguishable from one that died.
        IsVisibleChanged += (_, e) =>
            HostBridge.Log(2, e.NewValue is true ? "settings window shown" : "settings window hidden");
    }

    private static string? GetRunningVersion()
    {
        try
        {
            var processPath = Environment.ProcessPath;
            if (string.IsNullOrWhiteSpace(processPath))
            {
                return null;
            }

            var versionInfo = FileVersionInfo.GetVersionInfo(processPath);
            var version = versionInfo.ProductVersion ?? versionInfo.FileVersion;
            return string.IsNullOrWhiteSpace(version) ? null : version.Trim();
        }
        catch
        {
            // A missing version resource shouldn't prevent the settings UI from opening.
            return null;
        }
    }

    /// <summary>What the tray popover shows: the same session state the main
    /// window's own status dot uses, nothing more precise.</summary>
    public SettingsSession.HostState HostStatus => _link switch
    {
        // A window that has never opened has no session, and the tray can be
        // clicked long before it does. Detached is still answerable then,
        // because the bridge knows whether there is a host without asking it
        // anything.
        BridgeLink.Lost => SettingsSession.HostState.Detached,
        _ => _session?.State ?? SettingsSession.HostState.Unknown,
    };

    /// <summary>Lets a real Close() through instead of hiding to the tray.
    /// Called once, by the tray popover's Quit, right before Shutdown().</summary>
    public void AllowRealClose()
    {
        _closeToTray = false;
    }

    protected override void OnClosing(CancelEventArgs e)
    {
        if (_closeToTray)
        {
            HostBridge.Log(2, "settings window closed to the tray; the host keeps running");
            e.Cancel = true;
            Hide();
            return;
        }
        HostBridge.Log(2, "settings window closing for good");
        base.OnClosing(e);
    }

    private async Task InitAsync()
    {
        // Independent of the settings session below, so extensions still render
        // when the config document cannot be built.
        _ = RefreshExtensionsAsync();

        // Whatever is left of the certificate the app used to pair with this
        // host. A no-op on a fresh install, and it does not gate anything. It is
        // file and key-store work, so it stays off the dispatcher.
        _ = Task.Run(LegacyIdentity.Remove);

        // Pairing state before the settings, so the home screen can say a device
        // is waiting without first parsing a config document.
        _ = RefreshPairingAsync();

        // The constructor loads ui-state.json, which first asks the host where
        // that lives (a pipe round trip), so it is built off the dispatcher too.
        _session = await Task.Run(() => new SettingsSession());
        await RefreshAsync();
    }

    private async Task RefreshPairingAsync()
    {
        await _pairing.RefreshAsync();
        await _pairing.RefreshDevicesAsync();
        RenderPairing();
        RenderDevices();
    }

    private async Task RefreshAsync()
    {
        if (_session is null || _busy)
        {
            return;
        }
        _busy = true;
        StatusHeadline.Text = "Caracal";
        StatusSub.Text = "Reading the settings...";
        try
        {
            await _session.RefreshAsync();
        }
        finally
        {
            _busy = false;
        }

        // Connecting ends here whichever way the read went: the host either
        // answered or proved it is not there. Nothing after this point is
        // allowed to still be in the state that means "not asked yet".
        _link = _session.State == SettingsSession.HostState.Detached || !HostBridge.Attached
            ? BridgeLink.Lost
            : BridgeLink.Live;

        // The host is the authority on this, and it just answered. An event
        // that never fired, or fired while nothing was listening, cannot leave
        // the page claiming the machine is idle mid-stream.
        _streamActive = _session.StreamActive;

        // In the host's own log, so a support log says whether the settings
        // page ever got its data. Without it the only evidence is a screenshot.
        if (_session.State == SettingsSession.HostState.Ready && _session.Snapshot is { } snapshot)
        {
            HostBridge.Log(2, $"read {snapshot.Keys.Count} settings from {_session.ConfigPath}");
        }
        else if (_session.State == SettingsSession.HostState.Detached)
        {
            // A warning, not an error, and it says which of the two it is. The
            // log line will very likely go nowhere, since the thing that writes
            // it is the thing that is missing.
            HostBridge.Log(3, "the settings could not be read: no host is attached");
        }
        else
        {
            HostBridge.Log(4, "could not read the settings: " + (_session.LastError ?? "no reason given"));
        }

        RenderAll();
    }

    // ---- Host events ---------------------------------------------------------

    /// <summary>A stream started or stopped. Raised by the host at the two
    /// points sessions actually transition, so this never has to poll.</summary>
    public void OnStreamStateChanged(bool active)
    {
        if (_streamActive == active)
        {
            return;
        }
        _streamActive = active;
        RenderAll();
    }

    /// <summary>
    /// The stream state the host reports at startup. Set before the window has
    /// ever been shown, so it renders nothing; the point is that the first
    /// render already knows, instead of waiting for a transition that happened
    /// before this window existed.
    /// </summary>
    public void SeedStreamState(bool active)
    {
        _streamActive = active;
    }

    /// <summary>
    /// The config file changed. The host raises this the moment a write lands,
    /// its own or a paired client's, which replaces watching the file and
    /// guessing 750 ms later. The echo of this window's own write is ignored;
    /// Apply already reloaded.
    /// </summary>
    public async void OnConfigChanged(string? configVersion)
    {
        try
        {
            if (_session is null || _busy || !_session.IsForeignWrite(configVersion))
            {
                return;
            }
            // Someone else wrote. Reloading throws away nothing: staged edits
            // live in the session, and a row the other writer moved under an
            // edit shows up as a conflict at Apply.
            await RefreshAsync();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not reload after a config change", e);
        }
    }

    /// <summary>Something the host wants the user to read. Kept out of the
    /// settings form on purpose: it is about the host, not a setting.</summary>
    public void OnHostMessage(string level, string text)
    {
        _hostMessage = string.IsNullOrWhiteSpace(text) ? null : text;
        RenderAll();
    }

    /// <summary>
    /// A pairing attempt moved on. The host raises these from the pairing
    /// handshake itself, so the sheet follows the device without polling for
    /// the answer.
    /// </summary>
    public async void OnPairingEvent(string name, JsonObject payload)
    {
        try
        {
            if (!_pairing.OnHostEvent(name, payload))
            {
                return;
            }
            _sheet?.Update();
            RenderPairing();

            if (name == "pairing_done")
            {
                await _pairing.RefreshDevicesAsync();
                RenderDevices();
                return;
            }

            // A request timing out or failing does not mean every request has.
            // Two devices can be mid-pair at once, so settle against the host
            // rather than leaving the sheet showing one attempt's obituary while
            // another is still waiting.
            await _pairing.RefreshAsync();
            _sheet?.Update();
            RenderPairing();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not handle a pairing event", e);
        }
    }

    // ---- Pairing -------------------------------------------------------------

    /// <summary>
    /// Opens the Pair a Device sheet. Reachable from the home screen button and
    /// from the tray popover, which is why it shows the window first: the tray
    /// can ask for this with nothing on screen.
    /// </summary>
    public async void ShowPairingSheet()
    {
        try
        {
            Show();
            WindowState = WindowState.Normal;
            Activate();

            // The tray's Pair row reaches here with nothing on screen, so it
            // gets past a disabled button on the home screen. A sheet that can
            // neither read the waiting device nor hand a PIN to it is four
            // controls that do nothing, so the window says why instead.
            if (_link != BridgeLink.Live)
            {
                RenderLink();
                return;
            }

            if (_sheet is not null)
            {
                _sheet.FocusPin();
                return;
            }

            // A finished attempt from last time is not this one.
            if (_pairing.State is PairingState.Paired or PairingState.WrongPin or PairingState.TimedOut)
            {
                _pairing.Reset();
            }

            var sheet = new PairingSheet(_pairing, SubmitPinAsync, ClosePairingSheet);
            _sheet = sheet;
            SheetOverlay.Children.Clear();
            SheetOverlay.Children.Add(sheet.Root);
            SheetOverlay.Visibility = Visibility.Visible;
            sheet.PlayEnter();
            sheet.FocusPin();

            // Polling on top of the events, for the two things no event can
            // report: the countdown ticking down, and the rate limit clearing.
            // It also sweeps abandoned pairing sessions host-side.
            _pairingTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
            _pairingTimer.Tick += async (_, _) => await PollPairingAsync();
            _pairingTimer.Start();

            await _pairing.RefreshAsync();
            sheet.Update();
            RenderPairing();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not open the pairing sheet", e);
        }
    }

    private async Task PollPairingAsync()
    {
        // One read at a time. A host that is slow to answer holds each call for
        // up to 15 seconds, and the timer ticks every second: without this the
        // ticks stack up behind it, each parking a thread-pool thread.
        if (_pollingPairing)
        {
            return;
        }
        _pollingPairing = true;
        try
        {
            await _pairing.RefreshAsync();
            _sheet?.Update();
            RenderPairing();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not re-read pairing state", e);
        }
        finally
        {
            _pollingPairing = false;
        }
    }

    private async Task SubmitPinAsync(string pin, string name)
    {
        await _pairing.SubmitAsync(pin, name);
        _sheet?.Update();
        RenderPairing();
    }

    private void ClosePairingSheet()
    {
        _pairingTimer?.Stop();
        _pairingTimer = null;

        var sheet = _sheet;
        _sheet = null;
        if (sheet is null)
        {
            SheetOverlay.Visibility = Visibility.Collapsed;
            SheetOverlay.Children.Clear();
            return;
        }

        sheet.PlayExit(() =>
        {
            // Another sheet may have been opened while this one slid away.
            if (_sheet is null)
            {
                SheetOverlay.Visibility = Visibility.Collapsed;
                SheetOverlay.Children.Clear();
            }
        });
    }

    private void RenderPairing()
    {
        // RenderLink owns the button and the hint while there is no host, and
        // this runs from a one-second poll timer that would otherwise put the
        // live copy straight back.
        if (_link != BridgeLink.Live)
        {
            return;
        }

        bool waiting = _pairing.State is PairingState.Waiting or PairingState.Submitted;
        // "Pair a Device" is the row's label now, so the button carries the verb
        // only rather than repeating the row it sits in.
        PairButton.Content = waiting ? "Enter PIN" : "Pair";

        PairHint.Text = _pairing.State switch
        {
            PairingState.Waiting => _pairing.Peer.Length > 0
                ? $"{_pairing.Peer} is waiting for its PIN."
                : "A device is waiting for its PIN.",
            PairingState.Submitted => "A device is checking the PIN you typed.",
            PairingState.RateLimited => "Too many wrong PINs. Pairing is off for now.",

            // The device count is unknown here, not zero. Saying "0 devices are
            // paired with this PC" because the list could not be read is a
            // different claim from the one the app can actually make.
            PairingState.Failed => _pairing.LastError ?? "The host couldn't be asked about pairing.",

            _ => _pairing.Devices.Count == 1
                ? "1 device is paired with this PC."
                : $"{_pairing.Devices.Count} devices are paired with this PC.",
        };
    }

    private void RenderDevices()
    {
        if (_link != BridgeLink.Live)
        {
            DevicesHost.Content = null;
            DevicesHost.Visibility = Visibility.Collapsed;
            DevicesDivider.Visibility = Visibility.Collapsed;
            return;
        }
        // Not gated on Advanced any more. Who is paired with this PC is the
        // question the window opens on, and it sat behind a toggle whose whole
        // subject is the config schema, next to encoder presets.
        var panel = new DevicesPanel(_pairing, _devicesExpanded, ToggleDevices,
            BeginRemoveDevice, BeginRenameDevice, BeginSetDeviceEnabled);
        DevicesHost.Content = panel.Build();
        DevicesHost.Visibility = Visibility.Visible;
        DevicesDivider.Visibility = Visibility.Visible;
    }

    // WPF's native wheel handler follows the Windows "lines per notch" setting.
    // Against a pixel-scrolled form that is about 48 DIPs at the common default,
    // more than a complete compact row. Keep high-resolution wheel deltas, but
    // make one physical notch travel half of a 40-DIP row.
    private const double MainWheelNotchDip = 20;

    private void MainScroll_PreviewMouseWheel(object sender, MouseWheelEventArgs e)
    {
        if (sender is not ScrollViewer viewer || e.Delta == 0)
        {
            return;
        }

        // A multiline editor or another nested scroller gets first use of the
        // wheel while it still has content in that direction.
        if (e.OriginalSource is DependencyObject origin)
        {
            var nested = FindNestedScrollViewer(origin, viewer);
            if (nested is not null && CanScroll(nested, e.Delta))
            {
                return;
            }
        }

        double target = Math.Clamp(
            viewer.VerticalOffset - e.Delta / 120d * MainWheelNotchDip,
            0,
            viewer.ScrollableHeight);
        if (Math.Abs(target - viewer.VerticalOffset) < 0.01)
        {
            return;
        }

        viewer.ScrollToVerticalOffset(target);
        e.Handled = true;
    }

    private static bool CanScroll(ScrollViewer viewer, int delta)
    {
        return delta > 0 ? viewer.VerticalOffset > 0 : viewer.VerticalOffset < viewer.ScrollableHeight;
    }

    private static ScrollViewer? FindNestedScrollViewer(DependencyObject current, ScrollViewer boundary)
    {
        while (current != boundary)
        {
            if (current is ScrollViewer nested)
            {
                return nested;
            }

            current = (current switch
            {
                Visual => VisualTreeHelper.GetParent(current),
                ContentElement content => ContentOperations.GetParent(content)
                    ?? (content as FrameworkContentElement)?.Parent,
                _ => LogicalTreeHelper.GetParent(current),
            })!;

            if (current is null)
            {
                break;
            }
        }

        return null;
    }

    private void ToggleDevices()
    {
        _devicesExpanded = !_devicesExpanded;
        RenderDevices();
    }

    private async void BeginRemoveDevice(PairedDevice device)
    {
        try
        {
            bool confirmed = await ShowConfirmAsync(
                $"Remove {device.Name}?",
                "It stops connecting straight away. To use it with this PC again, pair it again.",
                null);
            if (!confirmed)
            {
                RenderDevices();
                return;
            }
            await _pairing.RemoveDeviceAsync(device.Uuid);
            RenderDevices();
            RenderPairing();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not remove a paired device", e);
        }
    }

    private async void BeginRenameDevice(PairedDevice device, string name)
    {
        try
        {
            await _pairing.RenameDeviceAsync(device.Uuid, name);
            RenderDevices();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not rename a paired device", e);
        }
    }

    private async void BeginSetDeviceEnabled(PairedDevice device, bool enabled)
    {
        try
        {
            await _pairing.SetDeviceEnabledAsync(device.Uuid, enabled);
            RenderDevices();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not change a paired device", e);
        }
    }

    // ---- Rendering -----------------------------------------------------------

    private void RenderAll()
    {
        // A write that found no host leaves the session Detached with nothing
        // having re-read it since, so the link is settled here as well as after
        // a refresh. Only while the bridge agrees: a reconnect already in
        // progress should still draw as connecting, not as gone.
        if (_session?.State == SettingsSession.HostState.Detached && !HostBridge.Attached)
        {
            _link = BridgeLink.Lost;
        }

        // Before the first answer, and after the host stops answering, the page
        // has nothing to render from and says so instead of drawing controls
        // that cannot do anything.
        if (_link != BridgeLink.Live || _session is null)
        {
            RenderLink();
            return;
        }

        bool ready = _session.State == SettingsSession.HostState.Ready && _session.Snapshot is not null;
        SetDot(ready ? "GreenBrush" : "RedBrush",
            ready ? Color.FromArgb(0x2E, 0x34, 0xC7, 0x59) : Color.FromArgb(0x2E, 0xFF, 0x3B, 0x30));
        RetryButton.Visibility = ready ? Visibility.Collapsed : Visibility.Visible;
        PairButton.IsEnabled = true;

        if (ready)
        {
            StatusHeadline.Text = "Caracal is running";
            var name = _session.FindKey("sunshine_name") is { } nameKey
                ? _session.DisplayRaw(nameKey)
                : null;
            if (string.IsNullOrEmpty(name))
            {
                name = Environment.MachineName.ToLowerInvariant();
            }
            StatusSub.Text = _streamActive
                ? $"{name} · streaming now"
                : $"{name} · ready for your Mac to connect";
            if (_hostMessage is not null)
            {
                StatusSub.Text = _hostMessage;
            }
        }
        else
        {
            // There is no network between this window and the host any more, so
            // there is no "isn't answering" case left. What can still go wrong
            // is the settings file, and the host says what it found.
            StatusHeadline.Text = "Caracal can't read its settings";
            var path = _session.ConfigPath.Length > 0 ? _session.ConfigPath : "the settings file";
            StatusSub.Text = $"{_session.LastError ?? "The host gave no reason."} Check {path}, then choose Retry.";
        }

        RenderForm();
        RenderBars();
        RenderPairing();
        RenderDevices();
    }

    /// <summary>
    /// The page while there is no host to draw from: connecting on the way in,
    /// disconnected once the bridge drops.
    ///
    /// Everything that would take an action is taken away rather than greyed
    /// where taking it away is what the page already does for an unreadable
    /// host: the form and the Advanced Host Setup control disappear the same
    /// way they do when the config document cannot be parsed. Pair stays put
    /// and goes disabled, because it is the one control the calm home screen is
    /// built around and removing it would rearrange the window.
    /// </summary>
    private void RenderLink()
    {
        bool lost = _link == BridgeLink.Lost;

        // Grey rather than red while connecting. A red dot for a host nobody
        // has asked yet reports a fault that has not happened.
        SetDot(lost ? "RedBrush" : "Label3Brush",
            lost ? Color.FromArgb(0x2E, 0xFF, 0x3B, 0x30) : Color.FromArgb(0x2E, 0x8A, 0x8A, 0x8E));

        StatusHeadline.Text = lost ? "Caracal isn't running" : "Caracal";
        StatusSub.Text = lost
            ? "This window reads its settings from the host, and the host stopped answering. Nothing here can be read or changed until it's back."
            : "Connecting to the host...";

        // Retry is worth offering only when there is something to retry. While
        // connecting, the first read is already on its way.
        RetryButton.Visibility = lost ? Visibility.Visible : Visibility.Collapsed;

        PairButton.IsEnabled = false;
        PairHint.Text = lost
            ? "Pairing needs the host. It's off until Caracal is running again."
            : "";

        FormHost.Content = null;
        BarsHost.Content = null;
        DevicesHost.Content = null;
        GlassToggle.Visibility = Visibility.Collapsed;
    }

    /// <summary>
    /// The bridge came up or went away, from the host's own bridge_attached and
    /// bridge_detached events or from a call that found nothing behind the
    /// function table. A drop is not a close: the window stays up saying so,
    /// because a reconnect may follow and usually does.
    /// </summary>
    public async void OnBridgeStateChanged(bool attached)
    {
        try
        {
            if (!attached)
            {
                _link = BridgeLink.Lost;
                _streamActive = false;

                // An install that was running when the host went away will never
                // report back, so its row would sit on "Installing..." for good.
                _extensions.Installing.Clear();
                RenderAll();

                // Extensions are the one section RenderAll does not own: the
                // Install buttons come from the panel's own listing, so that is
                // re-read and the panel draws its error row in place of them.
                await RefreshExtensionsAsync();
                return;
            }

            if (_link == BridgeLink.Live || _busy)
            {
                // Already live, or a read is in flight that will settle the
                // link when it lands. Flipping to Connecting here would park
                // the window on a state nothing afterwards clears, because
                // RefreshAsync bows out while another one is running.
                return;
            }

            // Back. Everything on the page was read from a host that has since
            // been away, so all three sessions are re-read rather than trusted.
            // Staged edits survive: they live in the session, and a row the
            // host moved while it was gone becomes a conflict at Apply.
            _link = BridgeLink.Connecting;
            RenderAll();
            await RefreshAsync();
            await RefreshPairingAsync();
            await RefreshExtensionsAsync();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not follow the host coming or going", e);
        }
    }

    private void RenderExtensions()
    {
        var panel = new ExtensionsPanel(_extensions, BeginInstallExtension);
        ExtensionsHost.Content = panel.Build();
    }

    private async Task RefreshExtensionsAsync()
    {
        await _extensions.RefreshAsync();
        RenderExtensions();
    }

    /// <summary>
    /// Starts an install and shows the row as busy. The host runs the installer
    /// on its own task pool and answers with an event, so this returns at once
    /// rather than holding the UI thread through a driver install.
    /// </summary>
    private void BeginInstallExtension(string id)
    {
        _extensions.BeginInstall(id);
        RenderExtensions();
    }

    /// <summary>The host finished an install. Show what it said, then re-read
    /// the listing, so the row reflects what the host has now rather than what
    /// it had when the button was clicked.</summary>
    public async void OnExtensionInstallFinished(JsonObject payload)
    {
        try
        {
            if (!_extensions.OnInstallEvent(payload))
            {
                return;
            }
            RenderExtensions();
            await _extensions.RefreshAsync();
            RenderExtensions();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not finish an extension install", e);
        }
    }

    /// <summary>
    /// The status dot and the soft ring behind it. Three colours rather than
    /// two now, so the state before the host has answered is not drawn as the
    /// state where it answered badly.
    /// </summary>
    /// <param name="brushKey">Theme brush for the dot itself.</param>
    /// <param name="ring">The ring colour, at the same 0x2E alpha the two
    /// original ones used.</param>
    private void SetDot(string brushKey, Color ring)
    {
        StatusDot.Fill = (SolidColorBrush)Application.Current.Resources[brushKey];
        StatusDotRing.Fill = new SolidColorBrush(ring);
    }

    private void RenderForm()
    {
        if (_link != BridgeLink.Live || _session?.Snapshot is null)
        {
            FormHost.Content = null;
            GlassToggle.Visibility = Visibility.Collapsed;
            return;
        }
        GlassToggle.Visibility = Visibility.Visible;
        // The outer control holds the state; the switch inside it is bound to this.
        GlassToggle.IsChecked = _advancedOpen;
        var form = new SettingsForm(
            _session,
            _advancedOpen,
            _expandedEncoderSections,
            stageAndRender: (key, value) =>
            {
                _session.Stage(key, value);
                RenderForm();
                RenderBars();
            },
            stageQuiet: (key, value) =>
            {
                // A field that is left without being edited stages nothing. The
                // bar is not rebuilt for that: the focus change that raised this
                // can be the mouse-down on Apply, and replacing the button under
                // a press that is already under way makes the click vanish.
                if (_session.Stage(key, value))
                {
                    RenderBars();
                }
            },
            resolveConflict: ResolveConflict,
            invokeAction: InvokeAction,
            toggleEncoderSection: group =>
            {
                if (!_expandedEncoderSections.Add(group))
                {
                    _expandedEncoderSections.Remove(group);
                }
                RenderForm();
            });
        FormHost.Content = form.Build();
    }

    /// <summary>
    /// Run an action key.
    /// </summary>
    /// <remarks>
    /// Not routed through the Apply bar, because an action never reaches the
    /// dirty set that bar exists to flush: it fires on the press and is done.
    /// It still takes the busy latch, so it cannot overlap an Apply or a Revert
    /// writing to the same host, and it still re-renders afterwards because the
    /// action may well have changed what the host reports.
    /// </remarks>
    private async void InvokeAction(string key)
    {
        if (_session is null || _busy)
        {
            return;
        }
        _busy = true;
        try
        {
            await _session.InvokeActionAsync(key);
        }
        finally
        {
            _busy = false;
        }
        RenderAll();
    }

    private void ResolveConflict(string key, bool keepMine)
    {
        if (_session is null)
        {
            return;
        }
        _session.Conflicts.Remove(key);
        if (!keepMine)
        {
            _session.Pending.Remove(key);
        }
        RenderForm();
        RenderBars();
    }

    private void RenderBars()
    {
        // Apply, Discard, Restart now and Revert all write through the host, so
        // none of them is worth a button while there is no host. The dirty set
        // behind them is untouched and the bar comes back with it.
        if (_link != BridgeLink.Live || _session is null)
        {
            BarsHost.Content = null;
            return;
        }

        var stack = new StackPanel();

        // The relaunch bar is gone with the reason for it. It existed because
        // the app watched the config file and had to reconnect its socket after
        // a binding change. There is no socket now, and
        // the host tells the UI directly when the file changes.

        if (_session.Snapshot is null)
        {
            BarsHost.Content = stack.Children.Count > 0 ? stack : null;
            return;
        }

        if (_session.GeneralError is { } general)
        {
            stack.Children.Add(Bar(
                new TextBlock
                {
                    Text = general,
                    FontSize = 9.5,
                    Foreground = (SolidColorBrush)Application.Current.Resources["RedBrush"],
                    TextWrapping = TextWrapping.Wrap,
                    VerticalAlignment = VerticalAlignment.Center,
                },
                Color.FromArgb(0x1F, 0xFF, 0x3B, 0x30)));
        }

        if (_session.RestartBanner() is { } banner)
        {
            var grid = new Grid();
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var text = new TextBlock
            {
                Text = _streamActive
                    ? banner + " Restarting now would end the stream that is running."
                    : banner,
                FontSize = 9.5,
                Foreground = (SolidColorBrush)Application.Current.Resources["BannerTextBrush"],
                TextWrapping = TextWrapping.Wrap,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(0, 0, 7, 0),
            };
            Grid.SetColumn(text, 0);
            grid.Children.Add(text);
            var restart = new Button
            {
                Content = "Restart now",
                Style = (Style)Application.Current.Resources["SecondaryButton"],
            };
            restart.Click += async (_, _) => await RestartHostAsync();
            Grid.SetColumn(restart, 1);
            grid.Children.Add(restart);
            stack.Children.Add(Bar(grid, Color.FromArgb(0x29, 0xFE, 0xBC, 0x2E)));
        }

        foreach (var revert in _session.Store.Reverts.ToList())
        {
            var grid = new Grid();
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var oldText = revert.OldRaw is null ? "not set" : revert.OldRaw;
            var label = RowCatalog.RowLabel(revert.Key);
            var message = revert.Class == "endpoint"
                ? $"{label} was {oldText}. The old address answers until the host restarts."
                : $"{label} was {oldText}.";
            var text = new TextBlock
            {
                Text = message,
                FontSize = 9.5,
                Foreground = (SolidColorBrush)Application.Current.Resources["Label2Brush"],
                TextWrapping = TextWrapping.Wrap,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(0, 0, 7, 0),
            };
            Grid.SetColumn(text, 0);
            grid.Children.Add(text);
            var button = new Button
            {
                Content = revert.Class == "endpoint" ? "Revert network change" : $"Revert {label}",
                Style = (Style)Application.Current.Resources["SecondaryButton"],
            };
            var entry = revert;
            button.Click += async (_, _) => await RevertAsync(entry);
            Grid.SetColumn(button, 1);
            grid.Children.Add(button);
            stack.Children.Add(Bar(grid, Color.FromArgb(0xFF, 0xFF, 0xFF, 0xFF)));
        }

        int dirty = _session.Pending.Count;
        if (dirty > 0 || _session.Conflicts.Count > 0)
        {
            var grid = new Grid();
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

            // What Apply will do, said before it does it. The effect class comes
            // from the schema, so a setting that needs a restart says so here
            // rather than surprising someone mid-stream.
            string label = _session.Conflicts.Count > 0
                ? "Settle the marked rows, then Apply."
                : (dirty == 1 ? "1 change not applied yet" : $"{dirty} changes not applied yet")
                  + (_session.PendingEffectSummary() is { } effects ? "  " + effects : "");
            var text = new TextBlock
            {
                Text = label,
                FontSize = 10,
                Foreground = (SolidColorBrush)Application.Current.Resources["LabelBrush"],
                TextWrapping = TextWrapping.Wrap,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(0, 0, 7, 0),
            };
            Grid.SetColumn(text, 0);
            grid.Children.Add(text);

            var discard = new Button
            {
                Content = "Discard",
                Style = (Style)Application.Current.Resources["SecondaryButton"],
                Margin = new Thickness(0, 0, 5, 0),
            };
            discard.Click += (_, _) =>
            {
                _session.Discard();
                RenderForm();
                RenderBars();
            };
            Grid.SetColumn(discard, 1);
            grid.Children.Add(discard);

            var apply = new Button
            {
                Content = "Apply",
                Style = (Style)Application.Current.Resources["PrimaryButton"],
                Padding = new Thickness(12, 3, 12, 4),
                IsEnabled = _session.Conflicts.Count == 0,
            };
            apply.Click += async (_, _) => await ApplyAsync();
            Grid.SetColumn(apply, 2);
            grid.Children.Add(apply);

            stack.Children.Add(Bar(grid, Color.FromArgb(0xFF, 0xFF, 0xFF, 0xFF)));
        }

        BarsHost.Content = stack.Children.Count > 0 ? stack : null;
    }

    private static Border Bar(UIElement child, Color background)
    {
        return new Border
        {
            Background = new SolidColorBrush(background),
            CornerRadius = new CornerRadius(8),
            BorderBrush = new SolidColorBrush(Color.FromArgb(0x1A, 0, 0, 0)),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(8, 5, 8, 5),
            Margin = new Thickness(0, 4, 0, 0),
            Child = child,
        };
    }

    // ---- Apply and hazard confirmation --------------------------------------

    private async Task ApplyAsync()
    {
        if (_session is null || _busy)
        {
            return;
        }

        // Hazard keys (lockout) confirm before anything is sent: endpoint movers
        // and identity paths retype the new value, encryption modes confirm in
        // plain words. Cancelling any one of them cancels the whole apply.
        foreach (var keyName in _session.Pending.Keys.ToList())
        {
            var key = _session.FindKey(keyName);
            if (key is null || !key.Lockout)
            {
                continue;
            }
            var newRaw = _session.DisplayRaw(key) ?? "";
            var message = RowCatalog.HazardConfirmation(keyName) ?? "This can lock clients out of the host.";
            message += " It " + SettingsSession.EffectLabel(key) + ".";
            if (key.Effect == "restart" && _streamActive)
            {
                message += " A stream is running; it will keep going until Caracal restarts.";
            }
            bool confirmed = await ShowConfirmAsync(
                $"Change {RowCatalog.RowLabel(keyName)} to {(newRaw.Length > 0 ? newRaw : "(default)")}?",
                message,
                RowCatalog.RequiresRetype(keyName) && newRaw.Length > 0 ? newRaw : null);
            if (!confirmed)
            {
                return;
            }
        }

        _busy = true;
        try
        {
            await _session.ApplyAsync();
        }
        finally
        {
            _busy = false;
        }
        RenderAll();
    }

    private async Task RevertAsync(RevertEntry entry)
    {
        if (_session is null || _busy)
        {
            return;
        }
        _busy = true;
        try
        {
            await _session.RevertAsync(entry);
        }
        finally
        {
            _busy = false;
        }
        RenderAll();
    }

    /// <summary>
    /// In-window modal confirm. With a retype target, the confirm button stays
    /// disabled until the typed text matches the new value exactly.
    /// </summary>
    private Task<bool> ShowConfirmAsync(string title, string message, string? retype)
    {
        var completion = new TaskCompletionSource<bool>();

        var card = new Border
        {
            Background = Brushes.White,
            CornerRadius = new CornerRadius(10),
            Padding = new Thickness(14),
            MaxWidth = 340,
            HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Center,
            Effect = new System.Windows.Media.Effects.DropShadowEffect
            {
                Direction = 270,
                ShadowDepth = 12,
                BlurRadius = 40,
                Color = Color.FromRgb(0x1E, 0x14, 0x32),
                Opacity = 0.4,
            },
        };
        var stack = new StackPanel();
        stack.Children.Add(new TextBlock
        {
            Text = title,
            FontSize = 11,
            FontWeight = FontWeights.SemiBold,
            Foreground = (SolidColorBrush)Application.Current.Resources["LabelBrush"],
            TextWrapping = TextWrapping.Wrap,
        });
        stack.Children.Add(new TextBlock
        {
            Text = message,
            FontSize = 10,
            Foreground = (SolidColorBrush)Application.Current.Resources["Label2Brush"],
            TextWrapping = TextWrapping.Wrap,
            Margin = new Thickness(0, 5, 0, 0),
        });

        var confirm = new Button
        {
            Content = "Confirm",
            Style = (Style)Application.Current.Resources["PrimaryButton"],
            Padding = new Thickness(12, 3, 12, 4),
            IsEnabled = retype is null,
        };

        if (retype is not null)
        {
            stack.Children.Add(new TextBlock
            {
                Text = "Type the new value to confirm.",
                FontSize = 9.5,
                Foreground = (SolidColorBrush)Application.Current.Resources["Label3Brush"],
                Margin = new Thickness(0, 7, 0, 2),
            });
            var box = new TextBox
            {
                Style = (Style)Application.Current.Resources["MacField"],
                TextAlignment = TextAlignment.Left,
            };
            box.TextChanged += (_, _) => confirm.IsEnabled = box.Text == retype;
            box.KeyDown += (_, e) =>
            {
                if (e.Key == Key.Enter && confirm.IsEnabled)
                {
                    Close(true);
                }
            };
            stack.Children.Add(box);
        }

        var buttons = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            HorizontalAlignment = HorizontalAlignment.Right,
            Margin = new Thickness(0, 9, 0, 0),
        };
        var cancel = new Button
        {
            Content = "Cancel",
            Style = (Style)Application.Current.Resources["SecondaryButton"],
            Margin = new Thickness(0, 0, 5, 0),
        };
        cancel.Click += (_, _) => Close(false);
        confirm.Click += (_, _) => Close(true);
        buttons.Children.Add(cancel);
        buttons.Children.Add(confirm);
        stack.Children.Add(buttons);

        card.Child = stack;
        DialogOverlay.Children.Clear();
        DialogOverlay.Children.Add(card);
        DialogOverlay.Visibility = Visibility.Visible;

        void Close(bool result)
        {
            DialogOverlay.Visibility = Visibility.Collapsed;
            DialogOverlay.Children.Clear();
            completion.TrySetResult(result);
        }

        return completion.Task;
    }

    /// <summary>
    /// Restart, which means the whole product rather than a second process. The
    /// UI and the host share one executable, so starting a copy of
    /// Environment.ProcessPath would have started a second streaming host. The
    /// host owns its own restart path and already knows whether it is
    /// service-hosted or running from a console.
    ///
    /// A restart-class setting never restarts anything by itself. This is the
    /// only path that does, and while a stream is running it asks first: the
    /// restart drops the stream, and nobody should discover that by watching it
    /// happen.
    /// </summary>
    private async Task RestartHostAsync()
    {
        // Asked again here rather than trusted from the last event. This is the
        // one button that drops a live session, and it is worth one call to the
        // host to be sure of what it is about to end.
        _streamActive = await Task.Run(HostBridge.StreamActive);
        if (_streamActive)
        {
            bool confirmed = await ShowConfirmAsync(
                "Restart Caracal now?",
                "A stream is running. Restarting ends it, and whoever is connected will be dropped.",
                null);
            if (!confirmed)
            {
                return;
            }
        }
        HostBridge.RequestRestart();
    }

    // ---- Chrome handlers -----------------------------------------------------

    private async void Retry_Click(object sender, RoutedEventArgs e)
    {
        await RefreshAsync();
    }

    private void Pair_Click(object sender, RoutedEventArgs e)
    {
        ShowPairingSheet();
    }

    // Click, not a mouse handler: ButtonBase has already flipped IsChecked by the
    // time this runs, so the state is read off the control rather than negated
    // here. That keeps the two in step when the toggle is driven from the
    // keyboard or from automation, neither of which the old Border could be.
    private void GlassToggle_Click(object sender, RoutedEventArgs e)
    {
        _advancedOpen = GlassToggle.IsChecked == true;
        SourceFooter.Visibility = _advancedOpen ? Visibility.Collapsed : Visibility.Visible;
        RenderForm();
    }

    private void SourceLink_RequestNavigate(object sender, RequestNavigateEventArgs e)
    {
        try
        {
            using var browser = Process.Start(new ProcessStartInfo(e.Uri.AbsoluteUri) { UseShellExecute = true });
        }
        catch (Exception ex)
        {
            HostBridge.LogException("could not open the source code page", ex);
        }
        e.Handled = true;
    }

    private void Titlebar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ButtonState != MouseButtonState.Pressed)
        {
            return;
        }

        try
        {
            DragMove();
        }
        catch (InvalidOperationException)
        {
            // Button released between the event and the call; nothing to drag.
        }
    }

    private void CloseLight_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }

    private void CloseCommand_Executed(object sender, ExecutedRoutedEventArgs e)
    {
        // Match the red close control. OnClosing decides whether this hides the
        // settings window to the tray or exits during an explicit application quit.
        Close();
        e.Handled = true;
    }

    private void MinimizeLight_Click(object sender, RoutedEventArgs e)
    {
        WindowState = WindowState.Minimized;
    }

    private void ZoomLight_Click(object sender, RoutedEventArgs e)
    {
        ZoomVertical();
    }

    // ---- Vertical-only resize ------------------------------------------------
    //
    // The HWND and the visible chrome now have the same bounds. The old layered
    // window was 140 DIPs wider and 96 DIPs taller than the card on screen so two
    // WPF effects had somewhere to paint a shadow. On a top-edge resize, Windows
    // held the invisible HWND bottom still while WPF re-laid out the card bottom
    // 90 DIPs above it. That asynchronous second edge is the rubber-band the user
    // saw. WindowChrome supplies the DWM shadow and native top/bottom resize areas
    // without an inset card or a per-pixel-alpha window.
    //
    // So width is pinned in three places, because each covers a route the others
    // do not:
    //
    //   MinWidth = MaxWidth in XAML   stops WPF's own layout from proposing one.
    //   WM_GETMINMAXINFO              stops drag-resize and maximise.
    //   WM_WINDOWPOSCHANGING          stops everything else, including any
    //                                 SetWindowPos the shell makes, which does
    //                                 not consult MINMAXINFO at all.
    //
    // WindowChrome's ResizeBorderThickness is 0,6,0,6, so the native non-client
    // path exposes only the two height grips. There is no custom WM_NCHITTEST and
    // therefore no second implementation of the sizing loop.

    private const double WindowWidthDip = 520;

    /// <summary>How tall the chrome opens, as a fraction of the work area.</summary>
    private const double DefaultChromeFraction = 2.0 / 3.0;

    private int? _zoomRestoreHeightPx;

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        if (PresentationSource.FromVisual(this) is HwndSource source)
        {
            source.AddHook(WindowProc);
        }
        DisableSnap();
        SizeToWorkArea();
    }

    /// <summary>
    /// Takes WS_MAXIMIZEBOX back off the window. That bit is what Windows reads to
    /// decide whether a window joins in with Aero Snap, the Win+arrow shortcuts
    /// and the Windows 11 snap layouts flyout, and ResizeMode.CanResize asks WPF
    /// for it: there is no way to say "resizable, but not a snap target" in XAML.
    /// This is a settings window that only grows one way, so a half-screen snap
    /// has nothing to offer it, and filling the height is what the green light
    /// already does.
    ///
    /// WS_THICKFRAME stays. WindowChrome's top and bottom resize areas need it.
    /// </summary>
    private void DisableSnap()
    {
        var hwnd = new WindowInteropHelper(this).Handle;
        if (hwnd == IntPtr.Zero)
        {
            return;
        }

        int style = Native.GetWindowLongW(hwnd, Native.GWL_STYLE);
        if ((style & Native.WS_MAXIMIZEBOX) != 0)
        {
            Native.SetWindowLongW(hwnd, Native.GWL_STYLE, style & ~Native.WS_MAXIMIZEBOX);
        }
    }

    /// <summary>
    /// Sets the height the window opens at, and puts it on the screen it opened on.
    ///
    /// WPF creates the window at the height declared in XAML before any of the
    /// handlers below can object, so neither WM_GETMINMAXINFO nor
    /// WM_WINDOWPOSCHANGING ever sees the initial size, and that declared height
    /// is a number chosen without a monitor to measure. Two thirds of the work
    /// area is the number that means something on any of them. The window is still
    /// hidden at this point, so nobody sees the resize.
    /// </summary>
    private void SizeToWorkArea()
    {
        var hwnd = new WindowInteropHelper(this).Handle;
        if (hwnd == IntPtr.Zero
            || !Native.GetWindowRect(hwnd, out var rect)
            || !Native.TryGetWorkArea(hwnd, out var work))
        {
            return;
        }

        double scale = DpiScale(hwnd);
        int available = work.bottom - work.top;
        int filled = FilledHeightPx(work);
        int smallest = Math.Min((int)Math.Round(MinHeight * scale), filled);

        int height = Math.Clamp(
            (int)Math.Round(available * DefaultChromeFraction), smallest, filled);

        int top = work.top + ((available - height) / 2);

        Native.SetWindowPos(hwnd, IntPtr.Zero, rect.left, top,
            rect.right - rect.left, height,
            Native.SWP_NOZORDER | Native.SWP_NOACTIVATE);
    }

    /// <summary>
    /// The window height whose chrome exactly fills the work area, in device
    /// pixels. The HWND and chrome are the same rectangle.
    /// </summary>
    private static int FilledHeightPx(in Native.RECT work)
    {
        return work.bottom - work.top;
    }

    private IntPtr WindowProc(IntPtr hwnd, int msg, IntPtr wParam, IntPtr lParam, ref bool handled)
    {
        try
        {
            switch (msg)
            {
                case Native.WM_GETMINMAXINFO:
                    OnGetMinMaxInfo(hwnd, lParam);
                    handled = true;
                    return IntPtr.Zero;

                case Native.WM_WINDOWPOSCHANGING:
                    OnWindowPosChanging(hwnd, lParam);
                    return IntPtr.Zero;

                case Native.WM_EXITSIZEMOVE:
                    // A height the user chose by hand replaces the one Zoom would
                    // have put back, so the green light stops offering a stale one.
                    _zoomRestoreHeightPx = null;
                    return IntPtr.Zero;

                case Native.WM_SYSCOMMAND:
                    // Belt and braces behind DisableSnap: a maximise can still be
                    // asked for through the system menu or a shell automation
                    // call, and this window has no maximised state worth entering.
                    if ((wParam.ToInt64() & 0xFFF0) == Native.SC_MAXIMIZE)
                    {
                        handled = true;
                    }
                    return IntPtr.Zero;
            }
        }
        catch (Exception ex)
        {
            // A throw here reaches a native frame. Log and let Windows do the
            // default thing rather than take the host down over a resize.
            HostBridge.LogException("window message handling failed", ex);
        }

        return IntPtr.Zero;
    }

    private void OnGetMinMaxInfo(IntPtr hwnd, IntPtr lParam)
    {
        double scale = DpiScale(hwnd);
        var info = Marshal.PtrToStructure<Native.MINMAXINFO>(lParam);

        int width = (int)Math.Round(WindowWidthDip * scale);
        int minHeight = (int)Math.Round(MinHeight * scale);

        info.ptMinTrackSize.x = width;
        info.ptMaxTrackSize.x = width;
        info.ptMinTrackSize.y = minHeight;

        if (Native.TryGetWorkArea(hwnd, out var work))
        {
            int maxHeight = Math.Max(minHeight, FilledHeightPx(work));
            info.ptMaxTrackSize.y = maxHeight;
            info.ptMaxSize.x = width;
            info.ptMaxSize.y = maxHeight;
        }

        Marshal.StructureToPtr(info, lParam, fDeleteOld: false);
    }

    private void OnWindowPosChanging(IntPtr hwnd, IntPtr lParam)
    {
        var pos = Marshal.PtrToStructure<Native.WINDOWPOS>(lParam);
        if ((pos.flags & Native.SWP_NOSIZE) != 0)
        {
            // A move with nothing resized. Where the window may be dragged to is
            // not this handler's business; only how tall it may be is.
            return;
        }

        if (Native.IsIconic(hwnd))
        {
            // Minimising is a resize to something small at coordinates far off
            // the desktop, and neither the height nor the position it asks for
            // is the user's to argue with.
            return;
        }

        double scale = DpiScale(hwnd);
        int width = (int)Math.Round(WindowWidthDip * scale);
        bool moving = (pos.flags & Native.SWP_NOMOVE) == 0;

        // Height gets bounded here as well as in WM_GETMINMAXINFO, because that
        // message only governs sizing the user drives, and the window is created
        // at its declared height before anything asks a monitor how tall it is.
        int height = pos.cy;
        int top = pos.y;
        if (Native.TryGetWorkArea(hwnd, out var work))
        {
            int filled = FilledHeightPx(work);
            int smallest = Math.Min((int)Math.Round(MinHeight * scale), filled);
            height = Math.Clamp(height, smallest, filled);

            if (moving && Native.GetWindowRect(hwnd, out var rect))
            {
                // Which edge is being dragged decides which one holds still. A
                // top-edge drag arrives as a new y with the bottom unchanged, so
                // clamping the height and leaving y alone would walk the bottom
                // edge up the screen while the user pulls the top down on it.
                if (pos.y != rect.top)
                {
                    top = pos.y + pos.cy - height;
                }

                top = Math.Clamp(top, work.top, work.bottom - height);
            }
        }

        if (pos.cx == width && pos.cy == height && (!moving || pos.y == top))
        {
            return;
        }

        pos.cx = width;
        pos.cy = height;
        if (moving)
        {
            pos.y = top;
        }
        Marshal.StructureToPtr(pos, lParam, fDeleteOld: false);
    }

    /// <summary>
    /// The green light. Fills the work area's height, and puts the previous height
    /// back next time. Done in device pixels through SetWindowPos rather than
    /// Window.Top and Window.Height, because those are device-independent units
    /// measured against a monitor that is not necessarily this one.
    /// </summary>
    private void ZoomVertical()
    {
        var hwnd = new WindowInteropHelper(this).Handle;
        if (hwnd == IntPtr.Zero || !Native.GetWindowRect(hwnd, out var rect))
        {
            return;
        }
        if (!Native.TryGetWorkArea(hwnd, out var work))
        {
            return;
        }

        double scale = DpiScale(hwnd);
        int width = rect.right - rect.left;
        int current = rect.bottom - rect.top;
        int filled = FilledHeightPx(work);
        int smallest = Math.Min((int)Math.Round(MinHeight * scale), filled);

        int target;
        if (current < filled)
        {
            _zoomRestoreHeightPx = current;
            target = filled;
        }
        else
        {
            // Already full height. Go back to the height this came from, or to
            // the height the window opens at, or failing both to the smallest it
            // admits to. Something has to be on the other side of the toggle, or
            // the light is a control that never does anything.
            target = _zoomRestoreHeightPx
                ?? (int)Math.Round((work.bottom - work.top) * DefaultChromeFraction);
            target = Math.Clamp(target, smallest, filled);
            if (target >= filled)
            {
                target = smallest;
            }
            if (target >= filled)
            {
                return;  // The work area is no taller than the window's minimum.
            }
            _zoomRestoreHeightPx = null;
        }

        int top = Math.Clamp(rect.top, work.top, work.bottom - target);
        Native.SetWindowPos(hwnd, IntPtr.Zero, rect.left, top, width, target,
            Native.SWP_NOZORDER | Native.SWP_NOACTIVATE);
    }

    private double DpiScale(IntPtr hwnd)
    {
        // GetDpiForWindow is right at the moment the message arrives, which
        // VisualTreeHelper's cached value is not during a DPI change.
        try
        {
            uint dpi = Native.GetDpiForWindow(hwnd);
            if (dpi >= 48)
            {
                return dpi / 96.0;
            }
        }
        catch (EntryPointNotFoundException)
        {
            // Older than Windows 10 1607. The manifest says otherwise, but a
            // missing export should not be a crash.
        }
        catch (DllNotFoundException)
        {
        }

        return VisualTreeHelper.GetDpi(this).DpiScaleX;
    }

    private static class Native
    {
        internal const int WM_GETMINMAXINFO = 0x0024;
        internal const int WM_WINDOWPOSCHANGING = 0x0046;
        internal const int WM_SYSCOMMAND = 0x0112;
        internal const int WM_EXITSIZEMOVE = 0x0232;

        internal const int SC_MAXIMIZE = 0xF030;

        internal const int SWP_NOSIZE = 0x0001;
        internal const int SWP_NOMOVE = 0x0002;
        internal const int SWP_NOZORDER = 0x0004;
        internal const int SWP_NOACTIVATE = 0x0010;

        internal const int GWL_STYLE = -16;
        internal const int WS_MAXIMIZEBOX = 0x00010000;

        private const int MONITOR_DEFAULTTONEAREST = 2;

        [StructLayout(LayoutKind.Sequential)]
        internal struct POINT
        {
            public int x;
            public int y;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct RECT
        {
            public int left;
            public int top;
            public int right;
            public int bottom;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct MINMAXINFO
        {
            public POINT ptReserved;
            public POINT ptMaxSize;
            public POINT ptMaxPosition;
            public POINT ptMinTrackSize;
            public POINT ptMaxTrackSize;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct WINDOWPOS
        {
            public IntPtr hwnd;
            public IntPtr hwndInsertAfter;
            public int x;
            public int y;
            public int cx;
            public int cy;
            public int flags;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct MONITORINFO
        {
            public int cbSize;
            public RECT rcMonitor;
            public RECT rcWork;
            public int dwFlags;
        }

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool SetWindowPos(IntPtr hwnd, IntPtr insertAfter,
            int x, int y, int cx, int cy, int flags);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool IsIconic(IntPtr hwnd);

        [DllImport("user32.dll")]
        internal static extern uint GetDpiForWindow(IntPtr hwnd);

        // GWL_STYLE is a 32-bit field on both architectures, so the non-Ptr pair
        // is the right one and is the one that exists in 32-bit user32.
        [DllImport("user32.dll", EntryPoint = "GetWindowLongW")]
        internal static extern int GetWindowLongW(IntPtr hwnd, int index);

        [DllImport("user32.dll", EntryPoint = "SetWindowLongW")]
        internal static extern int SetWindowLongW(IntPtr hwnd, int index, int value);

        [DllImport("user32.dll")]
        private static extern IntPtr MonitorFromWindow(IntPtr hwnd, int flags);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool GetMonitorInfoW(IntPtr monitor, ref MONITORINFO info);

        /// <summary>Work area of the monitor this window is on, in device pixels.</summary>
        internal static bool TryGetWorkArea(IntPtr hwnd, out RECT work)
        {
            work = default;
            var monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (monitor == IntPtr.Zero)
            {
                return false;
            }
            var info = new MONITORINFO { cbSize = Marshal.SizeOf<MONITORINFO>() };
            if (!GetMonitorInfoW(monitor, ref info))
            {
                return false;
            }
            work = info.rcWork;
            return true;
        }
    }
}
