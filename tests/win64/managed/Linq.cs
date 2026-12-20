using System;
using System.Collections.Generic;
using System.Linq;

class Linq
{
    static int CheckQueries()
    {
        int calls = 0, shift = 10;
        var source = new List<int> { 1, 2, 3 };
        var query = source.Where(x => { calls++; return (x & 1) == 0; })
                          .Select(x => x + shift);
        if (calls != 0) return 70;
        source.Add(4);
        shift = 20;
        GC.Collect();
        if (query.First() != 22 || calls != 2) return 71;
        if (!query.Any(x => x == 22) || calls != 4) return 72;
        if (query.Take(0).Any() || calls != 4) return 73;
        var snapshot = query.ToList();
        if (snapshot.Count != 2 || snapshot[1] != 24 || calls != 8) return 74;
        shift = -2;
        if (snapshot[0] != 22 || query.Last() != 2) return 75;
        if (query.Skip(1).Single() != 2 || query.Skip(2).FirstOrDefault() != 0) return 76;
        if (!query.All(x => x >= 0) || query.Count() != 2 || query.Sum() != 2) return 77;
        try { query.Single(); return 78; } catch (InvalidOperationException) { }
        try { query.Where(x => x < 0).First(); return 79; } catch (InvalidOperationException) { }
        try { Enumerable.Range(int.MaxValue, 2); return 80; } catch (ArgumentOutOfRangeException) { }
        try { new int[] {int.MaxValue, 1}.Sum(); return 81; } catch (OverflowException) { }
        try { Enumerable.Count((int[])null); return 82; } catch (ArgumentNullException) { }
        try { source.Where(x => 10 / (x - 3) != 0).ToArray(); return 83; } catch (DivideByZeroException) { }
        try
        {
            foreach (var value in query) source.Add(value);
            return 84;
        }
        catch (InvalidOperationException) { }
        var items = Enumerable.Repeat(4, 3).Concat(new int[] {1, 2, 3});
        var indexed = items.Where((x, i) => (i & 1) != 0).Select((x, i) => x + i);
        if (!indexed.Contains(5) || indexed.ElementAt(1) != 2 || indexed.ElementAtOrDefault(-1) != 0)
            return 86;
        if (indexed.Count(x => x > 2) != 2 || indexed.Sum() != 11) return 87;
        if (Enumerable.Empty<string>().SingleOrDefault() != null) return 88;
        var text = new string[] {"x", "abc", "μ"}.Select(value => value + value);
        if (text.Last() != "μμ" || text.Select(s => s.Length).Sum() != 10) return 89;
        if (Enumerable.Range(1, 3).Select(x => Enumerable.Range(1, x).Sum()).Sum() != 10) return 90;
        if (Enumerable.Range(0, 3).Select(x => (long)x + int.MaxValue).Sum() != 6442450944L) return 91;
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = CheckQueries();
        if (failure != 0) return failure;
        int n = int.Parse(args[0]);
        var numbers = Enumerable.Range(1, n)
                        .Where(x => x % 3 != 0)
                        .Select(x => { if (x % 11 == 0) GC.Collect(); return x * x; })
                        .Skip(1).Take(100);
        int weighted = 0, count = 0;
        foreach (int value in numbers) weighted += ++count * value;
        int[] values = numbers.ToArray();
        if (values.Length != count) return 85;
        Console.WriteLine("{0}:{1}:{2}", count, values.Sum(), weighted);
        return (count ^ weighted) & 63;
    }
}
