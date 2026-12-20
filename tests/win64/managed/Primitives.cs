// Original C# compiler probe. No Transmute-specific types or entry shim.
using System;

class Primitives
{
    static int Main(string[] args)
    {
        int value = 99;
        bool valid = Int32.TryParse(args[0], out value);
        string hex = value.ToString("X8");
        string verdict = valid.ToString();
        Console.WriteLine("Ω {{value}} {0} {1,8:D4} {2}", hex, value, valid);
        Console.WriteLine(String.Format("signed={0}, seen={1,-6}!", value, verdict));
        return ((valid ? 3 : 1) + hex.Length + (value & 63)) & 127;
    }
}
