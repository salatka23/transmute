using System;
using System.IO;

class Streams
{
    static int CheckFixedBuffer()
    {
        byte[] backing = {99, 1, 2, 3, 4, 88};
        var slice = new MemoryStream(backing, 1, 4, true, true);
        if (slice.Length != 4 || slice.Position != 0 || slice.Capacity != 4) return 70;
        if (slice.GetBuffer() != backing || slice.ReadByte() != 1) return 71;
        // Seek includes the array origin, but Position is slice-relative.
        if (slice.Seek(1, SeekOrigin.Begin) != 2 || slice.Position != 1) return 88;
        slice.WriteByte(9);
        if (backing[2] != 9 || slice.Position != 2) return 72;
        slice.Seek(-1, SeekOrigin.End);
        if (slice.ReadByte() != 4 || slice.ReadByte() != -1) return 73;
        try { slice.WriteByte(8); return 74; } catch (NotSupportedException) { }
        try { slice.Seek(-5, SeekOrigin.End); return 75; } catch (IOException) { }
        slice.SetLength(2);
        if (slice.Length != 2 || slice.Position != 2) return 76;
        slice.SetLength(4);
        if (backing[3] != 0 || backing[4] != 0 || backing[5] != 88) return 77;
        slice.Dispose();
        if (slice.CanRead || slice.CanWrite || slice.CanSeek || slice.ToArray().Length != 4) return 78;
        if (slice.GetBuffer() != backing) return 89;
        try { slice.ReadByte(); return 79; } catch (ObjectDisposedException) { }
        using (var readOnly = new MemoryStream(backing, false))
        {
            if (!readOnly.CanRead || readOnly.CanWrite) return 80;
            try { readOnly.GetBuffer(); return 81; } catch (UnauthorizedAccessException) { }
            try { readOnly.WriteByte(2); return 82; } catch (NotSupportedException) { }
            try { readOnly.Read(new byte[2], 1, 2); return 83; } catch (ArgumentException) { }
        }
        using (var grow = new MemoryStream(1))
        {
            grow.Position = 4;
            grow.Write(new byte[0], 0, 0);
            if (grow.Length != 4 || grow.Capacity != 256) return 90;
            grow.Seek(0, SeekOrigin.Begin);
            grow.CopyTo(grow);
            if (grow.Length != 8 || grow.Position != 8) return 91;
            grow.Capacity = 8;
            try { grow.Capacity = 7; return 92; } catch (ArgumentOutOfRangeException) { }
        }
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = CheckFixedBuffer();
        if (failure != 0) return failure;
        int n = int.Parse(args[0]);
        using (var source = new MemoryStream(2))
        {
            for (int i = 0; i < n; ++i) source.WriteByte((byte)(i * 13 + 7));
            source.Position = n + 4;
            source.Write(new byte[] {1, 2, 3, 4}, 1, 2);
            if (source.Length != n + 6 || source.Capacity < source.Length) return 84;
            byte[] copy = source.ToArray();
            if (copy[n] != 0 || copy[n+3] != 0 || copy[n+4] != 2 || copy[n+5] != 3) return 85;
            copy[n+4] = 255;
            source.Seek(-2, SeekOrigin.Current);
            if (source.ReadByte() != 2) return 86;
            source.Position = 0;
            using (var target = new MemoryStream())
            {
                source.CopyTo(target);
                GC.Collect();
                if (target.Position != source.Length || source.Position != source.Length) return 87;
                int total = 0, count = 0;
                target.Position = 0;
                byte[] buffer = new byte[11];
                int read;
                while ((read = target.Read(buffer, 1, 9)) != 0)
                    for (int i = 1; i <= read; ++i) total += ++count * buffer[i];
                Console.WriteLine("{0}:{1}", count, total);
                return total & 63;
            }
        }
    }
}
