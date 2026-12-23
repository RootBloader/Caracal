using System.Text.Json;
using System.Text.Json.Nodes;

namespace Caracal.App.Config;

/// <summary>
/// The GET /config wire document, parsed. Field shapes mirror
/// config_schema::schema_json() on the host: range arrays carry null for an
/// open bound, defaults keep their JSON type, and the three flag fields are
/// present only when true (writable is present only when false).
/// </summary>
public sealed class SchemaKey
{
    public required string Name { get; init; }
    public required string Type { get; init; }
    public required string Group { get; init; }
    public required string Effect { get; init; }  // "live" | "next-stream" | "restart"
    public double? Min { get; init; }
    public double? Max { get; init; }
    public IReadOnlyList<string> Values { get; init; } = [];
    public string? EnumSource { get; init; }
    /// <summary>Compile-time default, or null when the host computes it at runtime.</summary>
    public JsonNode? Default { get; init; }
    public bool HasDefault { get; init; }
    public bool Deprecated { get; init; }
    public bool Lockout { get; init; }
    public bool ExecutesCommand { get; init; }
    public bool Writable { get; init; } = true;

    // The paired endpoint marks command-bearing keys non-writable. This app is
    // the host's local UI, so it may edit those keys through the local bridge.
    public bool ReadOnly => !Writable && !ExecutesCommand;
}

public sealed record DisplayChoice(string Id, string FriendlyName, string OutputName);

public sealed class ConfigSnapshot
{
    public required int SchemaVersion { get; init; }
    public required string ConfigVersion { get; init; }
    public required IReadOnlyList<SchemaKey> Keys { get; init; }
    /// <summary>Every key = value line in the file, as raw strings, schema row or not.</summary>
    public required IReadOnlyDictionary<string, string> Values { get; init; }
    public required IReadOnlyList<DisplayChoice> Displays { get; init; }
    public required IReadOnlyList<string> Gamepads { get; init; }

    public static ConfigSnapshot Parse(string json)
    {
        using var doc = JsonDocument.Parse(json);
        var root = doc.RootElement;

        var keys = new List<SchemaKey>();
        foreach (var k in root.GetProperty("keys").EnumerateArray())
        {
            double? min = null, max = null;
            if (k.TryGetProperty("range", out var range))
            {
                var bounds = range.EnumerateArray().ToArray();
                if (bounds.Length == 2)
                {
                    if (bounds[0].ValueKind == JsonValueKind.Number)
                    {
                        min = bounds[0].GetDouble();
                    }
                    if (bounds[1].ValueKind == JsonValueKind.Number)
                    {
                        max = bounds[1].GetDouble();
                    }
                }
            }

            var values = new List<string>();
            if (k.TryGetProperty("values", out var vals))
            {
                values.AddRange(vals.EnumerateArray().Select(v => v.GetString()!));
            }

            bool hasDefault = k.TryGetProperty("default", out var def);
            keys.Add(new SchemaKey
            {
                Name = k.GetProperty("name").GetString()!,
                Type = k.GetProperty("type").GetString()!,
                Group = k.GetProperty("group").GetString()!,
                Effect = k.GetProperty("effect").GetString()!,
                Min = min,
                Max = max,
                Values = values,
                EnumSource = k.TryGetProperty("enum_source", out var src) ? src.GetString() : null,
                Default = hasDefault ? JsonNode.Parse(def.GetRawText()) : null,
                HasDefault = hasDefault,
                Deprecated = k.TryGetProperty("deprecated", out var dep) && dep.GetBoolean(),
                Lockout = k.TryGetProperty("lockout", out var lo) && lo.GetBoolean(),
                ExecutesCommand = k.TryGetProperty("executes_command", out var ec) && ec.GetBoolean(),
                Writable = !k.TryGetProperty("writable", out var wr) || wr.GetBoolean(),
            });
        }

        var rawValues = new Dictionary<string, string>();
        foreach (var prop in root.GetProperty("values").EnumerateObject())
        {
            rawValues[prop.Name] = prop.Value.GetString() ?? "";
        }

        var displays = new List<DisplayChoice>();
        var gamepads = new List<string>();
        if (root.TryGetProperty("enums", out var enums))
        {
            if (enums.TryGetProperty("displays", out var disp))
            {
                foreach (var d in disp.EnumerateArray())
                {
                    displays.Add(new DisplayChoice(
                        d.GetProperty("id").GetString() ?? "",
                        d.GetProperty("friendly_name").GetString() ?? "",
                        d.GetProperty("output_name").GetString() ?? ""));
                }
            }
            if (enums.TryGetProperty("gamepads", out var pads))
            {
                gamepads.AddRange(pads.EnumerateArray().Select(p => p.GetString()!));
            }
        }

        return new ConfigSnapshot
        {
            SchemaVersion = root.GetProperty("schema_version").GetInt32(),
            ConfigVersion = root.GetProperty("config_version").GetString()!,
            Keys = keys,
            Values = rawValues,
            Displays = displays,
            Gamepads = gamepads,
        };
    }

    /// <summary>
    /// Matches the host's to_bool (src/config.cpp): how a raw config-file
    /// string reads as a boolean. The host lowercases the value first, so
    /// "True", "YES" and "On" read as true there and must render as
    /// toggle-on here. No trimming; the host compares the parsed value as
    /// stored.
    /// </summary>
    public static bool RawBool(string raw)
    {
        return raw.ToLowerInvariant() is "true" or "yes" or "enable" or "enabled" or "on" || raw.Contains('1');
    }
}

/// <summary>Outcome of POST /config, one case per host response shape.</summary>
public abstract record PostOutcome
{
    /// <summary>200: the write landed; buckets say when each key takes effect.</summary>
    public sealed record Success(
        string NewConfigVersion,
        IReadOnlyList<string> Applied,
        IReadOnlyList<string> PendingStream,
        IReadOnlyList<string> PendingRestart) : PostOutcome;

    /// <summary>409: someone else wrote first; nothing was written.</summary>
    public sealed record StaleVersion(string CurrentConfigVersion) : PostOutcome;

    /// <summary>400: nothing was written; per-key messages when the host gave them.</summary>
    public sealed record Rejected(IReadOnlyDictionary<string, string> KeyErrors, string? GeneralError) : PostOutcome;

    /// <summary>
    /// No status code at all, because there was no host to send the write to.
    /// Its own case rather than a Rejected carrying a sentence: nothing about
    /// the settings was refused, nothing reached a file, and the row-level error
    /// machinery a rejection drives has nothing to mark.
    /// </summary>
    public sealed record NotAttached : PostOutcome;

    public static PostOutcome Parse(int statusCode, string body)
    {
        using var doc = JsonDocument.Parse(body);
        var root = doc.RootElement;
        switch (statusCode)
        {
            case 200:
                return new Success(
                    root.GetProperty("config_version").GetString()!,
                    ReadList(root, "applied"),
                    ReadList(root, "pending_stream"),
                    ReadList(root, "pending_restart"));
            case 409:
                return new StaleVersion(root.GetProperty("config_version").GetString()!);
            default:
                var keyErrors = new Dictionary<string, string>();
                string? general = null;
                if (root.TryGetProperty("errors", out var errors))
                {
                    foreach (var e in errors.EnumerateArray())
                    {
                        keyErrors[e.GetProperty("key").GetString()!] = e.GetProperty("error").GetString()!;
                    }
                }
                else if (root.TryGetProperty("error", out var err))
                {
                    general = err.GetString();
                }
                return new Rejected(keyErrors, general);
        }
    }

    private static List<string> ReadList(JsonElement root, string name)
    {
        var list = new List<string>();
        if (root.TryGetProperty(name, out var arr))
        {
            list.AddRange(arr.EnumerateArray().Select(e => e.GetString()!));
        }
        return list;
    }
}
