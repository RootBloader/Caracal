using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace Caracal.App;

/// <summary>
/// The pieces every section of the page is built from, so the sections read as
/// one page.
/// </summary>
internal static class PageParts
{
    internal static T Res<T>(string key)
    {
        return (T)Application.Current.Resources[key];
    }

    internal static UIElement SectionHeader(string title)
    {
        return new TextBlock
        {
            Text = title.ToUpperInvariant(),
            Style = Res<Style>("SectionHeaderText"),
            Margin = new Thickness(3, 12, 3, 4),
        };
    }

    internal static UIElement Card(IEnumerable<UIElement> rows)
    {
        var stack = new StackPanel();
        bool first = true;
        foreach (var row in rows)
        {
            if (!first)
            {
                stack.Children.Add(Divider());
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

    /// <summary>The line between two rows of a card.</summary>
    internal static UIElement Divider()
    {
        return new Border
        {
            Height = 1,
            Background = Res<SolidColorBrush>("HairlineBrush"),
            Margin = new Thickness(12, 0, 0, 0),
        };
    }

    internal static Border Pill(string text, Color background, Color foreground)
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

    internal static UIElement ErrorRow(string title, string message)
    {
        var panel = new StackPanel { Margin = new Thickness(12, 7, 12, 7) };
        panel.Children.Add(new TextBlock
        {
            Text = title,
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
