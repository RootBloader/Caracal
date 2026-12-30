using System;
using System.Globalization;
using System.Windows;
using System.Windows.Data;
using System.Windows.Media;
using Caracal.Installer.Engine;

namespace Caracal.Installer.UI;

public sealed class BoolToVisibilityConverter : IValueConverter
{
    public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
    {
        bool flag = value is bool b && b;
        if (parameter is string s && s.Equals("invert", StringComparison.OrdinalIgnoreCase))
        {
            flag = !flag;
        }

        return flag ? Visibility.Visible : Visibility.Collapsed;
    }

    public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}

/// <summary>Shows an element only on the named screens, e.g. "Done,Failed".</summary>
public sealed class ScreenVisibilityConverter : IValueConverter
{
    public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
    {
        if (value is not Screen screen || parameter is not string wanted)
        {
            return Visibility.Collapsed;
        }

        foreach (var name in wanted.Split(',', StringSplitOptions.RemoveEmptyEntries))
        {
            if (string.Equals(name.Trim(), screen.ToString(), StringComparison.OrdinalIgnoreCase))
            {
                return Visibility.Visible;
            }
        }

        return Visibility.Collapsed;
    }

    public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}

public sealed class LogLevelBrushConverter : IValueConverter
{
    public object Convert(object value, Type targetType, object parameter, CultureInfo culture) =>
        value is LogLevel level
            ? level switch
            {
                LogLevel.Error => new SolidColorBrush(Color.FromRgb(0xD7, 0x00, 0x15)),
                LogLevel.Warning => new SolidColorBrush(Color.FromRgb(0x8A, 0x61, 0x00)),
                LogLevel.Detail => new SolidColorBrush(Color.FromRgb(0x8A, 0x8A, 0x8E)),
                _ => new SolidColorBrush(Color.FromRgb(0x3A, 0x3A, 0x3C)),
            }
            : Brushes.Gray;

    public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}
