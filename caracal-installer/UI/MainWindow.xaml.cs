using System.Collections.Specialized;
using System.ComponentModel;
using System.Windows;
using System.Windows.Input;

namespace Caracal.Installer.UI;

public partial class MainWindow : Window
{
    private readonly InstallViewModel _model;

    public MainWindow(InstallViewModel model)
    {
        _model = model;
        DataContext = model;
        InitializeComponent();

        // Follow the tail as lines arrive, which is what makes the log pane
        // useful during a long step rather than only after one.
        model.Log.CollectionChanged += OnLogChanged;
    }

    private void OnLogChanged(object? sender, NotifyCollectionChangedEventArgs e)
    {
        if (e.Action == NotifyCollectionChangedAction.Add)
        {
            Dispatcher.BeginInvoke(() => LogScroller.ScrollToEnd());
        }
    }

    private async void OnPrimary(object sender, RoutedEventArgs e)
    {
        switch (_model.Screen)
        {
            case Screen.Ready:
                PrimaryButton.IsEnabled = false;
                await _model.RunAsync();
                PrimaryButton.IsEnabled = true;
                break;

            case Screen.Running:
                _model.Cancel();
                break;

            default:
                Close();
                break;
        }
    }

    private void OnCancel(object sender, RoutedEventArgs e) => Close();

    /// <summary>
    /// Drags the window by its titlebar. WindowStyle=None removed the OS caption,
    /// so this is the only way the window can be moved.
    /// </summary>
    private void Titlebar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ButtonState != MouseButtonState.Pressed)
        {
            return;
        }

        try
        {
            DragMove();
        }
        catch (InvalidOperationException)
        {
            // DragMove throws if the button was already released by the time the
            // event was handled. Nothing to do; the drag simply did not start.
        }
    }

    /// <summary>
    /// Close through the same path as the Cancel button, so a run in progress is
    /// still turned into a cancel by <see cref="OnClosing"/> rather than tearing
    /// the machine in half.
    /// </summary>
    private void CloseLight_Click(object sender, RoutedEventArgs e) => Close();

    private void MinimizeLight_Click(object sender, RoutedEventArgs e) =>
        WindowState = WindowState.Minimized;

    protected override void OnClosing(CancelEventArgs e)
    {
        // Closing the window mid-run would leave the machine between two states
        // with nothing watching. The close is refused and turned into a cancel,
        // which unwinds through the engine and reports where it stopped.
        if (_model.Screen == Screen.Running)
        {
            e.Cancel = true;
            _model.Cancel();
            return;
        }

        base.OnClosing(e);
    }
}
