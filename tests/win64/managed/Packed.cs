using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

// A ref to the last element must remain live when the array is reachable
// only through the ref. A byte is storage, even when the high bit is set.
class Packed
{
    const int Length = 8 * 1024 * 1024 + 57;

    static byte Mutate(ref byte tail, byte[] storage, int at, string input)
    {
        GC.Collect();
        if (!Byte.TryParse(input, out tail) || storage[at] != tail) return 0;
        Buffer.SetByte(storage, at, (byte)(tail ^ 0xff));
        tail++;
        return tail;
    }

    static byte[] Temporary(int n) { return new byte[] { (byte)n }; }

    static int KeepAlive(ref byte tail)
    {
        GC.Collect();
        return tail;
    }

    static int Check(string input)
    {
        int n = Int32.Parse(input);
        byte[] data = new byte[Length];
        int end = data.Length - 1;
        if (Buffer.ByteLength(data) != Length || data[0] != 0 || data[end] != 0) return 91;
        int expected = (-n) & 255;
        if (Mutate(ref data[end], data, end, input) != expected || data[end] != expected) return 92;
        if (Buffer.GetByte(data, end) != expected || data[end].ToString() != expected.ToString()) return 93;
        byte[] seed = { 255, 0, 128, 1, 17, 254, 2, 129 };
        int offset = end - seed.Length - 2;
        seed.CopyTo(data, offset);
        Buffer.BlockCopy(data, offset, data, offset + 1, seed.Length);
        Array.Copy(data, offset + 1, data, offset, seed.Length);
        Array.Reverse(data, offset, seed.Length);
        if (data[offset] != 129 || data[offset + 7] != 255) return 94;
        Array.Sort(data, offset, seed.Length);
        if (data[offset + 3] != 17 || Array.IndexOf(data, (byte)128, offset, 8) != offset + 4) return 95;
        Array.Clear(data, offset + 1, 7);
        if (data[offset + 7] != 0 || data[offset + 8] != 129) return 96;
        try { data[data.Length] = 45; return 97; } catch (IndexOutOfRangeException) { }
        try { Buffer.BlockCopy(seed, 0, data, end, 2); return 98; } catch (ArgumentException) { }
        if (data[end] != expected) return 99;
        object[] objects = new object[8];
        Array.Copy(seed, objects, 8);
        byte[] restored = new byte[8];
        Array.Copy(objects, restored, 8);
        byte[] saved = (byte[])restored.Clone();
        Array.Resize(ref restored, 10);
        restored[0] = 0;
        if (saved[0] != 255 || restored[8] != 0 || restored[7] != 129) return 100;
        var list = new List<byte>();
        list.AddRange(saved);
        byte[] copied = list.ToArray();
        using (var stream = new MemoryStream(copied, 1, 5, true, true))
        {
            stream.WriteByte(251);
            stream.Position = 0;
            if (copied[1] != 251 || stream.ReadByte() != 251) return 101;
        }
        if (Encoding.UTF8.GetBytes("Ω", 0, 1, data, offset) != 2 || data[offset] != 206 ||
            data[offset + 1] != 169) return 102;
        return 0;
    }

    static int Main(string[] args)
    {
        int result = Check(args[0]);
        if (result != 0) return result;
        GC.Collect();
        int n = Int32.Parse(args[0]);
        Console.WriteLine("{0}:{1}", KeepAlive(ref Temporary(n)[0]), (-n) & 255);
        return 0;
    }
}
