using System.Text.Json.Nodes;
using System.Windows;
using Caracal.App.Interop;
using Caracal.App.Tray;

namespace Caracal.App;

public partial class App : Application
{
    private TrayPresence? _tray;
    private MainWindow? _window;

    /// <summary>
    /// Whether teardown has already run. Two things can start it now: the
    /// host's host_exiting event, and a Quit with no host to send it to.
    /// Shutdown() throws if it is reached twice, and taking the streaming host
    /// down over a double click on Quit is not a trade worth making.
    /// </summary>
    private bool _closing;

    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);

        // Explicit shutdown: closing the main window hides it to the tray
        // instead of ending anything (MainWindow.OnClosing). The host is the
        // only thing that decides when this process stops, and it tells us
        // through the shutdown event below.
        ShutdownMode = ShutdownMode.OnExplicitShutdown;

        // e.Args is empty here and always will be: the CLR gets no argv when it
        // is started in-process. Nothing needs it. What used to be carried on
        // the command line, the config path, the ports, is read from the host
        // that has the file open.
        _window = new MainWindow();
        MainWindow = _window;
        var window = _window;

        // Deliberately not Show(). Under the service the host starts at boot, so
        // a window that appears every boot is not "governed by the host's
        // startup behavior", it is an annoyance. The window comes up when the
        // user asks: the tray, the Start Menu shortcut, or once on first run.
        _tray = new TrayPresence(_window, Quit, window.ShowPairingSheet, Restart);

        HostBridge.HostEvent += OnHostEvent;

        // The host says bridge_detached when it notices; this fires when a call
        // notices first, which is the case a dead host cannot report on its own
        // behalf. Both end up in OnBridgeState, so the window only has one idea
        // of whether there is a host.
        HostBridge.AttachedChanged += OnBridgeState;
        HostBridge.StartListening(Dispatcher);

        // A stream can start before login. Seed the window and tray now
        // so Restart warns about active streams before the next state event.
        bool streaming = HostBridge.StreamActive();
        _window.SeedStreamState(streaming);
        _tray.SetStreamActive(streaming);
    }

    private void OnHostEvent(JsonObject e)
    {
        // Two naming conventions on one channel, and both are read. Everything
        // the host raises about streaming, pairing and config has always named
        // itself with "event"; the bridge's own lifecycle events name
        // themselves with "kind". Renaming either would break the other side of
        // an agreed contract, so this reads whichever one is present.
        switch (e["kind"]?.GetValue<string>())
        {
            case "host_exiting":
                // The host is on its way down and this is the answer to the
                // tray's Quit. Close for real; the window has nothing left to
                // talk to and an orphaned one just shows a connection error.
                CloseUi();
                return;

            case "bridge_detached":
                // The pipe dropped. Not a shutdown: a reconnect may follow, so
                // the window says so and stays up.
                //
                // Told to the bridge rather than to the window directly. The
                // bridge raises AttachedChanged from there, which is the same
                // path a failed call takes, so the window hears about a drop
                // once however it was noticed, and hears nothing at all if it
                // already knew.
                HostBridge.NoteDetached();
                return;

            case "bridge_attached":
                HostBridge.NoteAttached();
                return;
        }

        switch (e["event"]?.GetValue<string>())
        {
            case "show_ui":
                ShowWindow();
                break;

            case "shutdown":
                // The host is going down and is waiting on us. Close for real.
                CloseUi();
                break;

            case "stream_state":
                bool streaming = e["active"]?.GetValue<bool>() ?? false;
                _window?.OnStreamStateChanged(streaming);
                _tray?.SetStreamActive(streaming);
                break;

            case "host_message":
                _window?.OnHostMessage(
                    e["level"]?.GetValue<string>() ?? "info",
                    e["text"]?.GetValue<string>() ?? "");
                break;

            case "config_changed":
                _window?.OnConfigChanged(e["config_version"]?.GetValue<string>());
                break;

            case "extension_install":
                _window?.OnExtensionInstallFinished(e);
                break;

            case "pairing_waiting":
            case "pairing_done":
            case "pairing_failed":
            case "pairing_timeout":
                _window?.OnPairingEvent(e["event"]!.GetValue<string>(), e);
                break;
        }
    }

    /// <summary>
    /// The bridge came up or went away. Reached from the host's own
    /// bridge_attached and bridge_detached events and from a call that found
    /// nothing on the other end, so it has to be safe to run twice with the
    /// same value.
    /// </summary>
    private void OnBridgeState(bool attached)
    {
        _window?.OnBridgeStateChanged(attached);
        if (!attached)
        {
            // The tray's readout follows the window's, and the window's has
            // just become "no host".
            _tray?.SetStreamActive(false);
        }
    }

    private void ShowWindow()
    {
        if (_window is null)
        {
            return;
        }
        _window.Show();
        _window.WindowState = WindowState.Normal;
        _window.Activate();
    }

    /// <summary>
    /// Quit from the tray. One shutdown owner, and it is the host: this asks,
    /// the host decides, and the host tells us to close on its way down (the
    /// host_exiting event above). Doing it the other way round would leave a
    /// host running with no way to reach it.
    ///
    /// The exception is a host that is already gone. There is nothing left to
    /// ask and nothing left to wait for, so this closes itself rather than
    /// leaving a Quit button that does nothing at all.
    /// </summary>
    private void Quit()
    {
        if (!HostBridge.RequestExit())
        {
            CloseUi();
        }
    }

    /// <summary>
    /// Restart from the tray, and the only Restart there is: the C++ tray that
    /// used to carry a second one is gone, along with the second icon it lived
    /// in. Like Quit, this covers the pair rather than half of it. The host
    /// restarts itself, and this window reattaches over the bridge on its own,
    /// so there is nothing to tear down or reopen here.
    ///
    /// A restart that cannot be asked for is reported the same way any other
    /// detached call is, rather than silently doing nothing.
    /// </summary>
    private void Restart()
    {
        if (!HostBridge.RequestRestart())
        {
            _window?.OnHostMessage("error", "Caracal isn't running, so it can't be restarted.");
        }
    }

    private void CloseUi()
    {
        if (_closing)
        {
            return;
        }
        _closing = true;

        HostBridge.HostEvent -= OnHostEvent;
        HostBridge.AttachedChanged -= OnBridgeState;
        HostBridge.StopListening();
        _window?.AllowRealClose();
        _tray?.Dispose();
        _tray = null;
        Shutdown();
    }

    protected override void OnExit(ExitEventArgs e)
    {
        _tray?.Dispose();
        _tray = null;
        base.OnExit(e);
    }
}
