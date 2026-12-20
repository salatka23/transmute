using System;

// Noncommuting call order and a retained multicast value distinguish a
// real invocation list from simply remembering the last bound function.
class Delegates
{
    delegate int Step(int n);
    static int trace;
    static int Twice(int n) { trace = trace * 10 + 1; return 2 * n; }
    static int Last(int n) { trace = trace * 10 + 3; return n - 4; }

    static int Interrupt(int n)
    {
        trace = trace * 10 + 5;
        throw new InvalidOperationException();
    }

    static T Identity<T>(T value) { return value; }

    class Base
    {
        public virtual int Next(int n) { return -1; }
    }
    sealed class Worker : Base
    {
        readonly int bias;
        public Worker(int value) { bias = value; }
        public override int Next(int n) { trace = trace * 10 + 2; return n + bias; }
    }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        Base worker = new Worker(7 - n / 2);
        Step pair = Twice;
        pair += worker.Next;
        Step chain = pair + (Step)Last + pair;
        Step shorter = chain - pair;
        if (shorter + pair != chain || shorter == chain || pair - pair != null) return 101;

        Step stop = pair + (Step)Interrupt + pair;
        try { stop(0); return 102; }
        catch (InvalidOperationException) { if (trace != 125) return 103; }
        Base missing = null;
        try { Step invalid = missing.Next; return invalid(0); }
        catch (NullReferenceException) { }

        Delegate[] entries = shorter.GetInvocationList();
        if (((Step)entries[0])(11) != 22) return 104;
        entries[0] = null;
        trace = 0;
        int a = shorter(n), b = chain(n);
        int size = entries.Length;
        Console.WriteLine("{0}:{1}:{2}", a, b, trace);

        Func<int,int> identity = Identity<int>;
        Func<int,int> factorial = null;
        factorial = x => x <= 1 ? 1 : x * factorial(x-1);
        if (factorial(identity(6)) != 720) return 105;

        int state = 0;
        Func<int,int> capture = x => { state += x; return state + n; };
        Action<int> adjust = x => { state -= x; };
        int c = capture(a);
        adjust(size);
        int d = capture(b);
        Console.WriteLine("{0}:{1}:{2}", c, d, state);
        return (a ^ b ^ c ^ d ^ trace) & 63;
    }
}
