using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

// A prefix-local word-frequency report. All input is task data, never a host
// path. The file contract is UTF-8 without a BOM and one LF per report row.
sealed class Report
{
    const string Input = "input Ω.txt";
    const string Output = "report.tsv";

    static int CheckFiles()
    {
        if (File.Exists(null) || File.Exists("") || File.Exists("bad\0path")) return 70;
        try { File.ReadAllText(null); return 71; } catch (ArgumentNullException) { }
        try { File.WriteAllBytes(Input, null); return 72; } catch (ArgumentNullException) { }
        try { File.ReadAllBytes(""); return 73; } catch (ArgumentException) { }
        File.Delete(Input);
        try { File.ReadAllText(Input); return 74; } catch (FileNotFoundException) { }
        try { File.ReadAllBytes(Input); return 75; } catch (IOException) { }
        File.WriteAllText(Input, "A🐟λ");
        byte[] raw = File.ReadAllBytes(Input);
        if (raw.Length != 7 || raw[0] != 65 || raw[1] != 240 || raw[4] != 159 || raw[6] != 187) return 76;
        File.WriteAllBytes(Input, new byte[] {239, 187, 191, 65, 195, 164});
        if (File.ReadAllText(Input) != "Aä") return 77;
        File.WriteAllBytes(Input, new byte[] {255, 254, 65, 0, 187, 3});
        if (File.ReadAllText(Input) != "Aλ") return 78;
        File.WriteAllBytes(Input, new byte[] {254, 255, 0, 65, 3, 187});
        if (File.ReadAllText(Input) != "Aλ") return 79;
        File.WriteAllBytes(Input, new byte[] {255, 254, 0, 0, 66, 246, 1, 0});
        if (File.ReadAllText(Input) != "🙂") return 80;
        File.WriteAllBytes(Input, new byte[] {0, 0, 254, 255, 0, 1, 246, 66});
        if (File.ReadAllText(Input) != "🙂") return 81;
        File.WriteAllBytes(Input, new byte[] {65, 128, 66});
        if (File.ReadAllText(Input) != "A\uFFFDB") return 82;
        File.WriteAllLines(Input, new string[] {"first", "", "third"});
        File.AppendAllLines(Input, new string[] {"last"});
        string[] lines = File.ReadAllLines(Input);
        if (lines.Length != 4 || lines[1] != "" || lines[3] != "last") return 83;
        File.WriteAllText(Input, null);
        if (!File.Exists(Input) || File.ReadAllLines(Input).Length != 0) return 84;
        File.Delete(Input);
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = CheckFiles();
        if (failure != 0) return failure;
        if (args.Length != 3) return 85;
        File.AppendAllText(Input, args[0] + "\r\n");
        File.AppendAllText(Input, args[1] + "\r" + args[2] + "\n");
        string[] lines = File.ReadAllLines(Input);
        if (lines.Length != 3) return 86;
        var counts = new Dictionary<string, int>(StringComparer.Ordinal);
        int words = 0;
        foreach (var line in lines)
        {
            foreach (var field in line.Split(','))
            {
                string key = field.Trim();
                if (key.Length == 0) continue;
                int count;
                counts.TryGetValue(key, out count);
                counts[key] = count + 1;
                words++;
            }
        }
        var keys = new List<string>();
        foreach (var item in counts)
        {
            int at = 0;
            while (at < keys.Count && String.CompareOrdinal(keys[at], item.Key) < 0) at++;
            keys.Insert(at, item.Key);
        }
        var result = new StringBuilder();
        foreach (string key in keys)
            result.Append(key).Append('\t').Append(counts[key]).Append('\n');
        string report = result.ToString();
        File.WriteAllText(Output, report);
        GC.Collect();
        if (File.ReadAllText(Output) != report) return 87;
        int bytes = File.ReadAllBytes(Output).Length;
        File.Delete(Input);
        if (File.Exists(Input)) return 88;
        Console.WriteLine("{0} words, {1} keys, {2} bytes", words, keys.Count, bytes);
        return (words + keys.Count + bytes) & 63;
    }
}
