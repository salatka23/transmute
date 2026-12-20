using System;

class Polynomial
{
    static int Fold(int[] values)
    {
        int result = 0;
        for (int i=0; i<values.Length; ++i)
            result = unchecked(result*31 + values[i]);
        return result;
    }

    static int Main(string[] args)
    {
        int n = args.Length == 0 ? 9 : int.Parse(args[0]);
        int[] values = new int[n];
        for (int i=0; i<n; ++i) values[i] = i*i - i*3 + 7;
        int result = Fold(values);
        Console.WriteLine("C# Ω");
        Console.WriteLine(result);
        return (result & 63);
    }
}
