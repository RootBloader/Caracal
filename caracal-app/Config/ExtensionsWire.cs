using System.Text.Json;

namespace Caracal.App.Config;

/// <summary>
/// One row of the host's extension inventory: id, name, install state, and
/// enough per-extension detail (driver version, which Steam device is present,
/// what is blocking an install) to explain it in plain English. Field shapes
/// come straight off extensions::list_json() on the host.
/// </summary>
public sealed record ExtensionStatus(
    string Id,
    string Name,
    string Hint,
    bool Installed,
    bool Installable,
    string? Version,
    string? PackagedVersion,
    bool? VersionCompatible,
    bool? SpeakersPresent,
    bool? MicrophonePresent,
    string? Blocked,
    string? Error);

/// <summary>
/// Result of one install: Ok true only for outcome "ok"; Error carries the
/// host's plain-English reason for "failed" and "refused". ClientFailure covers
/// the case where the request never reached the host at all.
/// </summary>
public sealed record ExtensionInstallResult(bool Ok, string Outcome, int? ExitCode, string? Error)
{
    public static ExtensionInstallResult ClientFailure(string message) => new(false, "not run", null, message);
}

/// <summary>
/// Parsers for what the host says about extensions.
///
/// The app used to get this by starting a second copy of the host executable
/// with --extensions and reading its stdout, and to install by launching an
/// elevated cmd.exe that redirected JSON into a temp file, because an
/// elevation hop has no stdout to inherit. None of that is needed now: the UI
/// is inside the host, so it calls extensions::list_json and extensions::install
/// directly. The JSON is the same, so these parsers are unchanged.
/// </summary>
internal static class ExtensionsWire
{
    public static IReadOnlyList<ExtensionStatus> ParseStatus(string json)
    {
        using var doc = JsonDocument.Parse(json);
        var list = new List<ExtensionStatus>();
        foreach (var e in doc.RootElement.EnumerateArray())
        {
            bool? speakers = null, microphone = null;
            if (e.TryGetProperty("devices", out var devices))
            {
                speakers = devices.TryGetProperty("speakers", out var s) ? s.GetBoolean() : null;
                microphone = devices.TryGetProperty("microphone", out var m) ? m.GetBoolean() : null;
            }
            list.Add(new ExtensionStatus(
                Id: e.GetProperty("id").GetString()!,
                Name: e.GetProperty("name").GetString()!,
                Hint: e.TryGetProperty("hint", out var hint) ? hint.GetString() ?? "" : "",
                Installed: e.TryGetProperty("installed", out var inst) && inst.GetBoolean(),
                Installable: e.TryGetProperty("installable", out var able) && able.GetBoolean(),
                Version: e.TryGetProperty("version", out var v) ? v.GetString() : null,
                PackagedVersion: e.TryGetProperty("packaged_version", out var pv) ? pv.GetString() : null,
                VersionCompatible: e.TryGetProperty("version_compatible", out var vc) ? vc.GetBoolean() : null,
                SpeakersPresent: speakers,
                MicrophonePresent: microphone,
                Blocked: e.TryGetProperty("blocked", out var b) ? b.GetString() : null,
                Error: e.TryGetProperty("error", out var err) ? err.GetString() : null));
        }
        return list;
    }

    public static ExtensionInstallResult ParseInstallResult(string json)
    {
        using var doc = JsonDocument.Parse(json);
        return ParseInstallResult(doc.RootElement);
    }

    public static ExtensionInstallResult ParseInstallResult(JsonElement root)
    {
        return new ExtensionInstallResult(
            Ok: root.TryGetProperty("status", out var status) && status.GetBoolean(),
            Outcome: root.TryGetProperty("outcome", out var outcome) ? outcome.GetString() ?? "failed" : "failed",
            ExitCode: root.TryGetProperty("exit_code", out var ec) ? ec.GetInt32() : null,
            Error: root.TryGetProperty("error", out var err) ? err.GetString() : null);
    }
}
