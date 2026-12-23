using System;
using System.Windows;
using System.Windows.Controls.Primitives;
using System.Windows.Media;
using System.Windows.Media.Animation;

namespace Caracal.App;

/// <summary>
/// A toggle whose template exposes KnobSlide and TrackOn. Initial IsChecked
/// values are rendered by template triggers; only changes made after the
/// control is loaded animate. This distinction matters because settings rows
/// are commonly constructed already checked, before a template namescope
/// exists for a storyboard to target.
/// </summary>
public sealed class AnimatedSwitch : ToggleButton
{
    public static readonly DependencyProperty TravelProperty =
        DependencyProperty.Register(
            nameof(Travel),
            typeof(double),
            typeof(AnimatedSwitch),
            new PropertyMetadata(14d));

    public double Travel
    {
        get => (double)GetValue(TravelProperty);
        set => SetValue(TravelProperty, value);
    }

    public AnimatedSwitch()
    {
        Checked += (_, _) => Animate(checkedState: true);
        Unchecked += (_, _) => Animate(checkedState: false);
    }

    private void Animate(bool checkedState)
    {
        // IsChecked is often assigned before the control enters the visual tree.
        // The property trigger already owns that initial visual state, and there
        // is neither a template instance nor anything useful to animate yet.
        if (!IsLoaded
            || Template.FindName("KnobSlide", this) is not TranslateTransform knob
            || Template.FindName("TrackOn", this) is not UIElement track)
        {
            return;
        }

        // The knob's layout side flips the moment IsChecked changes, so the slide
        // starts one Travel away from its resting place. A toggle that lands while
        // the previous slide is still running has to start from where the knob is
        // drawn now: X is 0 when nothing is animating (FillBehavior.Stop), so the
        // idle case is the plain +/-Travel, and mid-slide the current offset is
        // carried across the flip. A fixed start made a fast double click snap the
        // knob to the far end before sliding back.
        double slid = knob.X;
        bool midSlide = Math.Abs(slid) > 0.01;
        double fromX = slid + (checkedState ? -Travel : Travel);
        double fromOpacity = midSlide ? track.Opacity : (checkedState ? 0 : 1);

        var easing = new CubicEase { EasingMode = EasingMode.EaseInOut };
        knob.BeginAnimation(
            TranslateTransform.XProperty,
            new DoubleAnimation
            {
                From = fromX,
                To = 0,
                Duration = TimeSpan.FromMilliseconds(180),
                EasingFunction = easing,
                FillBehavior = FillBehavior.Stop,
            },
            HandoffBehavior.SnapshotAndReplace);

        track.BeginAnimation(
            OpacityProperty,
            new DoubleAnimation
            {
                From = fromOpacity,
                To = checkedState ? 1 : 0,
                Duration = TimeSpan.FromMilliseconds(checkedState ? 150 : 110),
                FillBehavior = FillBehavior.Stop,
            },
            HandoffBehavior.SnapshotAndReplace);
    }
}
