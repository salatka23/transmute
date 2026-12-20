using System;
using Owned;

class LibraryClient
{
    static int calls = 100;
    static int Transform(int n) { ++calls; return 3 * n + 1; }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        Accumulator a = new Accumulator(n);
        a.Value += 3;
        int first = a.Visit(Transform, 4);
        int second = Shared.Identity(a).Visit(Transform, -1);
        int third = Shared.Select(Shared.Read(a));
        Console.WriteLine("{0}:{1}:{2}", first, second, third);
        Console.WriteLine("{0}:{1}:{2}", calls, Accumulator.Calls, Shared.Select("EXE"));
        try { Shared.Check(n); }
        catch (InvalidOperationException error) { Console.WriteLine(error.Message); }
        return (first ^ second ^ third ^ calls ^ Accumulator.Calls) & 63;
    }
}
