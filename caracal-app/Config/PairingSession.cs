using System.Text.Json.Nodes;
using Caracal.App.Interop;

namespace Caracal.App.Config;

/// <summary>One device that is allowed to connect to this host.</summary>
public sealed record PairedDevice(
    string Name,
    string Uuid,
    string Fingerprint,
    long? PairedAt,
    bool Enabled);

/// <summary>
/// Where a pairing attempt has got to, as far as this window can honestly say.
///
/// The distinction that matters is <see cref="Submitted"/> against
/// <see cref="Paired"/>. Handing over a PIN and the PIN being right are two
/// different events separated by two more round trips with the device, and the
/// host only learns the second one when the device tells it. Reporting the
/// first as success is the lie this enum exists to prevent.
/// </summary>
public enum PairingState
{
    /// <summary>Nobody has asked to pair.</summary>
    NoRequest,

    /// <summary>A device is waiting for its PIN to be typed here.</summary>
    Waiting,

    /// <summary>The PIN is with the device. It has not said yes or no yet.</summary>
    Submitted,

    /// <summary>Done. The device is in the list and can connect.</summary>
    Paired,

    /// <summary>The device rejected the PIN, or walked off after being given one.</summary>
    WrongPin,

    /// <summary>The device stopped waiting before a PIN arrived.</summary>
    TimedOut,

    /// <summary>Too many wrong PINs. Pairing is refused until the window clears.</summary>
    RateLimited,

    /// <summary>The host could not be asked at all.</summary>
    Failed,
}

/// <summary>
/// The pairing half of the UI's contact with the host: what is waiting, handing
/// over a PIN, and the paired-device list.
///
/// Every call here goes straight into the host process. The GameStream pairing
/// handshake itself is untouched; this drives the same nvhttp::accept_pin the
/// paired channel and `Caracal --pair` drive, so a PIN typed in this window and
/// a PIN posted by a remote client are validated and rate limited identically.
/// </summary>
public sealed class PairingSession
{
    public PairingState State { get; private set; } = PairingState.NoRequest;

    /// <summary>Address the waiting device asked from, for the sheet to name.</summary>
    public string Peer { get; private set; } = "";

    /// <summary>Seconds left before the waiting device is given up on.</summary>
    public int ExpiresInSeconds { get; private set; }

    /// <summary>Wrong PINs still allowed before pairing shuts off.</summary>
    public int AttemptsLeft { get; private set; }

    public int AttemptLimit { get; private set; }

    public int LockoutMinutes { get; private set; }

    /// <summary>Seconds until the rate limit clears. Zero unless locked out.</summary>
    public int RetryAfterSeconds { get; private set; }

    /// <summary>Name the last device paired under, for the success line.</summary>
    public string? LastPairedName { get; private set; }

    /// <summary>What went wrong, when something did.</summary>
    public string? LastError { get; private set; }

    /// <summary>Devices allowed to connect, newest read of the host's list.</summary>
    public IReadOnlyList<PairedDevice> Devices { get; private set; } = [];

    public string? DevicesError { get; private set; }

    /// <summary>
    /// Re-reads pairing state from the host. Also sweeps pairing sessions
    /// nobody came back for, which is why the sheet polls it rather than
    /// waiting only on events.
    /// </summary>
    public async Task RefreshAsync()
    {
        string? text;
        try
        {
            text = await Task.Run(HostBridge.PairingState);
        }
        catch (Exception e)
        {
            Fail(e.Message);
            return;
        }

        // No host, no answer, and nothing to parse. Checked before the parse
        // rather than after, because JsonNode.Parse("") throws its way out of
        // this method rather than returning null.
        if (text is null)
        {
            Fail(HostBridge.NotRunning);
            return;
        }

        if (JsonNode.Parse(text) is not JsonObject state)
        {
            Fail("The host did not answer with pairing state.");
            return;
        }

        if (state["error"]?.GetValue<string>() is { Length: > 0 } error)
        {
            Fail(error);
            return;
        }

        AttemptLimit = state["attempt_limit"]?.GetValue<int>() ?? 0;
        AttemptsLeft = state["attempts_left"]?.GetValue<int>() ?? 0;
        LockoutMinutes = state["lockout_minutes"]?.GetValue<int>() ?? 0;
        RetryAfterSeconds = state["retry_after_seconds"]?.GetValue<int>() ?? 0;
        bool lockedOut = state["locked_out"]?.GetValue<bool>() ?? false;
        bool waiting = state["waiting"]?.GetValue<bool>() ?? false;
        Peer = waiting ? state["peer"]?.GetValue<string>() ?? "" : "";
        ExpiresInSeconds = waiting ? state["expires_in_seconds"]?.GetValue<int>() ?? 0 : 0;
        bool pinSubmitted = waiting && (state["pin_submitted"]?.GetValue<bool>() ?? false);

        // A finished attempt stays on screen so its reason can be read. It stops
        // being the truth the moment a device is waiting again, which is not
        // always the same attempt: two requests can overlap, and one of them
        // timing out says nothing about the other. Paired is the exception; it
        // holds until the sheet is opened for a new attempt.
        if (State == PairingState.Paired)
        {
            return;
        }
        if (!waiting && State is PairingState.WrongPin or PairingState.TimedOut)
        {
            return;
        }

        if (lockedOut)
        {
            State = PairingState.RateLimited;
            return;
        }

        LastError = null;
        State = waiting
            ? (pinSubmitted ? PairingState.Submitted : PairingState.Waiting)
            : PairingState.NoRequest;
    }

    /// <summary>
    /// Hands a PIN to the device that is waiting.
    /// </summary>
    /// <param name="pin">Four digits, as the device is showing them.</param>
    /// <param name="name">What to file the device under once it pairs.</param>
    public async Task SubmitAsync(string pin, string name)
    {
        var request = new JsonObject
        {
            ["pin"] = pin,
            ["name"] = string.IsNullOrWhiteSpace(name) ? "Moonlight client" : name.Trim(),
        };

        string? text;
        try
        {
            text = await Task.Run(() => HostBridge.PairingSubmitPin(request.ToJsonString()));
        }
        catch (Exception e)
        {
            Fail(e.Message);
            return;
        }

        if (text is null)
        {
            Fail(HostBridge.NotRunning);
            return;
        }

        if (JsonNode.Parse(text) is not JsonObject reply)
        {
            Fail("The host did not answer.");
            return;
        }

        if (reply["error"]?.GetValue<string>() is { Length: > 0 } bridgeError)
        {
            Fail(bridgeError);
            return;
        }

        int status = reply["status_code"]?.GetValue<int>() ?? 0;
        var body = reply["body"] as JsonObject;
        string? message = body?["error"]?.GetValue<string>();

        switch (status)
        {
            case 200:
                LastError = null;
                State = PairingState.Submitted;
                break;

            case 429:
                LastError = message;
                RetryAfterSeconds = body?["retry_after_seconds"]?.GetValue<int>() ?? RetryAfterSeconds;
                State = PairingState.RateLimited;
                break;

            case 409:
                LastError = message;
                State = PairingState.NoRequest;
                break;

            default:
                LastError = message;
                State = PairingState.WrongPin;
                await RefreshCountersAsync();
                break;
        }
    }

    /// <summary>Clears the host's recent wrong-PIN timestamps.</summary>
    public async Task ResetFailuresAsync()
    {
        string? text;
        try
        {
            text = await Task.Run(HostBridge.PairingResetFailures);
        }
        catch (Exception e)
        {
            Fail(e.Message);
            return;
        }

        if (text is null)
        {
            Fail(HostBridge.NotRunning);
            return;
        }

        if (JsonNode.Parse(text) is not JsonObject state)
        {
            Fail("The host did not answer after resetting the PIN limit.");
            return;
        }

        if (state["error"]?.GetValue<string>() is { Length: > 0 } error)
        {
            Fail(error);
            return;
        }

        State = PairingState.NoRequest;
        LastError = null;
        await RefreshAsync();
    }

    /// <summary>
    /// Folds a host pairing event into the state. Returns true when the sheet
    /// should redraw.
    /// </summary>
    /// <param name="name">The event name the host sent.</param>
    /// <param name="payload">The whole event object.</param>
    public bool OnHostEvent(string name, JsonObject payload)
    {
        switch (name)
        {
            case "pairing_waiting":
                Peer = payload["peer"]?.GetValue<string>() ?? "";
                LastError = null;
                State = PairingState.Waiting;
                return true;

            case "pairing_done":
                LastPairedName = payload["name"]?.GetValue<string>();
                LastError = null;
                State = PairingState.Paired;
                return true;

            case "pairing_failed":
                LastError = payload["reason"]?.GetValue<string>() switch
                {
                    "rate_limited" => "Pairing is switched off until the wait is over.",
                    "abandoned" => "The device gave up after the PIN. That usually means the PIN was wrong.",
                    _ => "The device didn't accept that PIN.",
                };
                State = payload["reason"]?.GetValue<string>() == "rate_limited"
                    ? PairingState.RateLimited
                    : PairingState.WrongPin;
                return true;

            case "pairing_timeout":
                LastError = null;
                State = PairingState.TimedOut;
                return true;

            default:
                return false;
        }
    }

    /// <summary>Clears a finished attempt so the sheet can take another one.</summary>
    public void Reset()
    {
        State = PairingState.NoRequest;
        LastError = null;
        LastPairedName = null;
        Peer = "";
        ExpiresInSeconds = 0;
    }

    // ---- Paired devices ------------------------------------------------------

    /// <summary>Re-reads the paired-device list from the host.</summary>
    public async Task RefreshDevicesAsync()
    {
        string? text;
        try
        {
            text = await Task.Run(HostBridge.ClientsList);
        }
        catch (Exception e)
        {
            DevicesError = e.Message;
            return;
        }

        if (text is null)
        {
            // The list on screen is now a list of what could connect if the
            // host were up, so it is dropped rather than left looking live.
            DevicesError = HostBridge.NotRunning;
            Devices = [];
            return;
        }

        var node = JsonNode.Parse(text);
        if (node is JsonObject failure && failure["error"]?.GetValue<string>() is { Length: > 0 } error)
        {
            DevicesError = error;
            return;
        }

        if (node is not JsonArray array)
        {
            DevicesError = "The host did not answer with a device list.";
            return;
        }

        var devices = new List<PairedDevice>();
        foreach (var entry in array.OfType<JsonObject>())
        {
            devices.Add(new PairedDevice(
                entry["name"]?.GetValue<string>() ?? "Unnamed device",
                entry["uuid"]?.GetValue<string>() ?? "",
                entry["fingerprint"]?.GetValue<string>() ?? "",
                entry["paired_at"] is JsonValue pairedAt && pairedAt.TryGetValue<long>(out var seconds) ? seconds : null,
                entry["enabled"]?.GetValue<bool>() ?? true));
        }

        DevicesError = null;
        Devices = devices;
    }

    /// <summary>Removes a device and re-reads the list.</summary>
    /// <param name="uuid">The device's uuid, from the list.</param>
    public async Task RemoveDeviceAsync(string uuid)
    {
        await RunDeviceCall(() => HostBridge.ClientUnpair(uuid));
    }

    /// <summary>Turns a device off or on without forgetting it.</summary>
    /// <param name="uuid">The device's uuid, from the list.</param>
    /// <param name="enabled">Whether it may connect.</param>
    public async Task SetDeviceEnabledAsync(string uuid, bool enabled)
    {
        var request = new JsonObject { ["uuid"] = uuid, ["enabled"] = enabled };
        await RunDeviceCall(() => HostBridge.ClientSetEnabled(request.ToJsonString()));
    }

    /// <summary>Gives a device a new name. The host trims it, and says why
    /// when it refuses one, in <see cref="DevicesError"/>.</summary>
    /// <param name="uuid">The device's uuid, from the list.</param>
    /// <param name="name">The name to show from now on.</param>
    public async Task RenameDeviceAsync(string uuid, string name)
    {
        var request = new JsonObject { ["uuid"] = uuid, ["name"] = name };
        await RunDeviceCall(() => HostBridge.ClientRename(request.ToJsonString()));
    }

    private async Task RunDeviceCall(Func<string?> call)
    {
        try
        {
            var text = await Task.Run(call);
            if (text is null)
            {
                DevicesError = HostBridge.NotRunning;
                Devices = [];
                return;
            }
            if (JsonNode.Parse(text) is JsonObject reply && reply["error"]?.GetValue<string>() is { Length: > 0 } error)
            {
                DevicesError = error;
            }
        }
        catch (Exception e)
        {
            DevicesError = e.Message;
        }

        await RefreshDevicesAsync();
    }

    // ---- Small pieces --------------------------------------------------------

    /// <summary>
    /// Re-reads only the rate-limit counters, so a rejection can say how many
    /// tries are left without overwriting the state that produced it.
    /// </summary>
    private async Task RefreshCountersAsync()
    {
        try
        {
            var text = await Task.Run(HostBridge.PairingState);
            if (text is null || JsonNode.Parse(text) is not JsonObject state)
            {
                return;
            }
            AttemptsLeft = state["attempts_left"]?.GetValue<int>() ?? AttemptsLeft;
            AttemptLimit = state["attempt_limit"]?.GetValue<int>() ?? AttemptLimit;
            LockoutMinutes = state["lockout_minutes"]?.GetValue<int>() ?? LockoutMinutes;
            RetryAfterSeconds = state["retry_after_seconds"]?.GetValue<int>() ?? RetryAfterSeconds;
            if (state["locked_out"]?.GetValue<bool>() ?? false)
            {
                State = PairingState.RateLimited;
            }
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not re-read the pairing rate limit", e);
        }
    }

    private void Fail(string message)
    {
        LastError = message;
        State = PairingState.Failed;
    }
}
