// The two precise initializers call each other. During the second one,
// Mixer.Runs is already 1. Neither initializer may execute a second time.
using System;

class Adjuster
{
    static readonly int Factor;
    static Adjuster() { Factor = Mixer.Runs + 2; }
    public static int Scale(int n) { return n * Factor; }
}

class Tables
{
    // These are also a compiler-generated FieldRVA / InitializeArray probe.
    public static readonly int[] Multipliers = {1009, -31, 17, 4099, -5, 13, 3, -97};
    public static readonly byte[] Addends = {2, 3, 5, 7, 11, 13, 17, 19};
}

class Mixer
{
    public static int Runs;
    public static readonly int Seed;
    static Mixer()
    {
        ++Runs;
        Seed = Adjuster.Scale(2);
    }

    private int state;
    public Mixer(int initial) { state = initial + Seed; }
    public int Advance(int count)
    {
        for (int i = 0; i < count; ++i)
        {
            int k = i & 7;
            state = unchecked(state * Tables.Multipliers[k] + Tables.Addends[k]) & 0x7fffffff;
        }
        return state;
    }
}

class Statics
{
    public static int Main(string[] args)
    {
        int count = Int32.Parse(args[0]);
        Mixer first = new Mixer(4), second = new Mixer(9);
        int a = first.Advance(count);
        int b = second.Advance(count + 1);
        int c = first.Advance(3);
        Console.WriteLine("{0}:{1}:{2}", a, b, c);
        Console.WriteLine("initializers={0}, seed={1}", Mixer.Runs, Mixer.Seed);
        return (a ^ b ^ c ^ Mixer.Seed) & 127;
    }
}
