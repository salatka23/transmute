using System;
using System.Collections.Generic;

class Dictionaries
{
    struct Entry { public int Count; public string Text; }

    static int Main(string[] args)
    {
        string[] words = args[0].Split(',');
        Dictionary<string, int> counts = new Dictionary<string, int>();
        foreach (string word in words)
        {
            int count;
            counts.TryGetValue(word, out count);
            counts[word] = count + 1;
        }
        try { counts.Add(words[0], 999); return 101; }
        catch (ArgumentException) { }
        try { return counts["absent"]; }
        catch (KeyNotFoundException) { }
        try { counts.ContainsKey(null); return 102; }
        catch (ArgumentNullException) { }

        int sum = 0;
        foreach (KeyValuePair<string, int> item in counts)
        {
            GC.Collect();
            sum += (1 + item.Key.Length) * item.Value * item.Value;
        }

        Dictionary<int, string> ids = new Dictionary<int, string>(1);
        for (int i = 0; i < words.Length; ++i) ids.Add(i, words[i]);
        if (ids.Remove(-1) || !ids.Remove(0)) return 103;
        int survivors = 0;
        foreach (var active in ids)
        {
            if (active.Key == 0 || active.Value != words[active.Key]) return 116;
            survivors++;
        }
        if (survivors != words.Length - 1) return 117;
        ids.Add(0, words[0]);
        if (!ids.ContainsKey(0) || !ids.ContainsValue(words[0])) return 104;
        string unused = "stale";
        if (ids.TryGetValue(-1, out unused) || unused != null) return 105;
        try
        {
            foreach (var entry in ids) ids.Add(-1, entry.Value);
            return 106;
        }
        catch (InvalidOperationException) { }
        ids.Clear();
        if (ids.Count != 0) return 107;

        var folded = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        folded.Add("Alpha", 2);
        folded["ALPHA"] += 3;
        if (folded.Count != 1 || folded["alpha"] != 5) return 108;

        var numbers = new Dictionary<double, string>();
        numbers.Add(-0.0, "zero");
        numbers.Add(double.NaN, "nan");
        if (numbers[0.0] != "zero" || numbers[double.NaN] != "nan") return 110;
        var objects = new Dictionary<object, int>();
        objects.Add(0, 7);
        objects.Add(0L, 8);
        if (objects[0] != 7 || objects[0L] != 8) return 111;
        var records = new Dictionary<int, Entry>();
        Entry itemCopy = new Entry { Count = 5, Text = words[0] };
        records.Add(1, itemCopy);
        itemCopy.Count++;
        var snapshot = records[1];
        snapshot.Count++;
        if (records[1].Count != 5 || snapshot.Count != 6 || snapshot.Text != words[0]) return 112;
        var pair = new KeyValuePair<string, int>(words[0], records[1].Count);
        if (pair.Key != words[0] || pair.Value != 5) return 113;
        pair = default(KeyValuePair<string, int>);
        if (pair.Key != null || pair.Value != 0) return 114;
        try { new Dictionary<int, int>(-1); return 115; }
        catch (ArgumentOutOfRangeException) { }

        int unique = counts.Count;
        int first = counts[words[0]];
        if (!counts.Remove(words[0]) || counts.Count + 1 != unique) return 109;
        Console.WriteLine("{0}:{1}:{2}", unique, first, sum);
        return (unique ^ first ^ sum) & 63;
    }
}
