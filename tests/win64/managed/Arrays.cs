using System;
using System.Collections.Generic;

// Both overlap directions, typed resize, detached clones and byte offsets
// that do not coincide with a managed element boundary.
class Arrays
{
    static int Fold(int[] data)
    {
        int value = 0;
        foreach (int i in data) value = value * 7 + i;
        return value;
    }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        int[] data = { n, 1, -1, 7, n + 3, n - 1 };
        Array.Copy(data, 0, data, 1, 5);
        Array.Copy(data, 1, data, 0, 4);
        Array.Clear(data, 2, 2);
        int[] saved = (int[])data.Clone();
        Array.Reverse(data, 1, 4);
        Array.Resize(ref data, 8);
        data[6] = Array.IndexOf(data, 7);
        Array.Sort(data);
        if (saved.Length != 6 || saved[1] != 1 || data[0] > data[7]) return 100;
        int[] target = null;
        Array.Resize(ref target, 4);
        new List<int> { n, 7 }.CopyTo(target, 1);
        Array.Resize(ref target, 3);

        byte[] bytes = new byte[8];
        Buffer.BlockCopy(new int[] { 0x12345678, n }, 0, bytes, 0, 8);
        Buffer.BlockCopy(bytes, 0, bytes, 2, 5);
        Buffer.SetByte(bytes, 3, 255);
        int[] words = new int[2];
        Buffer.BlockCopy(bytes, 0, words, 0, 8);
        if (Buffer.ByteLength(words) != 8 || Buffer.GetByte(words, 3) != 255) return 101;
        try { Buffer.BlockCopy(bytes, 4, words, 6, 3); return 102; }
        catch (ArgumentException) { }
        try { Array.Clear(data, 7, 2); return 103; }
        catch (IndexOutOfRangeException) { }

        byte[] flags = new byte[2];
        flags[0] = 255;
        flags[1] = 128;
        if (Array.IndexOf(flags, (byte)255) != 0 || Array.IndexOf(flags, (byte)128) != 1) return 107;
        long[] larger = new long[3];
        Array.Copy(target, larger, 3);
        if (larger[1] != n || larger[2] != 7) return 108;

        object[] boxed = new object[3];
        Array.Copy(target, boxed, 3);
        int[] restored = new int[3];
        Array.Copy(boxed, restored, 3);
        if (Fold(restored) != Fold(target)) return 109;
        if (restored.Rank != 1 || restored.GetLength(0) != 3 || restored.GetUpperBound(0) != 2) return 110;
        if (Array.Empty<string>() != Array.Empty<string>()) return 111;

        string[] names = { "one", "two" };
        object[] wide = new object[2];
        names.CopyTo(wide, 0);
        string[] narrow = new string[2];
        Array.Copy(wide, narrow, 2);
        if (narrow[1] != "two") return 104;
        wide[0] = 123;
        try { Array.Copy(wide, narrow, 1); return 105; }
        catch (InvalidCastException) { }
        if (narrow[0] != "one") return 106;

        Console.WriteLine("{0}:{1}:{2}", Fold(data), Fold(saved), Fold(target));
        Console.WriteLine("{0:X8}:{1:X8}", words[0], words[1]);
        return (Fold(data) ^ Fold(saved) ^ Fold(target) ^ words[1]) & 63;
    }
}
