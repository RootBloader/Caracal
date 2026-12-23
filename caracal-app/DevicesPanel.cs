using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using Caracal.App.Config;

namespace Caracal.App;

/// <summary>
/// Builds the paired-devices rows placed in MainWindow's Pairing card. The card
/// and divider live in XAML because the adjacent Pair action is also owned there.
///
/// This sat behind the Advanced Host Setup toggle, whose subject is the config
/// schema; who is paired with this PC is not a config key and is the question
/// the window opens on.
///
/// One row gives the count and opens the list under it. Each device in the
/// list has its name, which is edited in place, and a cross that removes it.
/// Devices paired with a PIN and devices paired through Jumpstart are one list
/// on the host, so they are one list here. A device turned off from an earlier
/// version of this page, which had a switch per device, gets a Turn On button,
/// since nothing else here could turn it back on.
///
/// The panel is rebuilt on every render, so whether the list is open is kept by
/// MainWindow and handed in.
/// </summary>
public sealed class DevicesPanel(
    PairingSession session,
    bool expanded,
    Action toggleExpanded,
    Action<PairedDevice> remove,
    Action<PairedDevice, string> rename,
    Action<PairedDevice, bool> setEnabled)
{
    /// <summary>The host refuses a longer name. Stopping the field at the same
    /// length means the refusal is never the first the user hears of it.</summary>
    private const int MaxNameLength = 64;

    private static T Res<T>(string key)
    {
        return (T)Application.Current.Resources[key];
    }

    public UIElement Build()
    {
        if (session.DevicesError is { Length: > 0 } error)
        {
            return ErrorRow(error);
        }

        var root = new StackPanel();
        root.Children.Add(SummaryRow());
        if (expanded && session.Devices.Count > 0)
        {
            foreach (var device in session.Devices)
            {
                root.Children.Add(Hairline());
                root.Children.Add(DeviceRow(device));
            }
        }
        return root;
    }

    /// <summary>
    /// The count, and a chevron that turns down while the list is open. With
    /// nothing paired there is no list to open, so the row is plain text.
    /// </summary>
    private UIElement SummaryRow()
    {
        int count = session.Devices.Count;

        var grid = new Grid { MinHeight = 30, Margin = new Thickness(12, 5, 12, 5) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

        var left = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 10, 0) };
        left.Children.Add(new TextBlock
        {
            Text = count == 1 ? "1 Paired Device" : $"{count} Paired Devices",
            Style = Res<Style>("FactLabelText"),
        });
        left.Children.Add(new TextBlock
        {
            Text = count == 0
                ? "Nothing is paired with this PC yet. Add this PC on your Mac, then type the PIN it shows."
                : "Rename or remove the devices that can connect.",
            Style = Res<Style>("RowDescText"),
            TextWrapping = TextWrapping.Wrap,
            Margin = new Thickness(0, 1, 0, 0),
        });
        Grid.SetColumn(left, 0);
        grid.Children.Add(left);

        if (count == 0)
        {
            return grid;
        }

        // Disclosure chevron, drawn rather than typed: the glyph fonts that
        // carry one are not guaranteed present, and a missing-glyph box here
        // would read as a broken row.
        var chevron = new System.Windows.Shapes.Path
        {
            Data = Geometry.Parse("M 0,0 L 5,5.5 L 0,11"),
            Stroke = Res<SolidColorBrush>("Label3Brush"),
            StrokeThickness = 1.6,
            StrokeStartLineCap = PenLineCap.Round,
            StrokeEndLineCap = PenLineCap.Round,
            StrokeLineJoin = PenLineJoin.Round,
            VerticalAlignment = VerticalAlignment.Center,
            Margin = new Thickness(0, 0, 2, 0),
            RenderTransformOrigin = new Point(0.5, 0.5),
            RenderTransform = new RotateTransform(expanded ? 90 : 0),
        };
        Grid.SetColumn(chevron, 1);
        grid.Children.Add(chevron);

        var row = new Button
        {
            Content = grid,
            Style = Res<Style>("DisclosureRow"),
            ToolTip = expanded ? "Hide paired devices" : "Show paired devices",
        };
        row.Click += (_, _) => toggleExpanded();
        return row;
    }

    private UIElement DeviceRow(PairedDevice device)
    {
        var grid = new Grid { MinHeight = 30, Margin = new Thickness(12, 4, 8, 4) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

        var left = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 8, 0) };
        left.Children.Add(NameField(device));
        left.Children.Add(new TextBlock
        {
            Text = Detail(device),
            Style = Res<Style>("RowDescText"),
            TextTrimming = TextTrimming.CharacterEllipsis,
            Margin = new Thickness(0, 1, 0, 0),
        });
        Grid.SetColumn(left, 0);
        grid.Children.Add(left);

        if (!device.Enabled)
        {
            var turnOn = new Button
            {
                Content = "Turn On",
                Style = Res<Style>("SecondaryButton"),
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(0, 0, 6, 0),
            };
            turnOn.Click += (_, _) => setEnabled(device, true);
            Grid.SetColumn(turnOn, 1);
            grid.Children.Add(turnOn);
        }

        var cross = new System.Windows.Shapes.Path
        {
            Data = Geometry.Parse("M 0,0 L 8,8 M 8,0 L 0,8"),
            Stroke = Res<SolidColorBrush>("Label2Brush"),
            StrokeThickness = 1.4,
            StrokeStartLineCap = PenLineCap.Round,
            StrokeEndLineCap = PenLineCap.Round,
        };
        var removeButton = new Button
        {
            Content = cross,
            Style = Res<Style>("IconButton"),
            VerticalAlignment = VerticalAlignment.Center,
            ToolTip = $"Remove {device.Name}",
        };
        removeButton.Click += (_, _) => remove(device);
        Grid.SetColumn(removeButton, 2);
        grid.Children.Add(removeButton);

        return grid;
    }

    /// <summary>
    /// The name, edited where it is shown. Return or leaving the field saves a
    /// changed name, Escape puts the old one back, and an empty one is taken
    /// as a change of mind rather than sent to be refused.
    /// </summary>
    private TextBox NameField(PairedDevice device)
    {
        var field = new TextBox
        {
            Text = device.Name,
            Style = Res<Style>("DeviceNameField"),
            MaxLength = MaxNameLength,
            ToolTip = "Click to rename",
        };
        field.KeyDown += (_, e) =>
        {
            if (e.Key == Key.Enter)
            {
                Keyboard.ClearFocus();
                e.Handled = true;
            }
            else if (e.Key == Key.Escape)
            {
                field.Text = device.Name;
                Keyboard.ClearFocus();
                e.Handled = true;
            }
        };
        field.LostKeyboardFocus += (_, _) =>
        {
            var name = field.Text.Trim();
            if (name.Length == 0 || name == device.Name)
            {
                field.Text = device.Name;
                return;
            }
            rename(device, name);
        };
        return field;
    }

    /// <summary>
    /// The fingerprint is the only thing that tells two devices with the same
    /// name apart, so it is on the row rather than behind anything.
    /// </summary>
    private static string Detail(PairedDevice device)
    {
        var parts = new List<string>();
        if (!device.Enabled)
        {
            parts.Add("Turned off");
        }
        // 253402300799 is 9999-12-31T23:59:59Z, the last second a DateTimeOffset
        // holds. A larger value (a millisecond stamp written by hand) would make
        // FromUnixTimeSeconds throw and the whole device list fail to draw.
        if (device.PairedAt is { } seconds && seconds > 0 && seconds <= 253402300799)
        {
            parts.Add("Paired " + DateTimeOffset.FromUnixTimeSeconds(seconds).LocalDateTime.ToString("d MMM yyyy"));
        }
        if (device.Fingerprint.Length >= 12)
        {
            parts.Add(device.Fingerprint[..12].ToUpperInvariant());
        }
        return parts.Count > 0 ? string.Join(" · ", parts) : "Paired";
    }

    private static UIElement Hairline()
    {
        return new Border
        {
            Height = 1,
            Background = Res<SolidColorBrush>("HairlineBrush"),
            Margin = new Thickness(12, 0, 0, 0),
        };
    }

    private static UIElement ErrorRow(string message)
    {
        var panel = new StackPanel { Margin = new Thickness(12, 7, 12, 7) };
        panel.Children.Add(new TextBlock
        {
            Text = "Couldn't read the device list.",
            Style = Res<Style>("FactLabelText"),
        });
        panel.Children.Add(new TextBlock
        {
            Text = message,
            FontSize = 9,
            Foreground = Res<SolidColorBrush>("RedBrush"),
            TextWrapping = TextWrapping.Wrap,
            Margin = new Thickness(0, 2, 0, 0),
        });
        return panel;
    }

}
