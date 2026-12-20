using System;
using System.IO;
using System.Text;

class Encodings
{
    static bool RoundTrip(Encoding codec, string source, int bytes, int preamble)
    {
        byte[] raw = codec.GetBytes(source);
        if (raw.Length != bytes || codec.GetByteCount(source) != bytes) return false;
        if (codec.GetPreamble().Length != preamble || codec.GetString(raw) != source) return false;
        if (codec.GetCharCount(raw) != source.Length || new string(codec.GetChars(raw)) != source) return false;

        char[] chars = ("[" + source + "]").ToCharArray();
        byte[] destination = new byte[bytes + 3];
        destination[0] = 123;
        destination[bytes+1] = 231;
        if (codec.GetByteCount(chars, 1, source.Length) != bytes) return false;
        if (codec.GetBytes(chars, 1, source.Length, destination, 1) != bytes) return false;
        if (destination[0] != 123 || destination[bytes+1] != 231) return false;
        if (codec.GetString(destination, 1, bytes) != source) return false;
        char[] result = new char[chars.Length];
        if (codec.GetChars(destination, 1, bytes, result, 1) != source.Length) return false;
        return new string(result, 1, source.Length) == source && result[0] == 0;
    }

    static int CheckAdapters()
    {
        const string s = "A🐟λ";
        if (!RoundTrip(Encoding.UTF8, s, 7, 3)) return 70;
        if (!RoundTrip(new UTF8Encoding(), s, 7, 0)) return 71;
        if (!RoundTrip(Encoding.Unicode, s, 8, 2)) return 72;
        if (!RoundTrip(Encoding.BigEndianUnicode, s, 8, 2)) return 73;
        if (!RoundTrip(Encoding.UTF32, s, 12, 4)) return 74;
        if (!RoundTrip(new UTF32Encoding(true, false), s, 12, 0)) return 75;
        if (!RoundTrip(new UnicodeEncoding(false, false, true), s, 8, 0)) return 76;
        if (!RoundTrip(Encoding.ASCII, "Hello", 5, 0)) return 77;
        if (Encoding.ASCII.GetString(Encoding.ASCII.GetBytes("Aλ")) != "A?") return 78;
        if (Encoding.ASCII.GetString(new byte[] {128}) != "?") return 79;
        if (Encoding.UTF8.GetString(Encoding.UTF8.GetPreamble()) != "\uFEFF") return 80;
        if (Encoding.GetEncoding(65001).WebName != "utf-8" || Encoding.GetEncoding("utf-8").CodePage != 65001)
            return 81;
        Encoding strict = new UTF8Encoding(false, true);
        try { strict.GetString(new byte[] {255}); return 82; } catch (DecoderFallbackException) { }
        try { strict.GetBytes(new string((char)0xd800, 1)); return 83; } catch (EncoderFallbackException) { }
        try { strict.GetChars((byte[])null); return 84; } catch (ArgumentNullException) { }
        try { strict.GetString(new byte[1], 0, 3); return 85; } catch (ArgumentOutOfRangeException) { }
        try { strict.GetBytes("test", 0, 4, new byte[2], 0); return 86; } catch (ArgumentException) { }
        // A short destination still receives a complete prefix. It must
        // never receive a truncated UTF-8 sequence or UTF-16 scalar.
        byte[] shortUtf8 = new byte[2];
        try { strict.GetBytes("Aλ", 0, 2, shortUtf8, 0); return 93; } catch (ArgumentException) { }
        if (shortUtf8[0] != 65 || shortUtf8[1] != 0) return 94;
        byte[] shortUtf16 = new byte[5];
        try { Encoding.Unicode.GetBytes("A🙂", 0, 3, shortUtf16, 0); return 95; } catch (ArgumentException) { }
        if (shortUtf16[0] != 65 || shortUtf16[2] != 0 || shortUtf16[3] != 0) return 96;
        if (Encoding.BigEndianUnicode.WebName != "utf-16BE") return 97;
        byte[] replaced = Encoding.UTF8.GetBytes(new string((char)0xd800, 1));
        if (replaced.Length != 3 || Encoding.UTF8.GetString(replaced) != "\uFFFD") return 87;

        const string name = "codec.dat";
        File.WriteAllText(name, s, Encoding.Unicode);
        byte[] little = File.ReadAllBytes(name);
        if (little.Length != 10 || little[0] != 255 || little[1] != 254 ||
            little[2] != 65 || little[3] != 0 || File.ReadAllText(name, Encoding.ASCII) != s) return 88;
        File.WriteAllText(name, s, new UnicodeEncoding(true, false));
        byte[] big = File.ReadAllBytes(name);
        if (big.Length != 8 || big[0] != 0 || big[1] != 65 || File.ReadAllText(name, Encoding.BigEndianUnicode) != s)
            return 89;
        byte[] converted = Encoding.Convert(Encoding.UTF8, Encoding.BigEndianUnicode, Encoding.UTF8.GetBytes(s));
        if (converted.Length != big.Length || Encoding.BigEndianUnicode.GetString(converted) != s) return 90;
        File.Delete(name);
        File.AppendAllText(name, "\0A", Encoding.Unicode);
        File.AppendAllText(name, "\0B", Encoding.Unicode);
        byte[] appended = File.ReadAllBytes(name);
        if (appended.Length != 10 || appended[0] != 255 || appended[1] != 254 ||
            appended[4] != 65 || appended[6] != 0 || appended[7] != 0 || appended[8] != 66) return 91;
        File.Delete(name);
        File.AppendAllText(name, "A", Encoding.UTF8);
        File.AppendAllText(name, "λ", Encoding.UTF8);
        if (File.ReadAllBytes(name).Length != 6 || File.ReadAllText(name) != "Aλ") return 92;
        File.Delete(name);
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = CheckAdapters();
        if (failure != 0) return failure;
        string input = args[0];
        var bytes = Encoding.UTF8.GetBytes(input);
        int weighted = 0;
        for (int i = 0; i < bytes.Length; i++) weighted += (i + 1) * bytes[i];
        Console.WriteLine("{0}:{1}:{2}", input.Length, bytes.Length, weighted);
        return weighted & 63;
    }
}
