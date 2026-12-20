using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

class Interop
{
    const string Library = "interop.dll";
    [DllImport(Library, EntryPoint="score16", ExactSpelling=true, CharSet=CharSet.Unicode)]
    static extern int ScoreWide(string value, int start);
    [DllImport(Library, EntryPoint="score16", ExactSpelling=true)]
    static extern int ExplicitWide([MarshalAs(UnmanagedType.LPWStr)] string value, int start);
    [DllImport(Library, EntryPoint="score8", ExactSpelling=true, CharSet=CharSet.Ansi)]
    static extern int Narrow([MarshalAs(UnmanagedType.LPStr)] string value);
    [DllImport(Library, EntryPoint="change_bytes", ExactSpelling=true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    static extern bool Change(
        [In, Out, MarshalAs(UnmanagedType.LPArray, ArraySubType=UnmanagedType.U1, SizeParamIndex=1)] byte[] data,
        int length, out int sum, int start, int scale, int bias);
    [DllImport(Library, EntryPoint="nonzero_bool", ExactSpelling=true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    static extern bool NonzeroBool();
    [DllImport(Library, EntryPoint="alias_refs", ExactSpelling=true)]
    static extern int Aliases(ref int a, ref int b);
    [DllImport(Library, EntryPoint="alias_arrays", ExactSpelling=true)]
    static extern int ArrayAliases([In, Out] uint[] a, [In, Out] uint[] b);
    [DllImport(Library, EntryPoint="widen", ExactSpelling=true)]
    static extern void Widen(ref ulong number, out short result);
    [DllImport(Library, EntryPoint="rewrite", ExactSpelling=true, CharSet=CharSet.Unicode)]
    static extern int Rewrite([In, Out] StringBuilder output, int capacity);
    [DllImport("kernel32.dll", EntryPoint="lstrlenW", ExactSpelling=true, CharSet=CharSet.Unicode)]
    static extern int WinLength(string value);
    [DllImport("kernel32.dll", EntryPoint="GetCurrentDirectoryW", ExactSpelling=true, CharSet=CharSet.Unicode)]
    static extern uint WinDirectory(uint capacity, [Out] StringBuilder buffer);

    static int Main(string[] args)
    {
        if (ScoreWide(null, 17) != -1 || Narrow("Az") != 309) return 70;
        int n = 3;
        if (Aliases(ref n, ref n) != 1 || n != 14) return 71;
        int m = 1;
        if (Aliases(ref n, ref m) != 0 || n != 18 || m != 2) return 72;
        uint[] words = {0x80000000u, 42};
        if (ArrayAliases(words, words) != 1 || words[0] != 0x80000007u || words[1] != words[0]) return 73;
        ulong large = 0x1200000001UL;
        short minus;
        Widen(ref large, out minus);
        if (large != 0x1400000004UL || minus != -12) return 74;
        var sb = new StringBuilder("x", 12);
        if (Rewrite(sb, sb.Capacity) != 2 || sb.ToString() != "AΩ") return 75;

        string text = args[0];
        int wide = ScoreWide(text, 17);
        if (ExplicitWide(text, 17) != wide) return 76;
        if (Path.DirectorySeparatorChar == '\\')
        {
            // Windows BOOL has 32 bits. The exported value is 256.
            if (!NonzeroBool()) return 80;
            if (WinLength(text) != text.Length) return 77;
            var cwd = new StringBuilder(1024);
            uint length = WinDirectory((uint)cwd.Capacity, cwd);
            if (length != cwd.Length || cwd.ToString() != Directory.GetCurrentDirectory()) return 78;
        }
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        int sum;
        if (!Change(bytes, bytes.Length, out sum, 17, 3, -9)) return 79;
        GC.Collect();
        Console.WriteLine("{0}:{1}:{2}", wide, sum, bytes[0]);
        return (wide ^ sum) & 63;
    }
}
