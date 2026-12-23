using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Windows;
using Caracal.App.Interop;

namespace Caracal.App;

/// <summary>
/// The single managed function the host resolves. Everything the UI needs in
/// either direction travels through the function table this receives, so there
/// is exactly one name the native side has to know.
///
/// There is no Main. The host owns the process and the thread; this runs on an
/// STA thread the host created, and returning from Run means the UI is gone,
/// not that the process is.
/// </summary>
public static unsafe class HostEntry
{
    [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
    public static int Run(nint api)
    {
        // The outer try is load-bearing. An exception escaping an
        // [UnmanagedCallersOnly] method unwinds into a native frame and the
        // runtime kills the process, and this process is a streaming host.
        try
        {
            var p = (CaracalHostApi*)api;
            if (p is null || p->Size < (uint)sizeof(CaracalHostApi) || p->AbiVersion != 1)
            {
                return 3;
            }
            HostBridge.Attach(p);

            AppDomain.CurrentDomain.UnhandledException += (_, e) =>
                HostBridge.Log(5, "unhandled exception on a UI thread: " + e.ExceptionObject);
            TaskScheduler.UnobservedTaskException += (_, e) =>
            {
                HostBridge.LogException("unobserved task exception", e.Exception);
                e.SetObserved();
            };

            var app = new App();
            app.DispatcherUnhandledException += (_, e) =>
            {
                // A render or handler fault should cost the user a log line, not
                // the stream they are in the middle of.
                HostBridge.LogException("UI error", e.Exception);
                e.Handled = true;
            };

            // Not optional: InitializeComponent runs Application.LoadComponent on
            // app.xaml, which is what merges Themes/BigSur.xaml into
            // Application.Current.Resources. Without it every StaticResource
            // lookup in the window and every Res<T> call in the code-built
            // panels fails at parse time.
            app.InitializeComponent();

            return app.Run();
        }
        catch (Exception ex)
        {
            HostBridge.Log(5, "the Caracal UI could not start: " + ex);
            return 4;
        }
    }
}
