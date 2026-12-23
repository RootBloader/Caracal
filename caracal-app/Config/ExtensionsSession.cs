using System.Text.Json;
using System.Text.Json.Nodes;
using Caracal.App.Interop;

namespace Caracal.App.Config;

/// <summary>
/// State behind the Extensions panel: the last status listing, which ids are
/// mid-install, and the last install result per id so a failure (including the
/// Steam-absent one) stays on screen until the next successful refresh.
/// UI-free, same split as SettingsSession/SettingsForm.
///
/// An install runs a driver installer, which takes seconds and puts its own
/// windows on screen, so the host runs it on its task pool and answers with an
/// event. That is why BeginInstall starts the work and OnInstallEvent finishes
/// it, rather than one call that waits.
/// </summary>
public sealed class ExtensionsSession
{
    public IReadOnlyList<ExtensionStatus>? Status { get; private set; }

    /// <summary>Set when the host could not produce a listing at all.</summary>
    public string? LoadError { get; private set; }

    public HashSet<string> Installing { get; } = [];

    public Dictionary<string, ExtensionInstallResult> LastInstallResults { get; } = [];

    public async Task RefreshAsync(CancellationToken ct = default)
    {
        try
        {
            var json = await Task.Run(HostBridge.ExtensionsList, ct);
            if (json is null)
            {
                // The panel draws the error row instead of the listing, which
                // is what takes the Install buttons off screen: a button that
                // starts a driver install nothing will run is worse than no
                // button.
                LoadError = HostBridge.NotRunning;
                Status = null;
                return;
            }
            using (var doc = JsonDocument.Parse(json))
            {
                if (doc.RootElement.ValueKind == JsonValueKind.Object
                    && doc.RootElement.TryGetProperty("error", out var error))
                {
                    LoadError = error.GetString() ?? "The host could not list extensions.";
                    return;
                }
            }
            Status = ExtensionsWire.ParseStatus(json);
            LoadError = null;
        }
        catch (Exception e)
        {
            LoadError = e.Message;
        }
    }

    /// <summary>
    /// Asks the host to install one extension. Returns as soon as the request
    /// is in; the answer arrives through OnInstallEvent.
    /// </summary>
    public void BeginInstall(string id)
    {
        // The id came from our own status listing, but it is checked anyway:
        // the host treats ids as hostile input and so does this side. Known ids
        // are lowercase ASCII and underscores, nothing else.
        if (id.Length == 0 || !id.All(c => (c >= 'a' && c <= 'z') || c == '_'))
        {
            LastInstallResults[id] = ExtensionInstallResult.ClientFailure("Refusing to install an unrecognized extension id.");
            return;
        }

        LastInstallResults.Remove(id);
        if (!HostBridge.ExtensionsInstall(id))
        {
            // Not marked as installing. The row would sit on "Installing..."
            // for ever waiting on an extension_install event from a host that
            // never got the request.
            LastInstallResults[id] = ExtensionInstallResult.ClientFailure(HostBridge.NotRunning);
            return;
        }
        Installing.Add(id);
    }

    /// <summary>
    /// Records the outcome the host reported for one install.
    /// </summary>
    /// <returns>True when the event named an install this session started.</returns>
    public bool OnInstallEvent(JsonObject payload)
    {
        var id = payload["id"]?.GetValue<string>();
        if (string.IsNullOrEmpty(id))
        {
            return false;
        }

        Installing.Remove(id);
        try
        {
            var result = payload["result"];
            if (result is null)
            {
                LastInstallResults[id] = ExtensionInstallResult.ClientFailure("The host finished the install without saying what happened.");
            }
            else
            {
                using var doc = JsonDocument.Parse(result.ToJsonString());
                LastInstallResults[id] = ExtensionsWire.ParseInstallResult(doc.RootElement);
            }
        }
        catch (JsonException e)
        {
            LastInstallResults[id] = ExtensionInstallResult.ClientFailure("The host's answer could not be read: " + e.Message);
        }
        return true;
    }
}
