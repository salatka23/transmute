using System;
using System.Text;

class Strings
{
    static int Main(string[] args)
    {
        string marker = Char.ConvertFromUtf32(0x1f642);
        if (!Char.IsHighSurrogate(marker[0]) || !Char.IsLowSurrogate(marker[1]) ||
            !Char.IsSurrogatePair(marker, 0) || Char.ConvertToUtf32(marker, 0) != 0x1f642 ||
            !Char.IsWhiteSpace('\u202f')) return 109;
        try { Char.ConvertToUtf32(marker, 1); return 110; }
        catch (ArgumentException) { }
        try { Char.ConvertFromUtf32(0xd800); return 111; }
        catch (ArgumentOutOfRangeException) { }
        if (!"ABC".ToLowerInvariant().Equals("aBc", StringComparison.OrdinalIgnoreCase)) return 112;
        string input = args[0].Trim();
        string[] fields = input.Split(new char[] { ',', ';' }, StringSplitOptions.RemoveEmptyEntries);
        string body = String.Join("|", fields).Replace("x", "xy");
        char[] chars = body.ToCharArray();
        string copy = new string(chars);
        if (!String.Equals(body, copy, StringComparison.Ordinal)) return 101;
        if (String.Concat(new string[] { copy, null, "!" }) != body + "!") return 113;
        if (copy.Insert(0, "[]").Remove(0, 2) != body) return 114;
        try { String.Format("{3}", body); return 115; }
        catch (FormatException) { }
        int first = body.IndexOf('|');
        int last = body.LastIndexOf('|');
        if (first < 1 || !body.Contains("|") || !body.StartsWith(body.Substring(0, first), StringComparison.Ordinal))
            return 102;

        StringBuilder text = new StringBuilder(">");
        text.Append("prefix").Append(':').Append(body).AppendFormat(" [{0:D2}]", fields.Length);
        text.Insert(0, "#").Remove(1, 1).Replace("prefix", "out");
        string snapshot = text.ToString();
        text[0] = '!';
        if (snapshot[0] != '#' || text[0] != '!' || text.Length != snapshot.Length) return 103;
        text.Clear().Append('*', 2).Append(body.Substring(first + 1));
        GC.Collect();
        if (!text.ToString().EndsWith(body.Substring(last + 1), StringComparison.Ordinal)) return 104;
        if (new string('z', 3) != "zzz" || !String.IsNullOrWhiteSpace(" \t\u3000")) return 105;
        try { body.Substring(-1); return 106; }
        catch (ArgumentOutOfRangeException) { }
        try { body.Replace("", "bad"); return 107; }
        catch (ArgumentException) { }
        try { text.Append('?', -1); return 108; }
        catch (ArgumentOutOfRangeException) { }

        Console.WriteLine(snapshot);
        Console.WriteLine(text.ToString());
        Console.WriteLine("{0}:{1}:{2}", input.Length, first, last);
        return (input.Length ^ body.Length ^ first ^ last) & 63;
    }
}
