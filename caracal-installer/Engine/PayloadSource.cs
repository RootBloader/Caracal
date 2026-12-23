using System;

namespace Caracal.Installer.Engine;

/// <summary>
/// The payload attached to this setup executable, opened once.
///
/// Opening it reads the zip central directory, which is the only way to know the
/// total uncompressed size, and both the preflight check and the extract step
/// want that number. Doing it once at startup also means a truncated download is
/// reported before the window is up rather than four steps in.
/// </summary>
public static class PayloadSource
{
    private static readonly object Gate = new();
    private static bool _opened;
    private static PayloadArchive? _archive;

    public static PayloadArchive? Current
    {
        get
        {
            lock (Gate)
            {
                if (!_opened)
                {
                    _opened = true;
                    _archive = PayloadArchive.Open(Environment.ProcessPath!);
                }

                return _archive;
            }
        }
    }

    /// <summary>Set when opening the payload threw, so startup can say why.</summary>
    public static string? OpenError { get; private set; }

    public static bool TryOpen(out string? error)
    {
        try
        {
            _ = Current;
            error = null;
            return _archive is not null;
        }
        catch (Exception ex)
        {
            OpenError = ex.Message;
            error = ex.Message;
            return false;
        }
    }
}
