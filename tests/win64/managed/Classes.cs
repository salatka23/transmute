using System;

interface IScale { int Scale(int value); }
abstract class ScaleBase : IScale
{
    protected int Bias;
    protected ScaleBase(int bias) { Bias = bias; }
    public abstract int Scale(int value);
    public virtual int Next(int value) { return Scale(value) + 1; }
}
sealed class Factor : ScaleBase
{
    readonly int factor;
    public Factor(int bias, int multiplier) : base(bias) { factor = multiplier; }
    public override int Scale(int value) { return unchecked(value * factor + Bias); }
    public override int Next(int value) { return base.Next(value) + 2; }
}

class Slot<T>
{
    T data;
    public static int Instances;
    static Slot() { Instances = 10; }
    public Slot(T value) { data = value; ++Instances; }
    public T Exchange(T value) { T prior = data; data = value; return prior; }
    public T Value { get { return data; } }

    // These have distinct open signatures, but both become (int, int)
    // for the closed Slot<int>.Select<int> instantiation.
    public int Select<U>(T left, U right) { return 31; }
    public int Select<U>(U left, T right) { return 47; }
    public int Probe(T v) { return Select<int>(v, 3)*100 + Select<int>(4, v); }
}

class Classes
{
    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        Slot<int> a = new Slot<int>(n), b = new Slot<int>(n + 1);
        Slot<string> text = new Slot<string>("label");
        Factor[] slots = new Factor[2];
        ScaleBase[] broader = slots;
        broader[0] = new Factor(3, 5);
        object[] asObjects = broader;
        ScaleBase scale = (ScaleBase)asObjects[0];
        IScale viaInterface = scale;
        if (!(scale is Factor) || asObjects[1] != null) return 120;
        int x = a.Exchange(scale.Next(n));
        int y = viaInterface.Scale(b.Value);
        Console.WriteLine("{0}:{1}:{2}", x, y, a.Value);
        Console.WriteLine("{0}|{1}", text.Exchange(args[1]), text.Value);
        Console.WriteLine("{0}/{1}", Slot<int>.Instances, Slot<string>.Instances);
        Console.WriteLine("overloads={0}", a.Probe(n));
        return (a.Value ^ y ^ text.Value.Length ^ Slot<int>.Instances ^ Slot<string>.Instances) & 127;
    }
}
