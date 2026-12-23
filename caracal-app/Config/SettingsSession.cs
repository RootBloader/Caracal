using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;
using Caracal.App.Interop;

namespace Caracal.App.Config;

/// <summary>
/// The settings state machine behind the form: snapshot, dirty set, the
/// version-token write flow (send dirty keys only, 200 adopts the token and
/// badges from the response buckets, 409 refetches and marks conflicts, 400
/// maps errors onto rows), hazard bookkeeping, and the restart banner.
///
/// It used to reach the host over a loopback TLS socket, pairing with it first
/// as if it were a remote Moonlight client. The UI now runs inside the host, so
/// it calls the host instead. The wire format did not change: the host builds
/// one config document for this UI and for the paired channel, so everything
/// below is the same code doing the same job on the same bytes.
/// </summary>
public sealed class SettingsSession
{
    public enum HostState
    {
        Unknown,
        Ready,

        /// <summary>
        /// The host could not produce its config document. In-process there is
        /// no network to blame: this is the config file or the schema, and the
        /// host says which in LastError.
        /// </summary>
        Failed,

        /// <summary>
        /// There is no host answering. Either this UI came up without one, or
        /// the one it was talking to went away; both arrive as a call that
        /// produced nothing. Kept apart from <see cref="Failed"/> because it is
        /// not a settings problem and there is nothing in the config file to go
        /// and check.
        /// </summary>
        Detached,
    }

    public sealed record Conflict(string? HostRaw, JsonNode? Mine);

    public HostState State { get; private set; } = HostState.Unknown;
    public string? LastError { get; private set; }
    public ConfigSnapshot? Snapshot { get; private set; }
    public AppStore Store { get; } = AppStore.Load();

    /// <summary>Where the host keeps its config, for the status line.</summary>
    public string ConfigPath { get; private set; } = "";

    /// <summary>
    /// Whether the host is streaming, as the host itself reports it. The
    /// stream_state event only fires on a transition, so a stream that started
    /// before this window existed, which is the normal case for a host that
    /// starts at boot, is invisible without asking.
    /// </summary>
    public bool StreamActive { get; private set; }

    /// <summary>Dirty set: key -> value to send (null = remove / reset to default).</summary>
    public Dictionary<string, JsonNode?> Pending { get; } = [];

    /// <summary>Raw host value each pending edit was based on (null = key absent).</summary>
    private readonly Dictionary<string, string?> _baseRaw = [];

    /// <summary>Per-row errors: local validation or the host's rejections.</summary>
    public Dictionary<string, string> RowErrors { get; } = [];

    /// <summary>Rows where the host moved under a pending edit (after a 409).</summary>
    public Dictionary<string, Conflict> Conflicts { get; } = [];

    /// <summary>Badge per key from the last write: "applied", "next stream", "after restart".</summary>
    public Dictionary<string, string> LastWriteBadges { get; } = [];

    public string? GeneralError { get; private set; }

    /// <summary>
    /// The token of the last write this session made. The host raises
    /// config_changed for every accepted write, this UI's included, so this is
    /// how the session tells somebody else's write from the echo of its own.
    /// </summary>
    private string? _lastWrittenVersion;

    // ---- Load and refresh ----------------------------------------------------

    /// <summary>
    /// Reads the config document from the host. Off the UI thread, because
    /// building it enumerates displays, which talks to the display driver.
    /// </summary>
    public async Task RefreshAsync(CancellationToken ct = default)
    {
        string? document;
        JsonObject? status;
        try
        {
            // host_status rides along: it is a pipe round trip as well, and
            // asking for it back on the dispatcher meant two more of those,
            // each able to hold the window for up to 15 seconds when the host
            // is wedged.
            (document, status) = await Task.Run(() =>
            {
                var text = HostBridge.ConfigGet();
                return (text, text is null ? null : ReadHostStatus());
            }, ct);
        }
        catch (Exception e)
        {
            State = HostState.Failed;
            LastError = e.Message;
            return;
        }

        // Null means the call had nowhere to go, which the bridge tells apart
        // from an answer so this does not have to guess from an empty string.
        // The snapshot is left standing: if the host comes back, the form it
        // was rendering is still the truth, and staged edits still apply to it.
        if (document is null)
        {
            State = HostState.Detached;
            LastError = HostBridge.NotRunning;
            return;
        }

        try
        {
            // A bridge call whose body threw answers { "error": "..." } instead
            // of a document, so a host-side failure reads as a sentence rather
            // than as a parse error about a missing field.
            if (JsonNode.Parse(document) is JsonObject probe && probe["error"] is { } hostError && probe["keys"] is null)
            {
                State = HostState.Failed;
                LastError = hostError.GetValue<string>();
                return;
            }
            Snapshot = ConfigSnapshot.Parse(document);
        }
        catch (Exception e) when (e is JsonException or KeyNotFoundException or InvalidOperationException)
        {
            State = HostState.Failed;
            LastError = "The host's configuration document could not be read: " + e.Message;
            return;
        }

        ReadHostFacts(status);
        SettleStoredState(HostStartTime(status));

        State = HostState.Ready;
        LastError = null;
    }

    /// <summary>The host's status object, or null when it cannot be had. Runs on
    /// a pool thread: it is a bridge call.</summary>
    private static JsonObject? ReadHostStatus()
    {
        try
        {
            return HostBridge.HostStatus();
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not read host status", e);
            return null;
        }
    }

    private void ReadHostFacts(JsonObject? status)
    {
        try
        {
            ConfigPath = status?["config_path"]?.GetValue<string>() ?? ConfigPath;
            StreamActive = status?["stream_active"]?.GetValue<bool>() ?? StreamActive;
        }
        catch (Exception e)
        {
            HostBridge.LogException("could not read host status", e);
        }
    }

    /// <summary>
    /// When the host started, from the uptime it reports. This replaces walking
    /// the TCP table to find the listener's process and asking Windows when it
    /// started, which was how the app used to answer "has the restart my banner
    /// is waiting on already happened".
    /// </summary>
    private static DateTimeOffset? HostStartTime(JsonObject? status)
    {
        try
        {
            var seconds = status?["uptime_seconds"]?.GetValue<long>();
            return seconds is null or 0 ? null : DateTimeOffset.UtcNow.AddSeconds(-seconds.Value);
        }
        catch
        {
            return null;
        }
    }

    /// <summary>
    /// Drops banners and revert offers that no longer describe anything: keys
    /// whose restart already happened, and reverts whose value is back where it
    /// started or whose change is live now.
    /// </summary>
    private void SettleStoredState(DateTimeOffset? started)
    {
        bool dirty = false;

        if (Store.PendingRestartKeys.Count > 0 || Store.Reverts.Count > 0)
        {
            DateTimeOffset? latestWrite = Store.RestartPendingSince;
            foreach (var entry in Store.Reverts)
            {
                if (latestWrite is null || entry.WrittenAt > latestWrite)
                {
                    latestWrite = entry.WrittenAt;
                }
            }
            if (started is not null && latestWrite is not null && started > latestWrite)
            {
                // The host came back after those writes, so it is running the
                // new values now: the restart the banner waits on happened, and
                // an endpoint change that needed one has taken effect.
                if (Store.PendingRestartKeys.Count > 0)
                {
                    Store.PendingRestartKeys.Clear();
                    Store.RestartPendingSince = null;
                    dirty = true;
                }
                dirty |= Store.Reverts.RemoveAll(r => r.Class == "endpoint" && r.WrittenAt < started) > 0;
            }
        }

        // A revert whose key already holds the pre-write value has nothing left
        // to undo: someone put the value back by hand, or from another client.
        dirty |= Store.Reverts.RemoveAll(r => string.Equals(FileRaw(r.Key), r.OldRaw, StringComparison.Ordinal)) > 0;

        if (dirty)
        {
            Store.Save();
        }
    }

    /// <summary>
    /// Whether a config_changed event describes somebody else's write. The host
    /// raises one for every accepted write, so this session hears the echo of
    /// its own and must not treat that as news.
    /// </summary>
    public bool IsForeignWrite(string? configVersion)
    {
        return configVersion is null || !string.Equals(configVersion, _lastWrittenVersion, StringComparison.Ordinal);
    }

    // ---- Reading row state ---------------------------------------------------

    public SchemaKey? FindKey(string name)
    {
        return Snapshot?.Keys.FirstOrDefault(k => k.Name == name);
    }

    /// <summary>The raw string the file holds for a key, or null when absent.</summary>
    public string? FileRaw(string key)
    {
        return Snapshot is not null && Snapshot.Values.TryGetValue(key, out var raw) ? raw : null;
    }

    /// <summary>
    /// The value a row shows before local edits: the file's raw string when the
    /// key is present, else the schema default, else null (runtime-computed,
    /// shown as "Automatic").
    /// </summary>
    public string? EffectiveRaw(SchemaKey key)
    {
        var raw = FileRaw(key.Name);
        if (raw is not null)
        {
            return raw;
        }
        return key.HasDefault ? CanonicalRaw(key.Default) : null;
    }

    /// <summary>What the row shows with pending edits applied on top.</summary>
    public string? DisplayRaw(SchemaKey key)
    {
        if (Pending.TryGetValue(key.Name, out var pending))
        {
            return pending is null
                ? (key.HasDefault ? CanonicalRaw(key.Default) : null)
                : CanonicalRaw(pending);
        }
        return EffectiveRaw(key);
    }

    /// <summary>A JSON value flattened to the raw string form merge_config writes.</summary>
    public static string? CanonicalRaw(JsonNode? node)
    {
        if (node is null)
        {
            return null;
        }
        if (node is JsonValue value)
        {
            if (value.TryGetValue<string>(out var s))
            {
                return s;
            }
            if (value.TryGetValue<bool>(out var b))
            {
                return b ? "true" : "false";
            }
            if (value.TryGetValue<double>(out var d))
            {
                return d == Math.Floor(d) && Math.Abs(d) < 1e15
                    ? ((long)d).ToString(CultureInfo.InvariantCulture)
                    : d.ToString(CultureInfo.InvariantCulture);
            }
        }
        return node.ToJsonString();
    }

    // ---- Edits ---------------------------------------------------------------

    /// <summary>
    /// Stages one edit. A value canonically equal to what the row already
    /// shows un-stages it. Nothing is written until Apply.
    /// </summary>
    /// <returns>Whether the dirty set changed. Staging the value a row already
    /// has staged, or un-staging a row that was not staged, changes nothing.</returns>
    public bool Stage(string keyName, JsonNode? value)
    {
        var key = FindKey(keyName);
        if (key is null || key.ReadOnly)
        {
            return false;
        }

        RowErrors.Remove(keyName);
        LastWriteBadges.Remove(keyName);

        var newRaw = value is null ? (key.HasDefault ? CanonicalRaw(key.Default) : null) : CanonicalRaw(value);
        var currentRaw = EffectiveRaw(key);
        bool sameAsCurrent = RawEquals(key, newRaw, currentRaw)
                             && (value is not null || FileRaw(keyName) is null || key.HasDefault);
        if (sameAsCurrent && !Conflicts.ContainsKey(keyName))
        {
            _baseRaw.Remove(keyName);
            return Pending.Remove(keyName);
        }

        bool wasStaged = Pending.TryGetValue(keyName, out var previous);
        if (!wasStaged)
        {
            _baseRaw[keyName] = FileRaw(keyName);
        }
        Pending[keyName] = value;
        return !wasStaged || !string.Equals(CanonicalRaw(previous), CanonicalRaw(value), StringComparison.Ordinal);
    }

    public void Discard()
    {
        Pending.Clear();
        _baseRaw.Clear();
        RowErrors.Clear();
        Conflicts.Clear();
    }

    /// <summary>Numeric-aware comparison so "20" and "20.0" agree.</summary>
    private static bool RawEquals(SchemaKey key, string? a, string? b)
    {
        if (a is null || b is null)
        {
            return a == b;
        }
        // Float, to match NormalizeForPost: a "1,5" that Apply will refuse must
        // not first read as equal to 15 here and quietly un-stage itself.
        if (key.Type is "int" or "double"
            && double.TryParse(a, NumberStyles.Float, CultureInfo.InvariantCulture, out var da)
            && double.TryParse(b, NumberStyles.Float, CultureInfo.InvariantCulture, out var db))
        {
            return da == db;
        }
        if (key.Type == "bool")
        {
            return ConfigSnapshot.RawBool(a) == ConfigSnapshot.RawBool(b);
        }
        return a == b;
    }

    // ---- Effect classes ------------------------------------------------------

    /// <summary>
    /// What a change to this key will do, in the words a row shows. Read
    /// straight off the schema; nothing here is a list the UI maintains.
    /// </summary>
    public static string EffectLabel(SchemaKey key)
    {
        return key.Effect switch
        {
            "live" => "applies right away",
            "next-stream" => "applies to the next stream",
            "restart" => "needs Caracal to restart",
            _ => key.Effect,
        };
    }

    /// <summary>
    /// The plainest true sentence about what applying the dirty set will do.
    /// Shown before the user commits, so a setting that needs a restart cannot
    /// surprise anyone out of a stream they are in the middle of.
    /// </summary>
    public string? PendingEffectSummary()
    {
        if (Snapshot is null || Pending.Count == 0)
        {
            return null;
        }

        int live = 0, nextStream = 0, restart = 0;
        foreach (var keyName in Pending.Keys)
        {
            switch (FindKey(keyName)?.Effect)
            {
                case "live":
                    live++;
                    break;
                case "restart":
                    restart++;
                    break;
                default:
                    nextStream++;
                    break;
            }
        }

        var parts = new List<string>();
        if (live > 0)
        {
            parts.Add(live == 1 ? "1 applies right away" : $"{live} apply right away");
        }
        if (nextStream > 0)
        {
            parts.Add(nextStream == 1 ? "1 waits for the next stream" : $"{nextStream} wait for the next stream");
        }
        if (restart > 0)
        {
            parts.Add(restart == 1 ? "1 needs Caracal to restart" : $"{restart} need Caracal to restart");
        }
        return string.Join(", ", parts) + ".";
    }

    // ---- Apply ---------------------------------------------------------------

    public sealed record ApplyResult(bool Success, bool HadConflicts, string? FailureText);

    /// <summary>
    /// Validate locally, send only dirty keys with the version token, then
    /// follow the host's answer. On a stale token the fresh document is
    /// fetched, unmoved edits re-post automatically, and moved rows become
    /// conflicts for the user to settle. Never merges silently.
    /// </summary>
    /// <summary>
    /// Fire an action key.
    /// </summary>
    /// <remarks>
    /// Actions are commands wearing a setting's clothes: they travel the same
    /// write path as any other key, but the host runs them and persists
    /// nothing. That makes them deliberately unlike everything else in this
    /// class. There is no staging, because there is no value to stage and
    /// nothing to compare against to decide whether it is dirty; there is no
    /// entry in Pending, so Apply and Revert never see one; and a stale version
    /// token cannot conflict with a key that is never written to the file, so
    /// the retry that ApplyAsync does on StaleVersion would be meaningless here.
    ///
    /// It goes out on its own, immediately, and reports what happened.
    /// </remarks>
    public async Task<ApplyResult> InvokeActionAsync(string keyName, CancellationToken ct = default)
    {
        if (Snapshot is null)
        {
            return new ApplyResult(false, false, LastError ?? HostBridge.NotRunning);
        }

        GeneralError = null;
        RowErrors.Remove(keyName);

        var settings = new JsonObject { [keyName] = JsonValue.Create(true) };
        var outcome = await PostAsync(Snapshot.ConfigVersion, settings, ct);
        switch (outcome)
        {
            case PostOutcome.Success:
                // Deliberately no RecordSuccess: that records a written value
                // and a new config version, and an action produced neither. A
                // refresh is still worth it because the action may well have
                // changed what the host reports.
                await RefreshAsync(ct);
                return new ApplyResult(true, false, null);

            case PostOutcome.NotAttached:
                State = HostState.Detached;
                LastError = HostBridge.NotRunning;
                GeneralError = HostBridge.NotRunning;
                return new ApplyResult(false, false, HostBridge.NotRunning);

            case PostOutcome.Rejected rejected:
                GeneralError = rejected.GeneralError;
                foreach (var (k, e) in rejected.KeyErrors)
                {
                    RowErrors[k] = e;
                }
                return new ApplyResult(false, false, rejected.GeneralError);

            default:
                // StaleVersion included: the file did not change, so there is
                // nothing to reconcile and nothing to retry.
                return new ApplyResult(false, false, LastError);
        }
    }

    public async Task<ApplyResult> ApplyAsync(CancellationToken ct = default)
    {
        if (Snapshot is null || Pending.Count == 0)
        {
            return new ApplyResult(false, false, "Nothing to apply");
        }

        GeneralError = null;
        RowErrors.Clear();
        var settings = new JsonObject();
        foreach (var (keyName, value) in Pending)
        {
            var key = FindKey(keyName)!;
            var (node, error) = NormalizeForPost(key, value);
            if (error is not null)
            {
                RowErrors[keyName] = error;
                continue;
            }
            settings[keyName] = node;
        }
        if (RowErrors.Count > 0)
        {
            return new ApplyResult(false, false, null);
        }

        var outcome = await PostAsync(Snapshot.ConfigVersion, settings, ct);
        switch (outcome)
        {
            case PostOutcome.Success success:
                RecordSuccess(success);
                await RefreshAsync(ct);
                return new ApplyResult(true, false, null);

            case PostOutcome.StaleVersion:
            {
                // Someone else wrote first, over the paired channel or by hand.
                // Reload, keep edits whose base value that writer left alone,
                // and turn the rest into conflicts.
                var stale = new Dictionary<string, string?>(_baseRaw);
                await RefreshAsync(ct);
                if (Snapshot is null || State != HostState.Ready)
                {
                    return new ApplyResult(false, false, LastError);
                }
                foreach (var (keyName, based) in stale)
                {
                    if (!Pending.ContainsKey(keyName))
                    {
                        continue;
                    }
                    var hostNow = FileRaw(keyName);
                    if (!string.Equals(hostNow, based, StringComparison.Ordinal))
                    {
                        Conflicts[keyName] = new Conflict(hostNow, Pending[keyName]);
                    }
                }
                if (Conflicts.Count > 0)
                {
                    return new ApplyResult(false, true, null);
                }
                return await ApplyAsync(ct);  // unmoved edits re-post with the fresh token
            }

            case PostOutcome.NotAttached:
                // Nothing was sent, so nothing was lost: the dirty set stays
                // exactly as it was and Apply works again once the host is back.
                State = HostState.Detached;
                LastError = HostBridge.NotRunning;
                GeneralError = HostBridge.NotRunning;
                return new ApplyResult(false, false, HostBridge.NotRunning);

            case PostOutcome.Rejected rejected:
                foreach (var (k, e) in rejected.KeyErrors)
                {
                    RowErrors[k] = e;
                }
                GeneralError = rejected.GeneralError;
                return new ApplyResult(false, false, rejected.GeneralError);

            default:
                return new ApplyResult(false, false, "Unexpected host response");
        }
    }

    /// <summary>
    /// One write, off the UI thread.
    ///
    /// There is no ambiguous outcome any more. The old socket could drop
    /// mid-request and leave nobody knowing whether the file had been written,
    /// which is why the app used to record a revert entry speculatively and
    /// clean it up on the next refresh. A direct call either returns the host's
    /// answer or throws, so the bookkeeping below runs only on a real success.
    /// </summary>
    private async Task<PostOutcome> PostAsync(string token, JsonObject settings, CancellationToken ct)
    {
        var request = new JsonObject
        {
            ["config_version"] = token,
            ["settings"] = settings,
        };
        var requestJson = request.ToJsonString();

        string? reply;
        try
        {
            reply = await Task.Run(() => HostBridge.ConfigPost(requestJson), ct);
        }
        catch (Exception e)
        {
            return new PostOutcome.Rejected(new Dictionary<string, string>(), "The host could not be asked to save this: " + e.Message);
        }

        // Nothing came back because there was nobody to answer. This is the
        // path that used to hand "" to JsonNode.Parse and report a host that
        // was not running as "The input does not contain any JSON tokens".
        if (reply is null)
        {
            return new PostOutcome.NotAttached();
        }

        try
        {
            if (JsonNode.Parse(reply) is not JsonObject envelope)
            {
                return new PostOutcome.Rejected(new Dictionary<string, string>(), "The host's answer could not be read.");
            }
            if (envelope["status_code"] is null)
            {
                var text = envelope["error"]?.GetValue<string>() ?? "The host's answer could not be read.";
                return new PostOutcome.Rejected(new Dictionary<string, string>(), text);
            }
            int status = envelope["status_code"]!.GetValue<int>();
            var body = envelope["body"]?.ToJsonString() ?? "{}";
            return PostOutcome.Parse(status, body);
        }
        catch (Exception e) when (e is JsonException or InvalidOperationException or FormatException)
        {
            return new PostOutcome.Rejected(new Dictionary<string, string>(), "The host's answer could not be read: " + e.Message);
        }
    }

    private void RecordSuccess(PostOutcome.Success success)
    {
        _lastWrittenVersion = success.NewConfigVersion;

        foreach (var k in success.Applied)
        {
            LastWriteBadges[k] = "applied";
        }
        foreach (var k in success.PendingStream)
        {
            LastWriteBadges[k] = "next stream";
        }
        foreach (var k in success.PendingRestart)
        {
            LastWriteBadges[k] = "after restart";
            Store.PendingRestartKeys.Add(k);
        }
        if (success.PendingRestart.Count > 0)
        {
            Store.RestartPendingSince = DateTimeOffset.UtcNow;
        }

        // Hazard writes leave a revert behind before the dirty set is cleared.
        RecordPendingReverts();
        Store.Save();

        Pending.Clear();
        _baseRaw.Clear();
        Conflicts.Clear();
    }

    /// <summary>
    /// Stores a revert entry for every endpoint or identity hazard key that was
    /// just written, so there is a way back from a change that locks clients out.
    /// </summary>
    private void RecordPendingReverts()
    {
        foreach (var keyName in Pending.Keys)
        {
            var key = FindKey(keyName);
            if (key is null || !key.Lockout)
            {
                continue;
            }
            if (RowCatalog.IsEndpointMover(keyName) || RowCatalog.IsIdentityPath(keyName))
            {
                Store.Reverts.RemoveAll(r => r.Key == keyName);
                Store.Reverts.Add(new RevertEntry
                {
                    Key = keyName,
                    OldRaw = _baseRaw.GetValueOrDefault(keyName),
                    WrittenAt = DateTimeOffset.UtcNow,
                    Class = RowCatalog.IsEndpointMover(keyName) ? "endpoint" : "identity",
                });
            }
        }
    }

    /// <summary>
    /// Writes the stored pre-write value of one hazard key back. Behind the
    /// standing "Revert network change" action.
    /// </summary>
    public async Task<ApplyResult> RevertAsync(RevertEntry entry, CancellationToken ct = default)
    {
        if (Snapshot is null)
        {
            return new ApplyResult(false, false, "The host has not answered yet");
        }
        var settings = new JsonObject
        {
            [entry.Key] = entry.OldRaw is null ? null : JsonValue.Create(entry.OldRaw),
        };
        var outcome = await PostAsync(Snapshot.ConfigVersion, settings, ct);
        if (outcome is PostOutcome.Success success)
        {
            _lastWrittenVersion = success.NewConfigVersion;
            Store.Reverts.RemoveAll(r => r.Key == entry.Key);
            Store.Save();
            await RefreshAsync(ct);
            return new ApplyResult(true, false, null);
        }
        if (outcome is PostOutcome.NotAttached)
        {
            State = HostState.Detached;
            LastError = HostBridge.NotRunning;
            return new ApplyResult(false, false, HostBridge.NotRunning);
        }
        if (outcome is PostOutcome.StaleVersion)
        {
            await RefreshAsync(ct);

            // Only worth another go if the refetch actually produced a token to
            // retry against. Recursing into a detached host would spin.
            if (State != HostState.Ready)
            {
                return new ApplyResult(false, false, LastError);
            }
            return await RevertAsync(entry, ct);
        }
        var rejected = (PostOutcome.Rejected)outcome;
        return new ApplyResult(false, false, rejected.GeneralError ?? string.Join("; ", rejected.KeyErrors.Values));
    }

    // ---- Value shaping -------------------------------------------------------

    /// <summary>
    /// Turns a staged value into what the host gets: numbers parsed and
    /// range-checked, editors parsed from text, and a value equal to the
    /// schema default sent as null so the key leaves the file.
    /// </summary>
    private static (JsonNode? Node, string? Error) NormalizeForPost(SchemaKey key, JsonNode? value)
    {
        if (value is null)
        {
            return (null, null);
        }

        JsonNode? node = value;
        switch (key.Type)
        {
            case "int":
            case "double":
            {
                var text = CanonicalRaw(value) ?? "";
                // Float, not Any: Any allows thousands separators, and with the
                // invariant culture a European "59,94" reads as 5994 without a word.
                // It still accepts "NaN", "Infinity" and "1e999", and a non-finite
                // double cannot be written as JSON: ToJsonString throws, and Apply
                // then did nothing at all and said nothing.
                if (!double.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out var number)
                    || !double.IsFinite(number)
                    || (key.Type == "int" && number != Math.Floor(number)))
                {
                    return (null, key.Type == "int" ? "expected an integer" : "expected a number");
                }
                if (key.Min is not null && number < key.Min)
                {
                    return (null, $"value must be at least {key.Min.Value.ToString(CultureInfo.InvariantCulture)}");
                }
                if (key.Max is not null && number > key.Max)
                {
                    return (null, $"value must be at most {key.Max.Value.ToString(CultureInfo.InvariantCulture)}");
                }
                node = key.Type == "int" ? JsonValue.Create((long)number) : JsonValue.Create(number);
                break;
            }
            case "int_map":
            {
                if (value is not JsonArray)
                {
                    var parts = (CanonicalRaw(value) ?? "").Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
                    var array = new JsonArray();
                    foreach (var part in parts)
                    {
                        if (!long.TryParse(part, out var n))
                        {
                            return (null, "expected integers separated by commas, an even number of them");
                        }
                        array.Add(JsonValue.Create(n));
                    }
                    if (array.Count % 2 != 0)
                    {
                        return (null, "expected integers separated by commas, an even number of them");
                    }
                    node = array;
                }
                break;
            }
            case "json":
            {
                if (value is JsonValue jv && jv.TryGetValue<string>(out var text))
                {
                    try
                    {
                        node = JsonNode.Parse(text);
                    }
                    catch (JsonException)
                    {
                        return (null, "not valid JSON");
                    }
                }
                break;
            }
        }

        // Reset-to-default writes null, removing the key from the file.
        if (key.HasDefault && string.Equals(CanonicalRaw(node), CanonicalRaw(key.Default), StringComparison.Ordinal))
        {
            return (null, null);
        }
        return (node, null);
    }

    // ---- Banner text ---------------------------------------------------------

    public string? RestartBanner()
    {
        var n = Store.PendingRestartKeys.Count;
        if (n == 0)
        {
            return null;
        }
        return n == 1
            ? "1 change takes effect when Caracal restarts."
            : $"{n} changes take effect when Caracal restarts.";
    }
}
