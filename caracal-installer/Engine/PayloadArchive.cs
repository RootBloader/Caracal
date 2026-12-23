using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;

namespace Caracal.Installer.Engine;

/// <summary>
/// The install tree, carried inside the setup executable and unpacked from it.
///
/// The payload is a plain zip appended to the end of the PE image, with a 24
/// byte trailer at the very end of the file naming where it starts. Appending
/// rather than embedding as a managed resource keeps the build step to a
/// concatenation and keeps the 250-odd MB out of MSBuild, which handles a
/// resource that size badly. Trailing data after the last section is inside the
/// Authenticode hash, so the exe must be signed after the payload is appended,
/// which is the same order NSIS required.
///
/// Zip with per-entry deflate, deliberately, and this is the speed story: NSIS
/// packs one solid LZMA stream, which decompresses on exactly one core because
/// entry N's dictionary depends on entry N-1. Per-entry compression has no such
/// dependency, so extraction runs on every core at once. The cost is a larger
/// package, which is the trade being made on purpose.
/// </summary>
public sealed class PayloadArchive : IDisposable
{
    /// <summary>
    /// The trailer's first eight bytes. A setup exe built but not yet packaged
    /// has no payload and no magic, which is reported as "no payload" rather than
    /// as a zip parse failure.
    /// </summary>
    private static ReadOnlySpan<byte> MagicBytes => "CRCLPAY1"u8;

    private readonly string _containerPath;
    private readonly long _offset;
    private readonly long _length;

    private PayloadArchive(string containerPath, long offset, long length, long totalBytes, int entryCount)
    {
        _containerPath = containerPath;
        _offset = offset;
        _length = length;
        TotalUncompressedBytes = totalBytes;
        EntryCount = entryCount;
    }

    /// <summary>Sum of every entry's uncompressed length. The denominator for extraction progress.</summary>
    public long TotalUncompressedBytes { get; }

    public int EntryCount { get; }

    /// <summary>
    /// Finds the payload appended to <paramref name="containerPath"/>, or returns
    /// null if there is none — which is the state of the installer as built
    /// before the packaging step runs, and is worth a clear message rather than
    /// a zip parse error.
    /// </summary>
    public static PayloadArchive? Open(string containerPath)
    {
        using var probe = new FileStream(
            containerPath, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete);

        // Trailer: 8 bytes magic, 8 bytes payload offset, 8 bytes payload length.
        const int trailerSize = 24;
        if (probe.Length < trailerSize)
        {
            return null;
        }

        Span<byte> trailer = stackalloc byte[trailerSize];
        probe.Seek(-trailerSize, SeekOrigin.End);
        probe.ReadExactly(trailer);

        if (!trailer[..8].SequenceEqual(MagicBytes))
        {
            return null;
        }

        long offset = BinaryPrimitives.ReadInt64LittleEndian(trailer[8..16]);
        long length = BinaryPrimitives.ReadInt64LittleEndian(trailer[16..24]);

        if (offset <= 0 || length <= 0 || offset + length > probe.Length - trailerSize)
        {
            throw new InvalidDataException(
                $"The setup payload trailer is not consistent with the file " +
                $"(offset {offset}, length {length}, file {probe.Length}). " +
                "The installer was probably truncated in transit; download it again.");
        }

        // Read the directory once, up front, so the caller knows the total byte
        // count before a single file is written and the bar can be real from the
        // first update instead of jumping when it discovers how much there was.
        long total = 0;
        int count = 0;
        using (var slice = new SubStream(probe, offset, length, ownsInner: false))
        using (var archive = new ZipArchive(slice, ZipArchiveMode.Read, leaveOpen: true))
        {
            foreach (var entry in archive.Entries)
            {
                if (entry.FullName.EndsWith('/'))
                {
                    continue;
                }

                total += entry.Length;
                count++;
            }
        }

        return new PayloadArchive(containerPath, offset, length, total, count);
    }

    /// <summary>
    /// Unpacks every entry into <paramref name="destinationRoot"/>, on as many
    /// threads as the machine has cores.
    ///
    /// Each worker opens its own handle and its own <see cref="ZipArchive"/> over
    /// the same byte range: ZipArchive is not thread-safe and sharing one across
    /// workers is a data race, but nothing stops several read-only readers of the
    /// same immutable bytes. Entries are dealt out largest-first so the long tail
    /// starts early and the workers finish together, rather than one thread being
    /// left with the 160 MB runtime after the others have run out of work.
    /// </summary>
    public async Task ExtractAsync(
        string destinationRoot,
        IProgress<long> bytesWritten,
        CancellationToken cancellationToken)
    {
        List<ZipEntryPlan> plan;
        using (var stream = OpenSlice())
        using (var archive = new ZipArchive(stream, ZipArchiveMode.Read))
        {
            plan = archive.Entries
                .Where(e => !e.FullName.EndsWith('/') && e.Length >= 0)
                .Select(e => new ZipEntryPlan(e.FullName, e.Length))
                .OrderByDescending(e => e.Length)
                .ToList();
        }

        // Every directory made once, on this thread, before any worker writes.
        // Directory.CreateDirectory is safe to race but the races are pure
        // contention, and doing it here means a worker's write can never lose to
        // another worker's half-created parent.
        foreach (var dir in plan
                     .Select(e => Path.GetDirectoryName(ResolveTarget(destinationRoot, e.Name)))
                     .Where(d => !string.IsNullOrEmpty(d))
                     .Distinct(StringComparer.OrdinalIgnoreCase))
        {
            Directory.CreateDirectory(dir!);
        }

        int workers = Math.Clamp(Environment.ProcessorCount, 1, 8);
        long written = 0;
        int next = -1;

        // Progress is reported off a shared counter rather than per worker, and
        // coalesced: a 250 MB payload is tens of thousands of buffer writes and
        // raising an event on each one costs more than the copy does.
        long lastReported = 0;

        var tasks = Enumerable.Range(0, workers).Select(_ => Task.Run(() =>
        {
            using var stream = OpenSlice();
            using var archive = new ZipArchive(stream, ZipArchiveMode.Read);

            // Index the entries this worker's archive instance sees, so a plan
            // item can be resolved without a linear scan per file.
            var byName = new Dictionary<string, ZipArchiveEntry>(StringComparer.Ordinal);
            foreach (var entry in archive.Entries)
            {
                byName[entry.FullName] = entry;
            }

            var buffer = new byte[1 << 20];

            while (true)
            {
                cancellationToken.ThrowIfCancellationRequested();

                int index = Interlocked.Increment(ref next);
                if (index >= plan.Count)
                {
                    return;
                }

                var item = plan[index];
                if (!byName.TryGetValue(item.Name, out var entry))
                {
                    continue;
                }

                string target = ResolveTarget(destinationRoot, item.Name);

                using var source = entry.Open();
                using var destination = new FileStream(
                    target, FileMode.Create, FileAccess.Write, FileShare.None,
                    bufferSize: 1 << 20, FileOptions.SequentialScan);

                int read;
                while ((read = source.Read(buffer, 0, buffer.Length)) > 0)
                {
                    cancellationToken.ThrowIfCancellationRequested();
                    destination.Write(buffer, 0, read);

                    long soFar = Interlocked.Add(ref written, read);

                    // One update per megabyte of progress. Reading lastReported
                    // unsynchronised is fine: a missed update is corrected by the
                    // next one, and the final total is reported unconditionally
                    // by the caller.
                    if (soFar - Interlocked.Read(ref lastReported) >= (1 << 20))
                    {
                        Interlocked.Exchange(ref lastReported, soFar);
                        bytesWritten.Report(soFar);
                    }
                }

                destination.Flush();

                // Zip keeps a DOS timestamp; carrying it over means an upgrade
                // that rewrites an unchanged file does not look modified to
                // anything watching the tree.
                try
                {
                    File.SetLastWriteTimeUtc(target, entry.LastWriteTime.UtcDateTime);
                }
                catch
                {
                    // A timestamp is not worth failing an install over.
                }
            }
        }, cancellationToken)).ToArray();

        await Task.WhenAll(tasks).ConfigureAwait(false);
        bytesWritten.Report(Interlocked.Read(ref written));
    }

    /// <summary>
    /// Zip stores forward slashes. Windows accepts them in most APIs and not in
    /// all of them, so they are normalised once here.
    /// </summary>
    private static string ToNativePath(string entryName) =>
        entryName.Replace('/', Path.DirectorySeparatorChar);

    /// <summary>
    /// Where an entry is written: its name under <paramref name="destinationRoot"/>,
    /// or an <see cref="InvalidDataException"/> when the name would land anywhere
    /// else.
    ///
    /// Path.Combine alone does not keep an entry inside the root. A name such as
    /// "..\..\Windows\x.dll" climbs out of it, and a rooted name such as
    /// "C:\Windows\x.dll" makes Path.Combine throw the root away. The payload is
    /// the installer's own, but this runs elevated and writes files, so it checks
    /// rather than trusts: the resolved path has to sit strictly below the root.
    /// </summary>
    internal static string ResolveTarget(string destinationRoot, string entryName)
    {
        string root = Path.TrimEndingDirectorySeparator(Path.GetFullPath(destinationRoot));
        string target = Path.GetFullPath(Path.Combine(root, ToNativePath(entryName)));

        // A drive root keeps its separator through the trim, so it is not added twice.
        string below = Path.EndsInDirectorySeparator(root) ? root : root + Path.DirectorySeparatorChar;
        if (!target.StartsWith(below, StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidDataException(
                $"The setup payload holds an entry named \"{entryName}\", which would be written " +
                "outside the install directory. The installer is damaged or was tampered with; download it again.");
        }

        return target;
    }

    private SubStream OpenSlice()
    {
        var file = new FileStream(
            _containerPath, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete,
            bufferSize: 1 << 16, FileOptions.RandomAccess);

        return new SubStream(file, _offset, _length, ownsInner: true);
    }

    public void Dispose()
    {
        // Nothing held open between calls: every reader owns its handle.
    }

    private readonly record struct ZipEntryPlan(string Name, long Length);

    /// <summary>
    /// A read-only, seekable window onto part of another stream. ZipArchive
    /// insists on seeking from the end of its stream to find the central
    /// directory, so it cannot be handed the whole exe and told where to start.
    /// </summary>
    private sealed class SubStream : Stream
    {
        private readonly Stream _inner;
        private readonly long _origin;
        private readonly long _length;
        private readonly bool _ownsInner;
        private long _position;

        public SubStream(Stream inner, long origin, long length, bool ownsInner)
        {
            _inner = inner;
            _origin = origin;
            _length = length;
            _ownsInner = ownsInner;
            _inner.Seek(origin, SeekOrigin.Begin);
        }

        public override bool CanRead => true;

        public override bool CanSeek => true;

        public override bool CanWrite => false;

        public override long Length => _length;

        public override long Position
        {
            get => _position;
            set => Seek(value, SeekOrigin.Begin);
        }

        public override int Read(byte[] buffer, int offset, int count)
        {
            long remaining = _length - _position;
            if (remaining <= 0)
            {
                return 0;
            }

            if (count > remaining)
            {
                count = (int)remaining;
            }

            _inner.Seek(_origin + _position, SeekOrigin.Begin);
            int read = _inner.Read(buffer, offset, count);
            _position += read;
            return read;
        }

        public override long Seek(long offset, SeekOrigin origin)
        {
            long target = origin switch
            {
                SeekOrigin.Begin => offset,
                SeekOrigin.Current => _position + offset,
                SeekOrigin.End => _length + offset,
                _ => throw new ArgumentOutOfRangeException(nameof(origin)),
            };

            if (target < 0 || target > _length)
            {
                throw new IOException("Seek outside the payload window.");
            }

            _position = target;
            return _position;
        }

        public override void Flush()
        {
        }

        public override void SetLength(long value) => throw new NotSupportedException();

        public override void Write(byte[] buffer, int offset, int count) =>
            throw new NotSupportedException();

        protected override void Dispose(bool disposing)
        {
            if (disposing && _ownsInner)
            {
                _inner.Dispose();
            }

            base.Dispose(disposing);
        }
    }
}
