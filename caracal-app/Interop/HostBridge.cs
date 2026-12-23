using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text.Json.Nodes;
using System.Windows.Threading;

namespace Caracal.App.Interop;

/// <summary>
/// The host function table, laid out to match src/caracal_bridge.h field for
/// field. Sequential layout and pointer-sized members only: nothing here is
/// passed or returned by value, because that is the only shape mingw's ABI and
/// the CLR's are guaranteed to agree on without an argument.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct CaracalHostApi
{
    public uint Size;
    public uint AbiVersion;
    public delegate* unmanaged[Cdecl]<byte*, void> StringFree;
    public delegate* unmanaged[Cdecl]<int, byte*, void> LogWrite;
    public delegate* unmanaged[Cdecl]<byte*> HostStatus;
    public delegate* unmanaged[Cdecl]<void> RequestExit;
    public delegate* unmanaged[Cdecl]<void> RequestRestart;
    public delegate* unmanaged[Cdecl]<void> UiReady;
    public delegate* unmanaged[Cdecl]<delegate* unmanaged[Cdecl]<byte*, void*, void>, void*, void> SetEventSink;
    public delegate* unmanaged[Cdecl]<byte*> ConfigGet;
    public delegate* unmanaged[Cdecl]<byte*, byte*> ConfigPost;
    public delegate* unmanaged[Cdecl]<byte*> ExtensionsList;
    public delegate* unmanaged[Cdecl]<byte*, void> ExtensionsInstall;
    public delegate* unmanaged[Cdecl]<byte*> UiStateDir;
    public delegate* unmanaged[Cdecl]<byte*> PairingState;
    public delegate* unmanaged[Cdecl]<byte*, byte*> PairingSubmitPin;
    public delegate* unmanaged[Cdecl]<byte*> ClientsList;
    public delegate* unmanaged[Cdecl]<byte*, byte*> ClientUnpair;
    public delegate* unmanaged[Cdecl]<byte*, byte*> ClientSetEnabled;
    public delegate* unmanaged[Cdecl]<byte*> PairingResetFailures;
    // Held for the layout only: the satellite's clipboard owner calls the
    // host's clipboard_publish from native code, never from here. It has to
    // be declared because the field after it is read.
    public delegate* unmanaged[Cdecl]<byte*, byte*> ClipboardPublish;
    public delegate* unmanaged[Cdecl]<byte*, byte*> ClientRename;
}

/// <summary>
/// How the UI talks to the host it lives inside. Replaces the loopback socket
/// the app used to open to the process it was already running in.
///
/// Every string the host returns is host-allocated and host-freed, through
/// StringFree, so the managed side never hands a pointer to a CRT that did not
/// allocate it. Call wraps that so the free cannot be forgotten.
/// </summary>
internal static unsafe class HostBridge
{
    /// <summary>
    /// What every caller says when there is no host to ask. One sentence in one
    /// place: the settings page, the tray, the device list and the extensions
    /// list all hit this, and four hand-written variants of the same fact would
    /// have the user guessing whether they mean different things.
    /// </summary>
    public const string NotRunning = "Caracal isn't running, so nothing can be read or saved.";

    private static CaracalHostApi* _api;
    private static Dispatcher? _dispatcher;
    private static bool _lost;

    /// <summary>Raised on the UI thread for every host event. The payload is
    /// the raw JSON object the host sent.</summary>
    public static event Action<JsonObject>? HostEvent;

    /// <summary>
    /// Raised on the UI thread when the answer to <see cref="Attached"/>
    /// changes, carrying the new value. The host announces the same thing with
    /// bridge_attached and bridge_detached; this fires as well, for the case
    /// the host cannot report because it died holding the channel it would have
    /// reported through.
    /// </summary>
    public static event Action<bool>? AttachedChanged;

    /// <summary>
    /// Whether there is a host on the other end. False before Attach, and false
    /// again once a call comes back with nothing: the function table outlives
    /// the pipe behind it, so a host that has gone leaves pointers that still
    /// call and still return, only they return nothing.
    /// </summary>
    public static bool Attached => _api is not null && !_lost;

    public static void Attach(CaracalHostApi* api)
    {
        _api = api;
        _lost = false;
    }

    /// <summary>What the host's own bridge_detached event sets, so an inferred
    /// detachment and a reported one land in the same field.</summary>
    public static void NoteDetached()
    {
        SetLost(true);
    }

    /// <summary>What the host's own bridge_attached event sets.</summary>
    public static void NoteAttached()
    {
        SetLost(false);
    }

    /// <summary>
    /// Moves the flag and tells the UI thread. Written without a lock on
    /// purpose: calls come off Task.Run threads, and the worst a race here
    /// costs is one duplicate notification of a state the UI already renders
    /// idempotently.
    /// </summary>
    private static void SetLost(bool lost)
    {
        if (_api is null || _lost == lost)
        {
            return;
        }
        _lost = lost;

        var dispatcher = _dispatcher;
        var handler = AttachedChanged;
        if (dispatcher is null || handler is null)
        {
            return;
        }
        dispatcher.BeginInvoke(() => handler(!lost));
    }

    /// <summary>
    /// Reads what a call proved about the pipe, and hands the answer back, or
    /// null when there was nobody to answer.
    ///
    /// Nothing coming back is not an answer. Every host function routed through
    /// here returns JSON, so an empty string means the call went into a dead
    /// pipe. Returning it as "" was the bug: SettingsSession fed it to
    /// JsonNode.Parse, and a host that was simply not running was reported to
    /// the user as a JSON parsing failure.
    /// </summary>
    private static string? Settle(string answer)
    {
        if (answer.Length == 0)
        {
            SetLost(true);
            return null;
        }
        SetLost(false);
        return answer;
    }

    /// <summary>
    /// Registers the event sink and tells the host the UI is up. Called once
    /// the window and tray exist, so a show request that arrived early (a
    /// shortcut click during startup) is delivered rather than dropped.
    /// </summary>
    public static void StartListening(Dispatcher dispatcher)
    {
        _dispatcher = dispatcher;
        if (_api is null)
        {
            return;
        }
        _api->SetEventSink(&OnHostEvent, null);
        _api->UiReady();
    }

    public static void StopListening()
    {
        if (_api is not null)
        {
            _api->SetEventSink(null, null);
        }
        _dispatcher = null;
    }

    /// <summary>
    /// The one callback the host holds a pointer to. A static
    /// [UnmanagedCallersOnly] method, deliberately not a delegate turned into a
    /// function pointer: a delegate needs rooting, and the host crashes on the
    /// next event once the GC collects one that is not.
    ///
    /// Called from whichever host thread produced the event, including the
    /// nvhttp and rtsp threads. It copies while the pointer is valid and hands
    /// off with BeginInvoke, never Invoke: blocking a protocol thread behind a
    /// slow render is a deadlock waiting to be found.
    /// </summary>
    [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
    private static void OnHostEvent(byte* json, void* ctx)
    {
        try
        {
            string payload = Marshal.PtrToStringUTF8((nint)json) ?? "";
            var dispatcher = _dispatcher;
            if (dispatcher is null || payload.Length == 0)
            {
                return;
            }
            dispatcher.BeginInvoke(() => Dispatch(payload));
        }
        catch
        {
            // An exception escaping here unwinds into a native frame and takes
            // the streaming host with it. There is nothing worth that.
        }
    }

    private static void Dispatch(string payload)
    {
        try
        {
            if (JsonNode.Parse(payload) is JsonObject obj)
            {
                HostEvent?.Invoke(obj);
            }
        }
        catch (Exception e)
        {
            Log(4, "could not read a host event: " + e.Message);
        }
    }

    /// <summary>JSON describing the host: version, config path, session,
    /// uptime, whether a stream is running.</summary>
    public static JsonObject? HostStatus()
    {
        if (_api is null)
        {
            return null;
        }
        var text = Settle(Call(_api->HostStatus));
        return text is null ? null : JsonNode.Parse(text) as JsonObject;
    }

    /// <summary>
    /// Whether the host is streaming right now. Asked rather than remembered:
    /// stream_state only fires on a transition, so a stream that was already
    /// running when this window came up never raised one.
    /// </summary>
    public static bool StreamActive()
    {
        try
        {
            return HostStatus()?["stream_active"]?.GetValue<bool>() ?? false;
        }
        catch
        {
            return false;
        }
    }

    /// <summary>
    /// Asks the host to shut down. Returns false when there was no host to ask,
    /// which is the caller's cue that nothing is coming: the tray's Quit waits
    /// for the host to tell it to close, and a request that never went anywhere
    /// would leave it waiting for ever.
    /// </summary>
    public static bool RequestExit()
    {
        if (!Attached)
        {
            return false;
        }
        _api->RequestExit();
        return true;
    }

    /// <summary>Asks the host to restart. False when there was no host to ask.</summary>
    public static bool RequestRestart()
    {
        if (!Attached)
        {
            return false;
        }
        _api->RequestRestart();
        return true;
    }

    /// <summary>Writes to the host's log. Levels follow boost::log's ordinals:
    /// 0 verbose, 1 debug, 2 info, 3 warning, 4 error, 5 fatal.</summary>
    public static void Log(int level, string message)
    {
        if (_api is null)
        {
            return;
        }
        var bytes = System.Text.Encoding.UTF8.GetBytes(message + "\0");
        fixed (byte* p = bytes)
        {
            _api->LogWrite(level, p);
        }
    }

    public static void LogException(string what, Exception e)
    {
        Log(4, what + ": " + e);
    }

    /// <summary>
    /// The config document: schema, current values, live enums, version token.
    /// The same bytes GET /config serves a paired Moonlight client, because the
    /// host builds it once for both. Null when there is no host to ask.
    /// </summary>
    public static string? ConfigGet()
    {
        return _api is null ? null : Settle(Call(_api->ConfigGet));
    }

    /// <summary>
    /// Validates and writes settings. Body is what POST /config takes; the
    /// answer is { "status_code": int, "body": { ... } } so the response
    /// parsers written for that endpoint keep working unchanged. Null when
    /// there is no host, in which case nothing was written.
    /// </summary>
    public static string? ConfigPost(string requestJson)
    {
        return _api is null ? null : Settle(CallWithString(_api->ConfigPost, requestJson));
    }

    /// <summary>What is installed and what can be, as the host reports it.
    /// Null when there is no host to ask.</summary>
    public static string? ExtensionsList()
    {
        return _api is null ? null : Settle(Call(_api->ExtensionsList));
    }

    /// <summary>
    /// Starts an install and returns immediately. It runs a driver installer,
    /// so it cannot hold the UI thread; the result arrives as an
    /// extension_install event. False when there was no host to start it, and
    /// therefore no event to wait for.
    /// </summary>
    public static bool ExtensionsInstall(string id)
    {
        if (!Attached)
        {
            return false;
        }
        var bytes = System.Text.Encoding.UTF8.GetBytes(id + "\0");
        fixed (byte* p = bytes)
        {
            _api->ExtensionsInstall(p);
        }
        return true;
    }

    /// <summary>
    /// The directory the UI may keep its own state file in. Not
    /// %LOCALAPPDATA%: under the service the host is SYSTEM, and a file written
    /// to the service account's profile is invisible to whoever uses the
    /// machine. Empty when the host could not answer.
    ///
    /// The one call that does not go through Settle, and so the one that cannot
    /// declare the bridge lost. A host that answers "" here is saying it has no
    /// directory to offer, not that it has stopped answering, and the caller
    /// already treats an empty path as "keep the state in memory".
    /// </summary>
    public static string UiStateDir()
    {
        var answer = _api is null ? "" : Call(_api->UiStateDir);

        // A host that is shutting down, or whose call threw, answers every
        // function with a JSON error object, not a path. This one skips Settle,
        // so that object used to reach Path.Combine as a directory name and
        // File.Copy then threw NotSupportedException out of the SettingsSession
        // constructor, which left the window on "Connecting" for good. No
        // Windows path starts with a brace.
        return answer.StartsWith('{') ? "" : answer;
    }

    /// <summary>
    /// Whether a device is waiting to pair, how long it will keep waiting, and
    /// how much of the wrong-PIN budget is left. Null when there is no host.
    /// </summary>
    public static string? PairingState()
    {
        return _api is null ? null : Settle(Call(_api->PairingState));
    }

    /// <summary>
    /// Hands a PIN to the device that is waiting. The answer says the PIN was
    /// passed on, not that it was right: the device works that out two round
    /// trips later, and the host says so with a pairing_done or pairing_failed
    /// event.
    /// </summary>
    public static string? PairingSubmitPin(string requestJson)
    {
        return _api is null ? null : Settle(CallWithString(_api->PairingSubmitPin, requestJson));
    }

    /// <summary>Clears the host's remembered wrong PINs. This is local-only.</summary>
    public static string? PairingResetFailures()
    {
        return _api is null ? null : Settle(Call(_api->PairingResetFailures));
    }

    /// <summary>Every device that may connect to this host. Null when there is
    /// no host to ask.</summary>
    public static string? ClientsList()
    {
        return _api is null ? null : Settle(Call(_api->ClientsList));
    }

    /// <summary>Removes a device. Its certificate stops verifying at once.</summary>
    public static string? ClientUnpair(string uuid)
    {
        return _api is null ? null : Settle(CallWithString(_api->ClientUnpair, uuid));
    }

    /// <summary>Turns a device off without forgetting it.</summary>
    public static string? ClientSetEnabled(string requestJson)
    {
        return _api is null ? null : Settle(CallWithString(_api->ClientSetEnabled, requestJson));
    }

    /// <summary>Gives a device a new name, given <c>{ "uuid", "name" }</c>.
    /// The host trims it and refuses one that is empty or too long.</summary>
    public static string? ClientRename(string requestJson)
    {
        return _api is null ? null : Settle(CallWithString(_api->ClientRename, requestJson));
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static string Call(delegate* unmanaged[Cdecl]<byte*> fn)
    {
        byte* s = fn();
        return Consume(s);
    }

    private static string CallWithString(delegate* unmanaged[Cdecl]<byte*, byte*> fn, string argument)
    {
        var bytes = System.Text.Encoding.UTF8.GetBytes(argument + "\0");
        fixed (byte* p = bytes)
        {
            return Consume(fn(p));
        }
    }

    /// <summary>
    /// Reads a host-allocated string and hands it back to the host to free.
    /// Every path out of here frees, which is the whole reason the raw
    /// pointers never escape this class.
    /// </summary>
    private static string Consume(byte* s)
    {
        if (s is null)
        {
            return "";
        }
        try
        {
            return Marshal.PtrToStringUTF8((nint)s) ?? "";
        }
        finally
        {
            _api->StringFree(s);
        }
    }
}
