using System;
using System.IO;
using System.Text;

class FileStreams
{
    const string Temp = "data Ω.bin";
    const string Report = "stream.txt";

    static int Validate()
    {
        File.Delete(Temp);
        try { File.OpenRead(Temp); return 70; } catch (FileNotFoundException) { }
        try { File.Open(null, FileMode.Create); return 71; } catch (ArgumentNullException) { }
        try { File.Open("", FileMode.Create); return 72; } catch (ArgumentException) { }
        try { File.Open(Temp, FileMode.Create, FileAccess.Read); return 73; } catch (ArgumentException) { }
        try { File.Open(Temp, FileMode.Append, FileAccess.ReadWrite); return 74; } catch (ArgumentException) { }
        try { new FileStream(Temp, (FileMode)0); return 75; } catch (ArgumentOutOfRangeException) { }

        FileStream owner = new FileStream(Temp, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None);
        using (owner)
        {
            if (!owner.CanRead || !owner.CanWrite || !owner.CanSeek || owner.IsAsync) return 76;
            if (Path.GetFileName(owner.Name) != Temp || owner.Length != 0 || owner.Position != 0) return 77;
            try { File.OpenRead(Temp); return 78; } catch (IOException) { }
            owner.WriteByte(0x20);
            owner.Seek(4, SeekOrigin.Begin);
            owner.WriteByte(0xfe);
            owner.Flush(true);
            if (owner.Position != 5 || owner.Length != 5) return 79;
            owner.Position = 0;
            byte[] data = new byte[8];
            if (owner.Read(data, 1, 6) != 5 || data[1] != 0x20 || data[2] != 0 ||
                data[4] != 0 || data[5] != 0xfe || owner.ReadByte() != -1) return 80;
            if (owner.Seek(-2, SeekOrigin.End) != 3 || owner.Seek(1, SeekOrigin.Current) != 4) return 81;
            try { owner.Seek(-6, SeekOrigin.End); return 82; } catch (IOException) { }
            owner.Position = 5;
            owner.SetLength(2);
            if (owner.Length != 2 || owner.Position != 2) return 83;
            owner.SetLength(4);
            if (owner.Position != 2 || owner.ReadByte() != 0) return 84;
            try { owner.Position = -1; return 85; } catch (ArgumentOutOfRangeException) { }
            try { owner.SetLength(-1); return 86; } catch (ArgumentOutOfRangeException) { }
        }
        owner.Close();
        if (owner.CanRead || owner.CanWrite || owner.CanSeek) return 87;
        try { owner.ReadByte(); return 88; } catch (ObjectDisposedException) { }
        try { File.Open(Temp, FileMode.CreateNew); return 89; } catch (IOException) { }
        using (var a = File.OpenRead(Temp))
        using (var b = File.OpenRead(Temp))
        {
            if (a.CanWrite || a.ReadByte() != 0x20 || b.Position != 0) return 90;
            try { b.WriteByte(0); return 91; } catch (NotSupportedException) { }
        }
        using (var append = File.Open(Temp, FileMode.Append))
        {
            if (append.CanRead || append.Position != 4) return 92;
            try { append.ReadByte(); return 93; } catch (NotSupportedException) { }
            try { append.Seek(0, SeekOrigin.Begin); return 94; } catch (IOException) { }
            append.WriteByte(0x19);
        }
        using (var overwrite = File.OpenWrite(Temp))
        {
            if (overwrite.Length != 5 || overwrite.Position != 0) return 95;
            overwrite.WriteByte(0xa1);
        }
        byte[] raw = File.ReadAllBytes(Temp);
        if (raw.Length != 5 || raw[0] != 0xa1 || raw[4] != 0x19) return 96;
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = Validate();
        if (failure != 0) return failure;
        string input = args[0];
        using (var file = File.Create(Temp))
        using (var writer = new BinaryWriter(file, Encoding.UTF8, true))
        {
            writer.Write(0x0123456789abcdefL);
            writer.Write(input);
            writer.Write((byte)0xab);
            writer.Flush();
            if (writer.BaseStream.Position != file.Length) return 97;
        }
        string output;
        using (var file = File.OpenRead(Temp))
        using (var reader = new BinaryReader(file))
        {
            if (reader.ReadInt64() != 0x0123456789abcdefL) return 98;
            output = reader.ReadString();
            if (reader.ReadByte() != 0xab || output != input) return 99;
            try { reader.ReadByte(); return 100; } catch (EndOfStreamException) { }
        }
        File.Delete(Temp);
        byte[] text = Encoding.UTF8.GetBytes("saved " + output + "\n");
        using (var source = new MemoryStream(text))
        using (var file = File.Create(Report))
            source.CopyTo(file, 3);
        using (var file = File.OpenRead(Report))
        using (var dest = new MemoryStream())
        {
            file.CopyTo(dest, 2);
            if (dest.Length != text.Length || file.Position != text.Length) return 101;
            if (Encoding.UTF8.GetString(dest.ToArray()) != "saved " + input + "\n") return 102;
        }
        Console.WriteLine("{0} bytes", text.Length);
        return text.Length & 63;
    }
}
