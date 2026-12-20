using System;
using System.IO;
using System.Text;

class Binary
{
    static int CheckEdges()
    {
        try { new BinaryWriter(new MemoryStream(new byte[8], false)); return 87; }
        catch (ArgumentException) { }
        try { new BinaryReader(null); return 88; } catch (ArgumentNullException) { }
        using (var shortInt = new BinaryReader(new MemoryStream(new byte[] {1, 2})))
        {
            try { shortInt.ReadInt32(); return 89; } catch (EndOfStreamException) { }
            if (shortInt.BaseStream.Position != 2) return 90;
        }
        try
        {
            using (var bad = new BinaryReader(new MemoryStream(new byte[] {128, 128, 128, 128, 128, 0})))
                bad.ReadString();
            return 91;
        }
        catch (FormatException) { }
        using (var m = new MemoryStream())
        {
            using (var w = new BinaryWriter(m, Encoding.UTF8, true))
            {
                w.Write((uint)0x89abcdef);
                w.Write((ulong)0x9876543210abcdef);
                w.Write('λ');
                w.Write("A🙂B".ToCharArray());
                w.Write(new byte[] {5, 6, 7});
            }
            m.Position = 0;
            var r = new BinaryReader(m, Encoding.UTF8, true);
            if (r.ReadUInt32() != 0x89abcdef || r.ReadUInt64() != 0x9876543210abcdef) return 92;
            if (r.PeekChar() != 'λ' || m.Position != 12 || r.ReadChar() != 'λ') return 93;
            if (new string(r.ReadChars(4)) != "A🙂B") return 94;
            byte[] result = {0, 0, 0, 0, 0};
            if (r.Read(result, 1, 4) != 3 || result[0] != 0 || result[1] != 5 || result[3] != 7) return 95;
            r.Close();
            try { r.ReadByte(); return 96; } catch (ObjectDisposedException) { }
        }
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = CheckEdges();
        if (failure != 0) return failure;
        string payload = args[0];
        var codec = new UTF8Encoding(false, true);
        byte[] bytes = codec.GetBytes(payload);
        var stream = new MemoryStream();
        using (var writer = new BinaryWriter(stream, codec, true))
        {
            writer.Write(0x12345678);
            writer.Write((short)-2);
            writer.Write((ushort)65535);
            writer.Write(0x0123456789ABCDEFL);
            writer.Write(true);
            writer.Write(false);
            writer.Write((byte)255);
            writer.Write((sbyte)-128);
            writer.Write(1.5f);
            writer.Write(-2.25);
            writer.Write(payload);
            writer.Write(bytes, 0, bytes.Length);
            writer.Flush();
        }
        byte[] raw = stream.ToArray();
        if (raw[0] != 0x78 || raw[3] != 0x12 || raw[4] != 254 || raw[5] != 255) return 70;
        if (raw[8] != 0xEF || raw[15] != 1 || raw[16] != 1 || raw[17] != 0) return 71;
        if (raw[18] != 255 || raw[19] != 128 || raw[22] != 192 || raw[23] != 63) return 72;
        if (raw[30] != 2 || raw[31] != 192) return 73;
        if (raw[32] != (bytes.Length < 128 ? bytes.Length : (bytes.Length & 127) | 128)) return 74;
        stream.Position = 0;
        using (var reader = new BinaryReader(stream, codec, true))
        {
            GC.Collect();
            if (reader.BaseStream != stream || reader.ReadInt32() != 0x12345678) return 75;
            if (reader.ReadInt16() != -2 || reader.ReadUInt16() != 65535) return 76;
            if (reader.ReadInt64() != 0x0123456789ABCDEFL || !reader.ReadBoolean() || reader.ReadBoolean()) return 77;
            if (reader.ReadByte() != 255 || reader.ReadSByte() != -128) return 78;
            if (reader.ReadSingle() != 1.5f || reader.ReadDouble() != -2.25) return 79;
            if (reader.ReadString() != payload) return 80;
            byte[] tail = reader.ReadBytes(bytes.Length + 5);
            if (tail.Length != bytes.Length || codec.GetString(tail) != payload) return 81;
            try { reader.ReadByte(); return 82; } catch (EndOfStreamException) { }
        }
        if (!stream.CanRead || stream.Position != stream.Length) return 83;
        stream.Position = 0;
        using (var reader = new BinaryReader(stream)) { if (reader.ReadByte() != 0x78) return 84; }
        if (stream.CanRead) return 85;
        try
        {
            using (var truncated = new BinaryReader(new MemoryStream(new byte[] {3, 65})))
                truncated.ReadString();
            return 86;
        }
        catch (EndOfStreamException) { }
        Console.WriteLine("{0} bytes in {1}", bytes.Length, raw.Length);
        return (bytes.Length ^ raw.Length) & 63;
    }
}
