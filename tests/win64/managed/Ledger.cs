using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Tasks;

// Ledger <policy> <unit-price> <item=quantity>...
// A negative quantity represents a return. Malformed lines are counted
// separately. Output is sorted by UTF-16 code unit and saved as UTF-8 TSV.
public static class Rates
{
    public static int Gross(int units, int price) { return checked(units * price); }
    public static int Bulk(int units, int price)
    {
        int amount = Gross(units, price);
        return units >= 10 ? amount - amount / 10 : amount;
    }
}

class Ledger
{
    [DllImport("kernel32.dll", EntryPoint="lstrlenW", ExactSpelling=true, CharSet=CharSet.Unicode)]
    static extern int WindowsLength(string text);

    struct Line
    {
        internal string Item;
        internal int Units;
    }

    static async Task<int> Quote(Task<int> price, MethodInfo policy, int units)
    {
        int rate = await price.ConfigureAwait(false);
        return (int)policy.Invoke(null, new object[] { units, rate });
    }

    static async Task<int[]> Calculate(List<Line> lines, Task<int> price, MethodInfo policy)
    {
        var requests = new Task<int>[lines.Count];
        for (int i = 0; i < lines.Count; i++)
            requests[i] = Quote(price, policy, lines[i].Units);
        int[] values = await Task.WhenAll(requests).ConfigureAwait(false);
        GC.Collect();
        return values;
    }

    static int Main(string[] args)
    {
        int rate;
        if (args.Length < 3 || !int.TryParse(args[1], out rate) || rate <= 0) return 64;
        var policy = typeof(Rates).GetMethod(args[0], new Type[] { typeof(int), typeof(int) });
        if (policy == null || !policy.IsStatic) return 65;
        var lines = new List<Line>();
        foreach (string field in args.Skip(2))
        {
            string[] parts = field.Split('=');
            int n;
            if (parts.Length != 2 || !int.TryParse(parts[1], out n)) continue;
            string key = parts[0].Trim();
            if (key.Length == 0 || key.IndexOf('\t') >= 0 || key.IndexOf('\r') >= 0 || key.IndexOf('\n') >= 0)
                continue;
            lines.Add(new Line { Item = key, Units = n });
        }
        var pending = new TaskCompletionSource<int>();
        Task<int[]> batch = Calculate(lines, pending.Task, policy);
        if (lines.Count > 0 && batch.IsCompleted) return 66;
        GC.Collect();
        pending.SetResult(rate);
        int[] costs = batch.GetAwaiter().GetResult();

        var totals = new Dictionary<string, int>(StringComparer.Ordinal);
        var order = new List<string>();
        for (int i = 0; i < costs.Length; i++)
        {
            string key = lines[i].Item;
            int prior;
            if (!totals.TryGetValue(key, out prior))
            {
                int at = 0;
                while (at < order.Count && String.CompareOrdinal(order[at], key) < 0) at++;
                order.Insert(at, key);
            }
            totals[key] = checked(prior + costs[i]);
        }
        int total = costs.Sum();
        int refunds = costs.Where(x => x < 0).Sum();
        int skipped = args.Length - 2 - lines.Count;
        var report = new StringBuilder("item\tamount\n");
        foreach (string item in order)
            report.Append(item).Append('\t').Append(totals[item]).Append('\n');
        report.Append("total\t").Append(total).Append('\n');
        string output = report.ToString();
        if (Path.DirectorySeparatorChar == '\\' && WindowsLength(output) != output.Length) return 67;
        File.WriteAllText("ledger.tsv", output);
        if (File.ReadAllText("ledger.tsv") != output) return 68;
        int bytes = Encoding.UTF8.GetByteCount(output);
        Console.WriteLine("{0}: {1} entries, {2} skipped", policy.Name, costs.Length, skipped);
        Console.WriteLine("net {0}, refunds {1}, {2} bytes", total, refunds, bytes);
        return (total ^ bytes ^ skipped) & 63;
    }
}
