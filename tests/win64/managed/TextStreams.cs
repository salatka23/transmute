using System;
using System.IO;
using System.Text;

class TextStreams
{
    static int ReadLines(StreamReader reader, string first)
    {
        if (reader.EndOfStream || reader.Peek() != 'x' || reader.Peek() != 'x') return 41;
        if (reader.ReadLine() != first || reader.ReadLine() != "") return 42;
        char[] part = new char[8];
        if (reader.ReadBlock(part, 1, 4) != 4 || new string(part, 1, 4) != "βeta") return 43;
        if (reader.Read() != '\r' || reader.ReadLine() != "last") return 44;
        if (reader.ReadToEnd() != "tail" || !reader.EndOfStream) return 45;
        if (reader.ReadLine() != null || reader.Peek() != -1 || reader.Read() != -1) return 46;
        return 0;
    }

    static int RoundTrip(Encoding codec, int prefix, int size)
    {
        var stream = new MemoryStream();
        string fish = Char.ConvertFromUtf32(0x1f41f);
        string first = new string('x', prefix) + fish + new string('z', 124);
        using (var writer = new StreamWriter(stream, codec, 128, true))
        {
            if (writer.BaseStream != stream || writer.Encoding.CodePage != codec.CodePage) return 31;
            writer.Write(new string('x', prefix));
            if (stream.Length != 0) return 32;
            writer.AutoFlush = true;
            writer.Write(fish[0]);
            writer.Write(fish[1]);
            writer.AutoFlush = false;
            writer.NewLine = "\r\n";
            writer.WriteLine(new string('z', 124));
            writer.WriteLine();
            writer.Write("βeta\rlast\ntail");
        }
        // The UTF-8 BOM, 'x' prefix and first byte of the four-byte
        // scalar fill exactly 128 bytes. The next block ends at CR.
        if (!stream.CanRead || !stream.CanWrite) return 33;
        stream.Position = 0;
        var reader = new StreamReader(stream, Encoding.ASCII, true, size, true);
        if (reader.BaseStream != stream || reader.CurrentEncoding.CodePage != 20127) return 34;
        int result = ReadLines(reader, first);
        if (result != 0) return result;
        if (reader.CurrentEncoding.CodePage != codec.CodePage) return 35;
        stream.Position = codec.GetPreamble().Length;
        reader.DiscardBufferedData();
        if (reader.Read() != 'x') return 36;
        int value = reader.Peek();
        stream.Position = stream.Length;
        if (reader.Read() != value) return 37;
        reader.DiscardBufferedData();
        if (!reader.EndOfStream) return 38;
        reader.Close();
        if (!stream.CanRead) return 39;
        return 0;
    }

    static int StringBuffers()
    {
        var b = new StringBuilder("base:");
        var writer = new StringWriter(b);
        writer.NewLine = "|";
        writer.WriteLine(123);
        writer.Write(new char[] { 'x', 'Ω', 'y' }, 1, 2);
        writer.Dispose();
        if (writer.GetStringBuilder() != b || writer.ToString() != "base:123|Ωy") return 61;
        try { writer.Write('!'); return 62; } catch (ObjectDisposedException) { }
        var reader = new StringReader("a\rb\r\n\nΩy");
        if (reader.ReadLine() != "a" || reader.ReadLine() != "b" || reader.ReadLine() != "") return 63;
        char[] chars = new char[4];
        if (reader.Read(chars, 1, 3) != 2 || new string(chars, 1, 2) != "Ωy") return 64;
        if (reader.ReadBlock(chars, 0, 0) != 0 || reader.ReadLine() != null) return 65;
        try { reader.Read(chars, 3, 2); return 66; } catch (ArgumentException) { }
        reader.Dispose();
        try { reader.Read(); return 67; } catch (ObjectDisposedException) { }

        var bytes = new MemoryStream(new byte[] { 0xef, 0xbb, 0xbf, 65 });
        using (var keep = new StreamReader(bytes, new UTF8Encoding(false), false, 128, true))
        {
            if (keep.Read() != 0xfeff || keep.Read() != 'A') return 68;
        }
        bytes.Position = 0;
        using (var strip = new StreamReader(bytes, Encoding.UTF8, false))
            if (strip.ReadToEnd() != "A") return 69;
        return 0;
    }

    static int Main(string[] args)
    {
        int kind = Int32.Parse(args[0]);
        Encoding codec = kind == 8 ? Encoding.UTF8 : kind == 16 ? Encoding.Unicode :
                         kind == 17 ? Encoding.BigEndianUnicode : Encoding.UTF32;
        int result = RoundTrip(codec, kind == 8 ? 124 : 62, kind == 32 ? 129 : 128);
        if (result != 0) return result;

        result = StringBuffers();
        if (result != 0) return result;
        var bad = new MemoryStream(new byte[] { 65, 0xff, 66 });
        using (var reader = new StreamReader(bad, new UTF8Encoding(false, true), false))
        {
            try { reader.ReadToEnd(); return 51; } catch (DecoderFallbackException) { }
        }
        if (bad.CanRead) return 52;
        var trailing = new MemoryStream();
        var strict = new StreamWriter(trailing, new UTF8Encoding(false, true), 128, true);
        strict.Write('\ud800');
        try { strict.Flush(); return 53; } catch (EncoderFallbackException) { }
        if (trailing.Length != 0) return 54;

        using (var writer = File.CreateText("notes.txt"))
        {
            writer.NewLine = "\n";
            writer.WriteLine("kind={0}", kind);
            writer.Write("Ω");
        }
        using (var writer = File.AppendText("notes.txt")) writer.Write("!");
        using (var reader = File.OpenText("notes.txt"))
        {
            if (reader.ReadLine() != "kind=" + kind || reader.ReadToEnd() != "Ω!") return 55;
        }
        Console.WriteLine("{0}:{1}", kind, codec.CodePage);
        return 0;
    }
}
