using System;
using System.Collections.Generic;

class Lists
{
    struct Counter { public int Value; }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        List<int> numbers = new List<int>(1) { n, 7, n - 2 };
        numbers.Insert(1, 4);
        numbers.AddRange(new int[] { -1, n + 1 });
        numbers[0] += 3;
        numbers.RemoveAt(2);
        if (!numbers.Remove(-1) || !numbers.Contains(4) || numbers.IndexOf(4) < 0) return 101;
        numbers.Sort();
        numbers.Reverse();

        int checksum = 0;
        foreach (int value in numbers)
        {
            GC.Collect();
            checksum = checksum * 31 + value;
        }
        int[] snapshot = numbers.ToArray();
        numbers.Clear();
        if (numbers.Count != 0) return 102;

        List<int> changed = new List<int>(snapshot);
        changed.AddRange(changed);
        if (changed.Count != 8 || changed[1] != changed[5]) return 103;
        try
        {
            foreach (int value in changed) changed.Add(value);
            return 104;
        }
        catch (InvalidOperationException) { }
        try { changed.RemoveAt(-1); return 105; }
        catch (ArgumentOutOfRangeException) { }

        List<string> labels = new List<string> { "aba", "ok", "aba" };
        if (!labels.Remove("a" + args[1])) return 106;
        List<Counter> boxes = new List<Counter>();
        Counter c = new Counter { Value = n };
        boxes.Add(c);
        c.Value = 90;
        Counter detached = boxes[0];
        detached.Value++;
        if (boxes[0].Value != n || detached.Value != n + 1) return 107;

        Console.WriteLine("{0}:{1}:{2}", checksum, snapshot[0], snapshot[3]);
        Console.WriteLine("{0}:{1}:{2}", labels.Count, labels[0], labels[1]);
        return (checksum ^ snapshot[0] ^ snapshot[3]) & 63;
    }
}
