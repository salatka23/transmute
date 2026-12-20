using System;

// Force collections across nested managed calls. Each reference below
// survives through a different kind of root, including interior addresses.
class Collection
{
    sealed class Node
    {
        public int Value;
        public Node Next;
        public Node(int n) { Value = n; }
        public int Read() { GC.Collect(); return Value; }
    }

    static class Delayed
    {
        public static Node Held;
        static Delayed() { GC.Collect(); }
    }

    static Node head;
    static int[] Temp(int n) { return new int[] { n }; }
    static int Inc(ref int n) { GC.Collect(); return ++n; }
    static int Trigger() { GC.Collect(); return 1; }
    static int Add(Node node, int value) { return node.Value + value; }
    static Func<int> Capture(int n) { return new Node(n).Read; }
    static bool Accept(Exception e) { GC.Collect(); return e.Message == "alive"; }

    static int Stress(int n)
    {
        int sum = 0;
        for (int i = 0; i < 5000; ++i)
        {
            int[] scratch = new int[1024];
            scratch[0] = i;
            scratch[1023] = n;
            sum += scratch[0] + scratch[1023];
        }
        return sum;
    }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        int sum = Stress(n);
        int before = GC.CollectionCount(0);
        head = new Node(n);
        head.Next = head;
        Func<int> read = Capture(n + 7);
        Delayed.Held = new Node(n + 3);
        int array = Inc(ref Temp(n + 1)[0]);
        int field = Inc(ref new Node(n + 2).Value);
        int stack = Add(new Node(n + 4), Trigger());
        int handler = 0;
        try
        {
            try { throw new InvalidOperationException("alive"); }
            finally { GC.Collect(); }
        }
        catch (InvalidOperationException e) when (Accept(e))
        {
            GC.Collect();
            if (e.Message == "alive") handler = 11;
        }

        WeakReference weak = new WeakReference(head);
        GC.Collect();
        if (!weak.IsAlive || weak.Target != head.Next) return 101;
        weak.Target = null;
        if (weak.IsAlive || weak.Target != null) return 102;
        GC.Collect(0);
        if (GC.CollectionCount(0) <= before || GC.GetTotalMemory(false) <= 0) return 103;
        int live = head.Next.Value + read() + Delayed.Held.Value + handler;
        GC.KeepAlive(read);
        Console.WriteLine("{0}:{1}:{2}", sum, live, array + field + stack);
        return (sum ^ live ^ array ^ field ^ stack) & 63;
    }
}
