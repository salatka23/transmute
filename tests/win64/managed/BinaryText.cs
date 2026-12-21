using System;
using System.IO;
using System.Text;

// A little-endian record with a signed code, an IEEE-754 value and the
// UTF-8 bytes of a label. Python struct and base64 generated the independent
// stdout and persisted wire values in BinaryText.json.
class BinaryText
{
    static int Bits()
    {
        if (!BitConverter.IsLittleEndian) return 41;
        byte[] raw = { 11, 0x80, 0xff, 0x34, 0x12, 0, 0, 0x80, 0xbf, 12 };
        if (BitConverter.ToInt16(raw, 1) != -128 || BitConverter.ToUInt16(raw, 1) != 65408 ||
            BitConverter.ToChar(raw, 3) != '\u1234' || BitConverter.ToUInt32(raw, 5) != 0xbf800000 ||
            BitConverter.ToSingle(raw, 5) != -1.0f || BitConverter.ToBoolean(raw, 5) ||
            !BitConverter.ToBoolean(raw, 8)) return 42;
        if (BitConverter.ToString(raw, 2, 4) != "FF-34-12-00" || BitConverter.ToString(raw, 8) != "BF-0C" ||
            BitConverter.ToString(new byte[0]) != "") return 43;
        long nan = 0x7ff8234519001234L;
        double payload = BitConverter.Int64BitsToDouble(nan);
        if (BitConverter.DoubleToInt64Bits(payload) != nan ||
            BitConverter.DoubleToInt64Bits(BitConverter.ToDouble(BitConverter.GetBytes(payload), 0)) != nan)
            return 44;
        if (BitConverter.DoubleToInt64Bits(-0.0) != long.MinValue ||
            BitConverter.ToString(BitConverter.GetBytes(-0.0f)) != "00-00-00-80" ||
            BitConverter.ToString(BitConverter.GetBytes(0x0123456789abcdefUL)) != "EF-CD-AB-89-67-45-23-01")
            return 45;
        if (BitConverter.ToString(BitConverter.GetBytes(true)) != "01" ||
            BitConverter.ToString(BitConverter.GetBytes('Ω')) != "A9-03" ||
            BitConverter.ToUInt64(BitConverter.GetBytes(ulong.MaxValue), 0) != ulong.MaxValue) return 46;
        try { BitConverter.ToInt16(raw, raw.Length); return 47; } catch (ArgumentOutOfRangeException) { }
        try { BitConverter.ToInt32(raw, 8); return 48; } catch (ArgumentException) { }
        try { BitConverter.ToString(null); return 49; } catch (ArgumentNullException) { }
        float minusZero = BitConverter.Int32BitsToSingle(Int32.MinValue);
        if (BitConverter.SingleToInt32Bits(minusZero) != Int32.MinValue) return 50;
        if (BitConverter.SingleToInt32Bits(BitConverter.Int32BitsToSingle(0x7fc04567)) != 0x7fc04567 ||
            BitConverter.SingleToInt32Bits(BitConverter.Int32BitsToSingle(1)) != 1) return 62;
        long infinity = 0x7ff0000000000000L;
        if (BitConverter.DoubleToInt64Bits(BitConverter.Int64BitsToDouble(infinity)) != infinity)
            return 63;
        return 0;
    }

    static int Base64()
    {
        byte[] data = new byte[58];
        for (int i = 0; i < data.Length; ++i) data[i] = (byte)i;
        string wrapped = Convert.ToBase64String(data, Base64FormattingOptions.InsertLineBreaks);
        if (wrapped.Length != 82 || wrapped.Substring(76) != "\r\nOQ==" ||
            Convert.ToBase64String(data, 0, 57, Base64FormattingOptions.InsertLineBreaks).Length != 76) return 51;
        if (Convert.ToBase64String(new byte[] { 0xfb, 0xff, 0xff }) != "+///") return 52;
        if (Convert.FromBase64String("  \t\r\n").Length != 0 ||
            Convert.FromBase64String(" / w \t=\n=")[0] != 255) return 53;
        char[] chars = new char[85];
        chars[1] = '!';
        int count = Convert.ToBase64CharArray(data, 0, 58, chars, 2, Base64FormattingOptions.InsertLineBreaks);
        if (count != 82 || chars[1] != '!' || new string(chars, 2, count) != wrapped) return 54;
        byte[] restored = Convert.FromBase64CharArray(chars, 2, count);
        if (BitConverter.ToString(restored) != BitConverter.ToString(data)) return 55;
        string[] invalid = { "A", "A===", "====", "=abc", "ab=Z", "AB==AAAA", "AAAA\u00a0", "012_" };
        foreach (var s in invalid)
            try { Convert.FromBase64String(s); return 56; } catch (FormatException) { }
        try { Convert.ToBase64String(data, -1, 0); return 57; } catch (ArgumentOutOfRangeException) { }
        try { Convert.ToBase64String(data, (Base64FormattingOptions)2); return 58; }
        catch (ArgumentException) { }
        try { Convert.ToBase64CharArray(data, 1, 2, chars, 82); return 59; }
        catch (ArgumentOutOfRangeException) { }
        return 0;
    }

    static int Matrix(int seed)
    {
        // Check every residual length, 76-column break, all byte lanes
        // and all possible nonzero offsets in the first machine word.
        byte[] source = new byte[128];
        for (int i = 0; i < source.Length; ++i) source[i] = (byte)(seed + i * 73);
        for (int start = 1; start <= 8; ++start)
        {
            ulong expected = 0;
            for (int j = 0; j < 8; ++j) expected |= (ulong)source[start + j] << (8 * j);
            if (BitConverter.ToUInt64(source, start) != expected) return 64;
            byte[] written = BitConverter.GetBytes(expected);
            for (int j = 0; j < 8; ++j) if (written[j] != source[start + j]) return 65;
        }
        for (int n = 0; n <= 120; ++n)
        {
            int offset = n % 8;
            string data = Convert.ToBase64String(source, offset, n, Base64FormattingOptions.InsertLineBreaks);
            int digits = (n + 2) / 3 * 4;
            if (data.Length != digits + (digits == 0 ? 0 : (digits - 1) / 76 * 2)) return 66;
            byte[] restored = Convert.FromBase64String(data);
            if (restored.Length != n) return 67;
            for (int j = 0; j < n; ++j) if (restored[j] != source[j + offset]) return 68;
        }
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = Bits();
        if (failure != 0) return failure;
        failure = Base64();
        if (failure != 0) return failure;
        int code = Int32.Parse(args[0]);
        failure = Matrix(code);
        if (failure != 0) return failure;
        double value = code / 8.0;
        byte[] label = Encoding.UTF8.GetBytes(args[1]);
        byte[] record = new byte[12 + label.Length];
        BitConverter.GetBytes(code).CopyTo(record, 0);
        BitConverter.GetBytes(value).CopyTo(record, 4);
        label.CopyTo(record, 12);
        string wire = Convert.ToBase64String(record);
        File.WriteAllText("wire.txt", wire);
        var packet = Convert.FromBase64String(File.ReadAllText("wire.txt"));
        if (BitConverter.ToInt32(packet, 0) != code || BitConverter.ToDouble(packet, 4) != value ||
            Encoding.UTF8.GetString(packet, 12, packet.Length - 12) != args[1]) return 61;
        Console.WriteLine(BitConverter.ToString(packet));
        Console.WriteLine(wire);
        return 0;
    }
}
