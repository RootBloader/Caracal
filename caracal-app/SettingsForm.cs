using System.Text.Json.Nodes;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;
using Caracal.App.Config;
using Caracal.App.Interop;

namespace Caracal.App;

/// <summary>
/// Builds the settings page from the config document: the nine-row simple set,
/// then the advanced sections when the footer toggle is on. Pure construction;
/// state lives in SettingsSession and edits flow back through the callbacks.
/// </summary>
public sealed class SettingsForm(
    SettingsSession session,
    bool advancedOpen,
    ISet<string> expandedEncoderSections,
    Action<string, JsonNode?> stageAndRender,
    Action<string, JsonNode?> stageQuiet,
    Action<string, bool> resolveConflict,
    Action<string> invokeAction,
    Action<string> toggleEncoderSection)
{
    private ConfigSnapshot Snapshot => session.Snapshot!;

    private static T Res<T>(string key)
    {
        return (T)Application.Current.Resources[key];
    }

    /// <summary>True when the host streams virtual displays (the Headless state).</summary>
    public bool HeadlessOn
    {
        get
        {
            var key = session.FindKey("virtual_display_mode");
            if (key is null)
            {
                return false;
            }
            return session.DisplayRaw(key) is "per_client" or "shared";
        }
    }

    public UIElement Build()
    {
        var root = new StackPanel();

        root.Children.Add(BuildSimpleCard());

        if (advancedOpen)
        {
            foreach (var (group, keys) in GroupsInOrder())
            {
                var rows = keys.Where(ShouldRender).ToList();
                if (rows.Count == 0)
                {
                    continue;
                }
                if (IsEncoderGroup(group))
                {
                    var expanded = expandedEncoderSections.Contains(group);
                    root.Children.Add(ExpandableSectionHeader(
                        group,
                        RowCatalog.SectionTitle(group),
                        expanded));
                    if (!expanded)
                    {
                        continue;
                    }
                }
                else
                {
                    root.Children.Add(SectionHeader(RowCatalog.SectionTitle(group)));
                }
                root.Children.Add(Card(rows.Select(BuildSchemaRow)));
            }
        }

        return root;
    }

    private bool ShouldRender(SchemaKey key)
    {
        if (RowCatalog.SimpleSet.Contains(key.Name))
        {
            return false;  // already on the simple page
        }
        if (key.Deprecated)
        {
            // Hidden unless the file still carries it; then read-only below.
            return session.FileRaw(key.Name) is not null;
        }
        return true;
    }

    private IEnumerable<(string Group, List<SchemaKey> Keys)> GroupsInOrder()
    {
        var byGroup = new Dictionary<string, List<SchemaKey>>();
        var serveOrder = new List<string>();
        foreach (var key in Snapshot.Keys)
        {
            if (!byGroup.TryGetValue(key.Group, out var list))
            {
                list = [];
                byGroup[key.Group] = list;
                serveOrder.Add(key.Group);
            }
            list.Add(key);
        }

        var known = new HashSet<string>();
        foreach (var (group, _) in RowCatalog.Sections)
        {
            known.Add(group);
            if (byGroup.TryGetValue(group, out var list))
            {
                yield return (group, list);
            }
        }
        // A group this build does not know appends at the end in serve order,
        // so a new host group appears without a client release.
        foreach (var group in serveOrder.Where(g => !known.Contains(g)))
        {
            yield return (group, byGroup[group]);
        }
    }

    // ---- Simple page ---------------------------------------------------------

    private UIElement BuildSimpleCard()
    {
        var rows = new List<UIElement>();
        foreach (var keyName in RowCatalog.SimpleSet)
        {
            var key = session.FindKey(keyName);
            if (key is null)
            {
                continue;  // rows come from keys[] only
            }
            rows.Add(keyName == "virtual_display_mode" ? BuildHeadlessRow(key) : BuildSchemaRow(key));
        }
        return Card(rows);
    }

    private UIElement BuildHeadlessRow(SchemaKey key)
    {
        var on = HeadlessOn;
        var toggle = new AnimatedSwitch { Style = Res<Style>("MacSwitch"), IsChecked = on };
        toggle.Click += (_, _) => stageAndRender(key.Name, JsonValue.Create(toggle.IsChecked == true ? "per_client" : "disabled"));
        return Row(key, RowCatalog.RowLabel(key.Name),
            descOverride: on ? RowCatalog.HeadlessOnCopy : RowCatalog.HeadlessOffCopy,
            control: toggle);
    }

    // ---- Rows ----------------------------------------------------------------

    private UIElement BuildSchemaRow(SchemaKey key)
    {
        // Advanced rows used to be labelled with their raw config-file key, on
        // the theory that somebody in Advanced is looking for that name. It
        // meant the same setting read as "dd_hdr_option" here and "HDR" on the
        // simple page, and it left the two front ends showing different words
        // for one row. Every row now takes its title from the catalog.
        string label = RowCatalog.RowLabel(key.Name);
        string? descOverride = null;
        bool disabled = false;

        if (key.Name == "output_name" && HeadlessOn)
        {
            disabled = true;
            descOverride = RowCatalog.OutputNameDisabledCopy;
        }

        UIElement control;
        if (key.ReadOnly || key.Deprecated)
        {
            control = ReadOnlyValue(key);
        }
        else
        {
            control = key.Type switch
            {
                "action" => ActionControl(key),
                "bool" => BoolControl(key),
                "enum" => EnumControl(key),
                "enum_dynamic" => DynamicEnumControl(key),
                "int_map" or "json" => EditorControl(key),
                _ => FieldControl(key),  // int, double, string, path, string_list
            };
        }
        if (disabled && control is FrameworkElement fe)
        {
            fe.IsEnabled = false;
        }

        return Row(key, label, descOverride, control);
    }

    private UIElement Row(SchemaKey key, string label, string? descOverride, UIElement control)
    {
        // The margin is part of the rendered row height. The old 44-DIP minimum
        // plus 8 DIPs above and below made each one-line setting consume at
        // least 60 DIPs; this compact baseline totals 40.
        var grid = new Grid { MinHeight = 30, Margin = new Thickness(12, 5, 12, 5) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

        var left = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 10, 0) };

        var labelLine = new StackPanel { Orientation = Orientation.Horizontal };
        labelLine.Children.Add(new TextBlock { Text = label, Style = Res<Style>("FactLabelText"), VerticalAlignment = VerticalAlignment.Center });

        // Effect badge: live keys carry none, next-stream and restart say when.
        var effectBadge = RowCatalog.EffectBadge(key.Effect);
        if (effectBadge is not null)
        {
            labelLine.Children.Add(Pill(effectBadge, Color.FromArgb(0x14, 0, 0, 0), Color.FromRgb(0x6E, 0x6E, 0x73)));
        }
        if (!key.Writable && !key.ExecutesCommand)
        {
            labelLine.Children.Add(Pill("Host only", Color.FromArgb(0x14, 0, 0, 0), Color.FromRgb(0x6E, 0x6E, 0x73)));
        }
        if (key.Deprecated)
        {
            labelLine.Children.Add(Pill("Deprecated", Color.FromArgb(0x14, 0, 0, 0), Color.FromRgb(0x6E, 0x6E, 0x73)));
        }
        if (session.LastWriteBadges.TryGetValue(key.Name, out var writeBadge))
        {
            labelLine.Children.Add(writeBadge == "applied"
                ? Pill("applied", Color.FromArgb(0x29, 0x34, 0xC7, 0x59), Color.FromRgb(0x1E, 0x7A, 0x34))
                : Pill(writeBadge, Color.FromArgb(0x29, 0xFE, 0xBC, 0x2E), Color.FromRgb(0x7A, 0x5B, 0x00)));
        }
        left.Children.Add(labelLine);

        var desc = descOverride ?? RowCatalog.Copy.GetValueOrDefault(key.Name);
        if (desc is not null)
        {
            left.Children.Add(new TextBlock
            {
                Text = desc,
                Style = Res<Style>("RowDescText"),
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(0, 1, 0, 0),
            });
        }

        if (session.RowErrors.TryGetValue(key.Name, out var error))
        {
            left.Children.Add(new TextBlock
            {
                Text = error,
                FontSize = 9,
                Foreground = Res<SolidColorBrush>("RedBrush"),
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(0, 2, 0, 0),
            });
        }

        if (session.Conflicts.TryGetValue(key.Name, out var conflict))
        {
            left.Children.Add(ConflictPanel(key, conflict));
        }

        Grid.SetColumn(left, 0);
        grid.Children.Add(left);

        var right = new ContentControl
        {
            Content = control,
            VerticalAlignment = VerticalAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Right,
        };
        Grid.SetColumn(right, 1);
        grid.Children.Add(right);

        return grid;
    }

    private UIElement ConflictPanel(SchemaKey key, SettingsSession.Conflict conflict)
    {
        var panel = new StackPanel { Margin = new Thickness(0, 3, 0, 0) };
        var hostText = conflict.HostRaw ?? "(not set)";
        var mineText = SettingsSession.CanonicalRaw(conflict.Mine) ?? "(reset to default)";
        panel.Children.Add(new TextBlock
        {
            Text = $"Another client changed this while you were editing. Host now has {hostText}; you entered {mineText}.",
            FontSize = 9,
            Foreground = Res<SolidColorBrush>("RedBrush"),
            TextWrapping = TextWrapping.Wrap,
        });
        var buttons = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 3, 0, 0) };
        var keepMine = new Button { Content = "Keep mine", Style = Res<Style>("SecondaryButton"), Margin = new Thickness(0, 0, 7, 0) };
        keepMine.Click += (_, _) => resolveConflict(key.Name, true);
        var takeHost = new Button { Content = "Take the host's", Style = Res<Style>("SecondaryButton") };
        takeHost.Click += (_, _) => resolveConflict(key.Name, false);
        buttons.Children.Add(keepMine);
        buttons.Children.Add(takeHost);
        panel.Children.Add(buttons);
        return panel;
    }

    // ---- Controls ------------------------------------------------------------

    /// <summary>
    /// An action key: a command, drawn as the button it is.
    /// </summary>
    /// <remarks>
    /// Every other control here stages a value and waits for Apply, because
    /// every other key holds one. This one has nothing to hold, so it fires
    /// when pressed and is never dirty, never pending, and never part of Apply
    /// or Revert. It is disabled while the bridge is down for the same reason
    /// the rest of the form is: there is nothing to send it to.
    /// </remarks>
    private UIElement ActionControl(SchemaKey key)
    {
        var button = new Button
        {
            Content = RowCatalog.ActionVerb(key.Name),
            Style = Res<Style>("SecondaryButton"),
            IsEnabled = HostBridge.Attached,
        };
        button.Click += (_, _) => invokeAction(key.Name);
        return button;
    }

    private UIElement BoolControl(SchemaKey key)
    {
        var raw = session.DisplayRaw(key);
        var toggle = new AnimatedSwitch
        {
            Style = Res<Style>("MacSwitch"),
            IsChecked = raw is not null && ConfigSnapshot.RawBool(raw),
        };
        // The clicked control already owns its new visual state. Rebuilding the
        // whole form here recreated every switch and replayed each checked-state
        // animation, even though only this value changed.
        toggle.Click += (_, _) => stageQuiet(key.Name, JsonValue.Create(toggle.IsChecked == true));
        return toggle;
    }

    private UIElement FieldControl(SchemaKey key)
    {
        var raw = session.DisplayRaw(key);
        var box = new TextBox
        {
            Style = Res<Style>("MacField"),
            Text = raw ?? "",
            MaxWidth = 170,
        };
        if (key.Type is "string" or "path" or "string_list")
        {
            box.MinWidth = 100;
            box.TextAlignment = TextAlignment.Left;
        }
        void Commit()
        {
            stageQuiet(key.Name, box.Text.Length == 0 ? null : JsonValue.Create(box.Text));
        }
        box.LostKeyboardFocus += (_, _) => Commit();
        box.KeyDown += (_, e) =>
        {
            if (e.Key == Key.Enter)
            {
                Commit();
                Keyboard.ClearFocus();
            }
        };

        if (key.HasDefault)
        {
            return box;
        }
        // Runtime-computed default: an empty field reads "Automatic", never a
        // fabricated value (design rendering rules).
        var hint = new TextBlock
        {
            Text = "Automatic",
            FontSize = 10.5,
            Foreground = Res<SolidColorBrush>("Label3Brush"),
            Margin = new Thickness(0, 0, 7, 0),
            VerticalAlignment = VerticalAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Right,
            IsHitTestVisible = false,
            Visibility = box.Text.Length == 0 ? Visibility.Visible : Visibility.Collapsed,
        };
        var host = new Grid();
        host.Children.Add(box);
        host.Children.Add(hint);
        box.TextChanged += (_, _) =>
            hint.Visibility = box.Text.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
        return host;
    }

    private UIElement EditorControl(SchemaKey key)
    {
        var raw = session.DisplayRaw(key);
        var box = new TextBox
        {
            Style = Res<Style>("MacField"),
            Text = raw ?? "",
            MinWidth = 160,
            MaxWidth = 200,
            TextAlignment = TextAlignment.Left,
            TextWrapping = TextWrapping.Wrap,
            FontFamily = new FontFamily("Cascadia Mono, Consolas"),
            FontSize = 9,
        };
        if (key.Type == "json")
        {
            box.AcceptsReturn = true;
            box.MaxHeight = 120;
            box.VerticalScrollBarVisibility = ScrollBarVisibility.Auto;
        }
        box.LostKeyboardFocus += (_, _) =>
            stageQuiet(key.Name, box.Text.Length == 0 ? null : JsonValue.Create(box.Text));
        return box;
    }

    private UIElement EnumControl(SchemaKey key)
    {
        var needsAutomatic = !key.HasDefault;
        int optionCount = key.Values.Count + (needsAutomatic ? 1 : 0);
        return optionCount <= 3 ? Segmented(key) : PopupMenu(key, key.Values, needsAutomatic);
    }

    private UIElement DynamicEnumControl(SchemaKey key)
    {
        // Options come from the live enumeration in the GET document.
        if (key.EnumSource == "displays")
        {
            // Not ToDictionary: it throws on a repeated id, and one repeat in the
            // host's display list (two entries with an empty id when the driver
            // gives no device path) would take the whole Advanced page down with it.
            var labels = new Dictionary<string, string>();
            foreach (var d in Snapshot.Displays)
            {
                labels[d.Id] = $"{d.FriendlyName} ({d.OutputName})";
            }
            var options = Snapshot.Displays.Select(d => d.Id).Distinct().ToList();
            return PopupMenu(key, options, needsAutomatic: true, labels);
        }
        return PopupMenu(key, Snapshot.Gamepads, needsAutomatic: !key.HasDefault);
    }

    private UIElement Segmented(SchemaKey key)
    {
        var current = session.DisplayRaw(key);
        var host = new Border
        {
            CornerRadius = new CornerRadius(6),
            Background = new SolidColorBrush(Color.FromArgb(0x29, 0x78, 0x78, 0x80)),
        };
        var panel = new StackPanel { Orientation = Orientation.Horizontal };
        foreach (var value in key.Values)
        {
            var segment = new ToggleButton
            {
                Style = Res<Style>("SegmentButton"),
                Content = value,
                IsChecked = value == current,
            };
            segment.Click += (_, _) => stageAndRender(key.Name, JsonValue.Create(value));
            panel.Children.Add(segment);
        }
        host.Child = panel;
        return host;
    }

    private UIElement PopupMenu(SchemaKey key, IReadOnlyList<string> options, bool needsAutomatic, Dictionary<string, string>? labels = null)
    {
        var combo = new ComboBox { Style = Res<Style>("MacPopup"), MinWidth = 90 };
        var current = session.DisplayRaw(key);

        if (needsAutomatic)
        {
            combo.Items.Add(new ComboBoxItem { Content = "Automatic", Tag = (string?)null });
        }
        foreach (var option in options)
        {
            combo.Items.Add(new ComboBoxItem { Content = labels?.GetValueOrDefault(option) ?? option, Tag = option });
        }
        // A hand-edited value outside the served set still renders honestly.
        if (current is not null && current.Length > 0 && !options.Contains(current))
        {
            combo.Items.Add(new ComboBoxItem { Content = current, Tag = current });
        }

        var match = combo.Items.Cast<ComboBoxItem>().FirstOrDefault(i => (string?)i.Tag == (current is { Length: > 0 } ? current : null));
        combo.SelectedItem = match ?? (needsAutomatic ? combo.Items[0] : null);

        combo.SelectionChanged += (_, _) =>
        {
            if (combo.SelectedItem is ComboBoxItem item)
            {
                stageAndRender(key.Name, item.Tag is string s ? JsonValue.Create(s) : null);
            }
        };
        return combo;
    }

    private UIElement ReadOnlyValue(SchemaKey key)
    {
        var raw = session.FileRaw(key.Name) ?? (key.HasDefault ? SettingsSession.CanonicalRaw(key.Default) : null);
        return new TextBlock
        {
            Text = raw is { Length: > 0 } ? raw : "(not set)",
            Style = Res<Style>("FactValueText"),
            MaxWidth = 185,
            TextTrimming = TextTrimming.CharacterEllipsis,
            Opacity = 0.7,
            VerticalAlignment = VerticalAlignment.Center,
        };
    }

    // ---- Small pieces --------------------------------------------------------

    private static bool IsEncoderGroup(string group)
    {
        return group is "encoder" or "encoder_nvenc" or "encoder_qsv" or "encoder_amd";
    }

    private UIElement ExpandableSectionHeader(string group, string title, bool expanded)
    {
        var grid = new Grid
        {
            Margin = new Thickness(3, 12, 3, 4),
        };
        grid.ColumnDefinitions.Add(new ColumnDefinition());
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

        grid.Children.Add(new TextBlock
        {
            Text = title.ToUpperInvariant(),
            Style = Res<Style>("SectionHeaderText"),
            VerticalAlignment = VerticalAlignment.Center,
        });

        var button = new Button
        {
            Content = expanded ? "Collapse" : "Expand",
            Style = Res<Style>("PrimaryButton"),
            HorizontalAlignment = HorizontalAlignment.Right,
            VerticalAlignment = VerticalAlignment.Center,
        };
        button.Click += (_, _) => toggleEncoderSection(group);
        Grid.SetColumn(button, 1);
        grid.Children.Add(button);

        return grid;
    }

    private static UIElement SectionHeader(string title)
    {
        return new TextBlock
        {
            Text = title.ToUpperInvariant(),
            Style = Res<Style>("SectionHeaderText"),
            Margin = new Thickness(3, 12, 3, 4),
        };
    }

    private static UIElement Card(IEnumerable<UIElement> rows)
    {
        var stack = new StackPanel();
        bool first = true;
        foreach (var row in rows)
        {
            if (!first)
            {
                stack.Children.Add(new Border
                {
                    Height = 1,
                    Background = Res<SolidColorBrush>("HairlineBrush"),
                    Margin = new Thickness(12, 0, 0, 0),
                });
            }
            first = false;
            stack.Children.Add(row);
        }
        return new Border
        {
            Background = Res<SolidColorBrush>("CardBrush"),
            CornerRadius = new CornerRadius(10),
            BorderBrush = new SolidColorBrush(Color.FromArgb(0x1A, 0, 0, 0)),
            BorderThickness = new Thickness(1),
            Child = stack,
        };
    }

    private static Border Pill(string text, Color background, Color foreground)
    {
        return new Border
        {
            Background = new SolidColorBrush(background),
            CornerRadius = new CornerRadius(5),
            Padding = new Thickness(4, 1, 4, 1),
            Margin = new Thickness(5, 0, 0, 0),
            VerticalAlignment = VerticalAlignment.Center,
            Child = new TextBlock
            {
                Text = text,
                FontSize = 8.5,
                FontWeight = FontWeights.SemiBold,
                Foreground = new SolidColorBrush(foreground),
            },
        };
    }

}
