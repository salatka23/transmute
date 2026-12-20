using System;

// Managed value types copy fields at assignment. Managed addresses,
// unboxed interface receivers and array slots must still be mutable.
class Structs
{
    interface IShift
    {
        void Add(int delta);
        int Score();
    }

    struct Pair : IShift
    {
        public int X, Y;
        public Pair(int x, int y) { X = x; Y = y; }
        public void Add(int delta) { X += delta; Y -= 2 * delta; }
        public int Score() { return 7 * X + Y; }
    }

    struct Envelope
    {
        public Pair Data;
        public string Label;
    }

    static Pair Snapshot(Pair value)
    {
        value.Add(5);
        return value;
    }

    static void Mutate<T>(ref T value, int delta) where T : struct, IShift
    {
        value.Add(delta);
    }

    static void Replace(ref int nested, ref Pair slot, Pair replacement)
    {
        slot = replacement;
        nested += 2;
    }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        Pair alias = new Pair(1, 2);
        Replace(ref alias.X, ref alias, new Pair(9, 8));
        if (alias.Score() != 85) return 101;
        Pair local = new Pair(n, 4);
        Pair copy = Snapshot(local);
        Pair[] items = new Pair[2];
        items[0] = copy;
        items[1].Y = 9;
        Mutate(ref items[0], -2);

        IShift boxed = copy;
        if (!(boxed is Pair)) return 102;
        boxed.Add(3);
        Pair unboxed = (Pair)boxed;
        unboxed.Add(-1);

        Envelope outer = new Envelope { Data = local, Label = "value" };
        Envelope inner = outer;
        inner.Data.Add(2);
        Envelope reset = inner;
        reset = default(Envelope);
        if (reset.Data.Score() != 0 || reset.Label != null) return 103;
        try { return ((Pair)(object)outer.Label).Score(); }
        catch (InvalidCastException) { }
        try { return ((Envelope)(object)boxed).Data.Score(); }
        catch (InvalidCastException) { }
        Console.WriteLine("{0},{1},{2}", local.Score(), copy.Score(), items[0].Score());
        Console.WriteLine("{0},{1},{2}", items[1].Score(), boxed.Score(), unboxed.Score());
        Console.WriteLine("{0},{1},{2}", inner.Label, outer.Data.Score(), inner.Data.Score());
        return (local.Score() ^ boxed.Score() ^ inner.Data.Score()) & 63;
    }
}
