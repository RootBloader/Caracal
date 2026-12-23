using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Automation;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Effects;
using System.Windows.Shapes;
using Caracal.App.Config;

namespace Caracal.App;

/// <summary>
/// The Pair a Device sheet: a macOS sheet dropped from under the title bar,
/// not a dialog box dropped in the middle of the screen.
///
/// Built once when the sheet opens and updated in place afterwards. Rebuilding
/// it on every state change would take the caret out of the PIN field while
/// somebody is typing into it, and the whole sheet exists to have four digits
/// typed into it.
/// </summary>
public sealed partial class PairingSheet
{
    private readonly PairingSession _session;
    private readonly Action _close;
    private readonly Func<string, string, Task> _submit;

    private readonly TextBlock _headline;
    private readonly TextBlock _body;
    private readonly TextBlock _hint;
    private readonly TextBox _pinBox;
    private readonly StackPanel _namePanel;
    private readonly TextBox _nameBox;
    private readonly Button _primary;
    private readonly Button _secondary;
    private readonly Ellipse _dot;
    private readonly Border _card;
    private readonly TranslateTransform _slide = new();
    private PairingState? _lastState;

    // \z, not $: $ also matches before a final newline, and a PIN pasted with the
    // line break it was copied with would pass as digits.
    [GeneratedRegex(@"^[0-9]+\z")]
    private static partial Regex DigitsOnly();

    private static T Res<T>(string key)
    {
        return (T)Application.Current.Resources[key];
    }

    public PairingSheet(PairingSession session, Func<string, string, Task> submit, Action close)
    {
        _session = session;
        _submit = submit;
        _close = close;

        _dot = new Ellipse
        {
            Width = 9,
            Height = 9,
            Fill = Res<SolidColorBrush>("Label3Brush"),
            VerticalAlignment = VerticalAlignment.Center,
            Margin = new Thickness(0, 1, 6, 0),
        };

        _headline = new TextBlock
        {
            Text = "Pair a device",
            Style = Res<Style>("HeadlineCompactText"),
        };

        var titleRow = new StackPanel { Orientation = Orientation.Horizontal };
        titleRow.Children.Add(_dot);
        titleRow.Children.Add(_headline);

        _body = new TextBlock
        {
            Style = Res<Style>("SubheadText"),
            TextWrapping = TextWrapping.Wrap,
            Margin = new Thickness(0, 5, 0, 0),
        };

        _secondary = new Button
        {
            Content = "Cancel",
            Style = Res<Style>("SecondaryButton"),
            Margin = new Thickness(0, 0, 6, 0),
        };
        _secondary.Click += (_, _) => _close();

        _primary = new Button
        {
            Content = "Pair",
            Style = Res<Style>("PrimaryButton"),
            Padding = new Thickness(13, 3, 13, 4),
        };
        _primary.Click += (_, _) => Submit();

        _pinBox = new TextBox
        {
            Style = Res<Style>("MacField"),
            FontSize = 20,
            MaxLength = 4,
            Width = 150,
            Padding = new Thickness(7, 5, 7, 6),
            TextAlignment = TextAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Center,
            Margin = new Thickness(0, 10, 0, 0),
        };
        AutomationProperties.SetName(_pinBox, "Pairing PIN");
        _pinBox.PreviewTextInput += (_, e) => e.Handled = !DigitsOnly().IsMatch(e.Text);
        DataObject.AddPastingHandler(_pinBox, OnPinPaste);
        _pinBox.TextChanged += (_, _) => Update();
        _pinBox.KeyDown += (_, e) =>
        {
            if (e.Key == Key.Enter && _primary.IsEnabled)
            {
                Submit();
            }
        };

        _nameBox = new TextBox
        {
            Style = Res<Style>("MacField"),
            TextAlignment = TextAlignment.Left,
            Margin = new Thickness(0, 4, 0, 0),
        };
        AutomationProperties.SetName(_nameBox, "Device name");

        _namePanel = new StackPanel { Margin = new Thickness(0, 9, 0, 0) };
        _namePanel.Children.Add(new TextBlock
        {
            Text = "Name this device (optional)",
            Style = Res<Style>("RowDescText"),
        });
        _namePanel.Children.Add(_nameBox);

        _hint = new TextBlock
        {
            Style = Res<Style>("RowDescText"),
            TextWrapping = TextWrapping.Wrap,
            Margin = new Thickness(0, 8, 0, 0),
        };

        var buttons = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            HorizontalAlignment = HorizontalAlignment.Right,
            Margin = new Thickness(0, 12, 0, 0),
        };
        buttons.Children.Add(_secondary);
        buttons.Children.Add(_primary);

        var stack = new StackPanel();
        stack.Children.Add(titleRow);
        stack.Children.Add(_body);
        stack.Children.Add(_pinBox);
        stack.Children.Add(_namePanel);
        stack.Children.Add(_hint);
        stack.Children.Add(buttons);

        _card = new Border
        {
            Background = Res<SolidColorBrush>("CardBrush"),
            CornerRadius = new CornerRadius(0, 0, 10, 10),
            BorderBrush = Res<SolidColorBrush>("HairlineBrush"),
            BorderThickness = new Thickness(1, 0, 1, 1),
            Padding = new Thickness(17, 14, 17, 14),
            Width = 320,
            HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Top,
            RenderTransform = _slide,
            Effect = new DropShadowEffect
            {
                Direction = 270,
                ShadowDepth = 14,
                BlurRadius = 44,
                Color = Color.FromRgb(0x1E, 0x14, 0x32),
                Opacity = 0.34,
            },
            Child = stack,
        };

        Update();
    }

    /// <summary>The sheet itself, to drop into the window's overlay.</summary>
    public UIElement Root => _card;

    /// <summary>Puts the caret where the four digits go.</summary>
    public void FocusPin()
    {
        _pinBox.Focus();
        _pinBox.CaretIndex = _pinBox.Text.Length;
    }

    /// <summary>
    /// Slides the sheet down from behind the title bar. A sheet that appears
    /// without moving is a dialog box wearing rounded corners.
    /// </summary>
    public void PlayEnter()
    {
        _slide.Y = -320;
        _card.Opacity = 0;
        _slide.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation
        {
            From = -320,
            To = 0,
            Duration = TimeSpan.FromMilliseconds(280),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
        });
        _card.BeginAnimation(UIElement.OpacityProperty, new DoubleAnimation
        {
            From = 0,
            To = 1,
            Duration = TimeSpan.FromMilliseconds(160),
        });
    }

    /// <summary>Slides it back up, then calls <paramref name="done"/>.</summary>
    /// <param name="done">Runs once the sheet is off screen.</param>
    public void PlayExit(Action done)
    {
        var slideUp = new DoubleAnimation
        {
            To = -320,
            Duration = TimeSpan.FromMilliseconds(200),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseIn },
        };
        slideUp.Completed += (_, _) => done();
        _slide.BeginAnimation(TranslateTransform.YProperty, slideUp);
        _card.BeginAnimation(UIElement.OpacityProperty, new DoubleAnimation
        {
            To = 0,
            Duration = TimeSpan.FromMilliseconds(180),
        });
    }

    /// <summary>
    /// Rewrites the copy and the controls for the state the session is in. Every
    /// branch says what happened and what to do about it; none of them claims a
    /// device is paired before the device says so.
    /// </summary>
    public void Update()
    {
        // A rejected attempt clears the field once, on the way in. Clearing it
        // on every poll instead would wipe the digits out from under whoever is
        // typing the next PIN a second later.
        bool entered = _session.State != _lastState;
        _lastState = _session.State;
        if (entered && _session.State is PairingState.WrongPin or PairingState.TimedOut)
        {
            _pinBox.Text = "";
        }

        bool pinShown = _session.State is PairingState.Waiting or PairingState.NoRequest
            or PairingState.WrongPin or PairingState.TimedOut or PairingState.Submitted;
        bool pinUsable = pinShown && _session.State != PairingState.Submitted;
        _pinBox.IsEnabled = pinUsable;
        _pinBox.Visibility = pinShown ? Visibility.Visible : Visibility.Collapsed;
        _nameBox.IsEnabled = pinUsable;
        _namePanel.Visibility = pinShown ? Visibility.Visible : Visibility.Collapsed;
        _secondary.Content = "Cancel";
        _secondary.Visibility = Visibility.Visible;
        _primary.Content = "Pair";
        _primary.Visibility = Visibility.Visible;

        switch (_session.State)
        {
            case PairingState.Waiting:
                Dot("GreenBrush");
                _headline.Text = "A device is waiting";
                _body.Text = _session.Peer.Length > 0
                    ? $"{_session.Peer} is asking to pair. Type the four digits it's showing."
                    : "A device is asking to pair. Type the four digits it's showing.";
                _hint.Text = _session.ExpiresInSeconds > 0
                    ? $"It stops waiting in {Countdown(_session.ExpiresInSeconds)}. {Budget()}"
                    : Budget();
                _primary.IsEnabled = _pinBox.Text.Length == 4;
                break;

            case PairingState.NoRequest:
                Dot("Label3Brush");
                _headline.Text = "Pair a device";
                _body.Text = "Add this PC in Serval first. Serval then shows a four-digit PIN. Type it here.";
                _hint.Text = Budget();
                _primary.IsEnabled = false;
                break;

            case PairingState.Submitted:
                Dot("BlueBrush");
                _headline.Text = "Checking with the device";
                _body.Text = "The PIN is with the device. It checks the PIN itself and answers in a moment.";
                _hint.Text = "";
                _primary.Visibility = Visibility.Collapsed;
                _secondary.Content = "Close";
                break;

            case PairingState.Paired:
                Dot("GreenBrush");
                _headline.Text = "Paired";
                _body.Text = $"{_session.LastPairedName ?? "The device"} can connect to this PC now. It's in Paired Devices on the main window, where you can rename or remove it.";
                _hint.Text = "";
                _primary.Content = "Done";
                _primary.IsEnabled = true;
                _secondary.Visibility = Visibility.Collapsed;
                break;

            case PairingState.WrongPin:
                Dot("RedBrush");
                _headline.Text = "That PIN didn't match";
                _body.Text = _session.LastError ?? "The device didn't accept that PIN.";
                _hint.Text = $"Start pairing again on the device, then type the new PIN. {Budget()}";
                _primary.IsEnabled = false;
                break;

            case PairingState.TimedOut:
                Dot("Label3Brush");
                _headline.Text = "The device stopped waiting";
                _body.Text = "Nobody typed the PIN in time, so the request was dropped. Start pairing again on the device.";
                _hint.Text = Budget();
                _primary.IsEnabled = false;
                break;

            case PairingState.RateLimited:
                Dot("RedBrush");
                _headline.Text = "Pairing is switched off";
                _body.Text = $"{_session.AttemptLimit} wrong PINs inside {_session.LockoutMinutes} minutes, so pairing is refused for now. "
                    + "A four-digit PIN is easy to guess at speed; this is what stops that.";
                _hint.Text = _session.RetryAfterSeconds > 0
                    ? $"Try again in {Countdown(_session.RetryAfterSeconds)}. You can change the limit under Advanced Host Setup, Server."
                    : "Try again shortly.";
                _primary.Content = "Reset";
                _primary.IsEnabled = true;
                _secondary.Content = "Close";
                break;

            default:
                Dot("RedBrush");
                _headline.Text = "Caracal couldn't check pairing";
                _body.Text = _session.LastError ?? "The host gave no reason.";
                _hint.Text = "Close this, then open it again. If it keeps happening, the host log says more.";
                _primary.Visibility = Visibility.Collapsed;
                _secondary.Content = "Close";
                break;
        }
    }

    private void Submit()
    {
        if (_session.State == PairingState.RateLimited)
        {
            _primary.IsEnabled = false;
            _ = ResetFailures();
            return;
        }

        var pin = _pinBox.Text;
        var name = _nameBox.Text;

        if (_session.State == PairingState.Paired)
        {
            _close();
            return;
        }

        if (pin.Length != 4)
        {
            return;
        }

        _primary.IsEnabled = false;
        _ = _submit(pin, name);
    }

    private async Task ResetFailures()
    {
        await _session.ResetFailuresAsync();
        Update();
    }

    private string Budget()
    {
        if (_session.AttemptLimit <= 0)
        {
            return "";
        }
        if (_session.AttemptsLeft >= _session.AttemptLimit)
        {
            return $"{_session.AttemptLimit} wrong PINs inside {_session.LockoutMinutes} minutes switches pairing off.";
        }
        return _session.AttemptsLeft == 1
            ? "One wrong PIN left before pairing switches off."
            : $"{_session.AttemptsLeft} wrong PINs left before pairing switches off.";
    }

    private static string Countdown(int seconds)
    {
        if (seconds < 60)
        {
            return seconds == 1 ? "1 second" : $"{seconds} seconds";
        }
        int minutes = (seconds + 59) / 60;
        return minutes == 1 ? "a minute" : $"{minutes} minutes";
    }

    private void Dot(string brushKey)
    {
        _dot.Fill = Res<SolidColorBrush>(brushKey);
    }

    private void OnPinPaste(object sender, DataObjectPastingEventArgs e)
    {
        var text = e.DataObject.GetData(DataFormats.UnicodeText) as string;
        if (text is null || !DigitsOnly().IsMatch(text))
        {
            e.CancelCommand();
        }
    }
}
