using System;

// Exercise a MethodSpec that closes over another method's type parameter.
// The same IL bodies run with integer, 64-bit, Boolean and reference types.
class Generics
{
    static T Id<T>(T value) { return value; }

    static T Reset<T>(ref T slot)
    {
        T prior = slot;
        slot = default(T);
        return Id<T>(prior);
    }

    static void Swap<T>(ref T left, ref T right)
    {
        T temp = left;
        left = right;
        right = temp;
    }

    static T FirstReversed<T>(T a, T b)
    {
        T[] items = new T[2];
        items[0] = a;
        items[1] = b;
        Swap<T>(ref items[0], ref items[1]);
        return items[0];
    }

    static string Describe<T>(T value) { return value.ToString(); }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        long large = 0x100000005L + n;
        string label = args[1];
        long saved = Reset<long>(ref large);
        string previous = Reset<string>(ref label);
        int next = FirstReversed<int>(n, unchecked(n * 7 - 3));
        string selected = FirstReversed<string>("unused", previous);
        bool valid = large == 0 && label == null;
        Console.WriteLine("{0}|{1}|{2}", Describe<int>(next), Describe<long>(saved), Describe<bool>(valid));
        Console.WriteLine(Describe<string>(selected));
        return (next ^ selected.Length ^ (valid ? 21 : 0)) & 127;
    }
}
