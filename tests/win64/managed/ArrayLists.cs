using System;
using System.Collections;

class ArrayLists
{
    static int Main(string[] args)
    {
        int n = int.Parse(args[0]);
        try { new ArrayList(-1); return 70; } catch (ArgumentOutOfRangeException) { }
        var values = new ArrayList(2);
        if (values.Add(n) != 0 || values.Add("Ω") != 1 || values.Add(null) != 2) return 71;
        if (!values.Contains(n) || !values.Contains(null) || values.IndexOf("Ω") != 1) return 72;
        IList mixed = values;
        if (mixed.IsFixedSize || mixed.IsReadOnly || mixed.Add(n + 1) != 3 || mixed.Count != 4) return 73;
        var clone = (ArrayList)values.Clone();
        values[0] = 77;
        if ((int)clone[0] != n || (string)clone[1] != "Ω" || clone[2] != null) return 74;
        clone.AddRange(clone);
        if (clone.Count != 8 || clone[6] != null || (int)clone[7] != n + 1) return 75;
        var it = clone.GetEnumerator();
        try { object item = it.Current; return 76; } catch (InvalidOperationException) { }
        if (!it.MoveNext() || (int)it.Current != n) return 77;
        GC.Collect();
        it.Reset();
        if (!it.MoveNext() || (int)it.Current != n) return 78;
        clone.RemoveAt(0);
        try { it.MoveNext(); return 79; } catch (InvalidOperationException) { }
        try { clone.AddRange(null); return 80; } catch (ArgumentNullException) { }
        try { clone.RemoveAt(-1); return 81; } catch (ArgumentOutOfRangeException) { }
        values.Clear();
        values.AddRange(new int[] { n, n + 1, n - 2 });
        values.Insert(1, 2 * n);
        var typed = (int[])values.ToArray(typeof(int));
        if (typed.Length != 4 || typed[0] != n || typed[1] != 2 * n || typed[3] != n - 2) return 82;
        values.Reverse();
        object[] segment = new object[4];
        values.CopyTo(1, segment, 1, 2);
        if (segment[0] != null || (int)segment[1] != n + 1 || (int)segment[2] != 2 * n) return 83;
        int weighted = 0, index = 0;
        foreach (int value in values) weighted += ++index * value;
        Console.WriteLine("{0} items {1}", index, weighted);
        return weighted & 63;
    }
}
