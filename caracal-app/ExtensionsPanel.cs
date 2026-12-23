using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using Caracal.App.Config;

namespace Caracal.App;

/// <summary>
/// Builds the Extensions section: one row per optional host component
/// (vigembus, steam_audio, virtual_display) from `Caracal --extensions
/// status`. Row and card chrome mirrors SettingsForm's so the section reads
/// as part of the same page, not a bolted-on second UI.
/// </summary>
public sealed class ExtensionsPanel(ExtensionsSession session, Action<string> install)
{
    private static T Res<T>(string key)
    {
        return (T)Application.Current.Resources[key];
    }

    public UIElement Build()
    {
        var root = new StackPanel();
        root.Children.Add(SectionHeader("Extensions"));

        if (session.LoadError is { } error)
        {
            root.Children.Add(Card([ErrorRow(error)]));
            return root;
        }

        if (session.Status is null)
        {
            root.Children.Add(Card([LoadingRow()]));
            return root;
        }

        root.Children.Add(Card(session.Status.Select(BuildRow)));
        return root;
    }

    private UIElement BuildRow(ExtensionStatus ext)
    {
        var grid = new Grid { MinHeight = 30, Margin = new Thickness(12, 5, 12, 5) };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

        var left = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 10, 0) };

        var labelLine = new StackPanel { Orientation = Orientation.Horizontal };
        labelLine.Children.Add(new TextBlock { Text = ext.Name, Style = Res<Style>("FactLabelText"), VerticalAlignment = VerticalAlignment.Center });
        labelLine.Children.Add(StatusPill(ext));
        left.Children.Add(labelLine);

        // The why-needed hint, verbatim from the host: it is the single
        // source for this copy, not re-authored client-side.
        if (ext.Hint.Length > 0)
        {
            left.Children.Add(new TextBlock
            {
                Text = ext.Hint,
                Style = Res<Style>("RowDescText"),
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(0, 1, 0, 0),
            });
        }

        var detail = DetailText(ext);
        if (detail is not null)
        {
            // RowDescText, matching the detail line in DevicesPanel. It used to
            // be Label2, which is darker than the RowDescText hint directly
            // above it, so the row ran light then dark on the way down.
            left.Children.Add(new TextBlock
            {
                Text = detail,
                Style = Res<Style>("RowDescText"),
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(0, 2, 0, 0),
            });
        }

        if (ext.Blocked is { Length: > 0 } blocked)
        {
            left.Children.Add(new TextBlock
            {
                Text = blocked,
                FontSize = 9,
                Foreground = Res<SolidColorBrush>("RedBrush"),
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(0, 2, 0, 0),
            });
        }

        if (session.LastInstallResults.TryGetValue(ext.Id, out var lastResult) && !lastResult.Ok)
        {
            left.Children.Add(new TextBlock
            {
                Text = lastResult.Error is { Length: > 0 } err ? err : $"Install {lastResult.Outcome}.",
                FontSize = 9,
                Foreground = Res<SolidColorBrush>("RedBrush"),
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(0, 2, 0, 0),
            });
        }

        Grid.SetColumn(left, 0);
        grid.Children.Add(left);

        var right = new ContentControl
        {
            Content = BuildControl(ext),
            VerticalAlignment = VerticalAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Right,
        };
        Grid.SetColumn(right, 1);
        grid.Children.Add(right);

        return grid;
    }

    /// <summary>
    /// Install button for the two installable components; the virtual
    /// display row gets no button at all, its hint already points at the
    /// Headless toggle instead.
    /// </summary>
    private UIElement? BuildControl(ExtensionStatus ext)
    {
        if (!ext.Installable)
        {
            return null;
        }

        bool installing = session.Installing.Contains(ext.Id);
        var button = new Button
        {
            Content = installing ? "Installing..." : (ext.Installed ? "Reinstall" : "Install"),
            Style = Res<Style>("SecondaryButton"),
            IsEnabled = !installing,
        };
        var id = ext.Id;
        button.Click += (_, _) => install(id);
        return button;
    }

    /// <summary>
    /// The line under the hint, or null when there is nothing left to say. The
    /// pill beside the name already reports installed or not installed, so this
    /// only speaks when it can add something: which of the two Steam devices is
    /// present, or which version is on the machine.
    /// </summary>
    private static string? DetailText(ExtensionStatus ext)
    {
        if (ext.SpeakersPresent is { } speakers && ext.MicrophonePresent is { } mic)
        {
            return $"Speakers {(speakers ? "installed" : "not installed")} · Microphone {(mic ? "installed" : "not installed")}";
        }

        if (!ext.Installed)
        {
            return null;
        }

        if (ext.Version is { Length: > 0 } version)
        {
            var text = $"Installed {version}";
            if (ext.PackagedVersion is { Length: > 0 } packaged && packaged != version)
            {
                text += $" · packaged {packaged}";
            }
            if (ext.VersionCompatible == false)
            {
                text += " · older than Caracal needs";
            }
            return text;
        }

        return null;
    }

    private UIElement StatusPill(ExtensionStatus ext)
    {
        bool ok = ext.Installed && ext.VersionCompatible != false;
        return ok
            ? Pill("installed", Color.FromArgb(0x29, 0x34, 0xC7, 0x59), Color.FromRgb(0x1E, 0x7A, 0x34))
            : Pill("not installed", Color.FromArgb(0x14, 0, 0, 0), Color.FromRgb(0x6E, 0x6E, 0x73));
    }

    private UIElement ErrorRow(string message)
    {
        var panel = new StackPanel { Margin = new Thickness(12, 7, 12, 7) };
        panel.Children.Add(new TextBlock
        {
            Text = "Couldn't read extension status.",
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

    private UIElement LoadingRow()
    {
        return new TextBlock
        {
            Text = "Reading extension status...",
            Style = Res<Style>("RowDescText"),
            Margin = new Thickness(12, 7, 12, 7),
        };
    }

    // ---- Small pieces, matching SettingsForm's ------------------------------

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
