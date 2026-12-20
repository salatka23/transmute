using System;

class Comparison
{
    static int Main(string[] args)
    {
        if ("ABC-FOO".ToLower() != "abc-foo" || "ascii".ToUpper() != "ASCII") return 70;
        if ("Éω".ToUpperInvariant() != "ÉΩ" || Char.ToLower('É') != 'é') return 71;
        if (String.Compare(null, "x") >= 0 || String.Compare("x", null) <= 0 || String.Compare(null, null) != 0)
            return 72;
        if (String.Compare("a", "B", true) >= 0 || String.Compare("Z", "a", true) <= 0) return 73;
        if (String.Compare("Fx", "fX", StringComparison.CurrentCultureIgnoreCase) != 0) return 74;
        if (String.Compare("Fx", "fX", StringComparison.Ordinal) >= 0) return 75;
        if (String.Compare("xFILE", 1, "file.bin", 0, 4, true) != 0) return 76;
        if (String.Compare("x", 1, "", 0, 7) != 0 || String.CompareOrdinal("AB", 1, "CB", 1, 1) != 0)
            return 77;
        if (String.Compare("a", "z", StringComparison.InvariantCulture) >= 0) return 78;
        if (!"Stream".Equals("stream", StringComparison.CurrentCultureIgnoreCase)) return 79;
        try { String.Compare("a", -1, "b", 0, 1); return 80; } catch (ArgumentOutOfRangeException) { }
        try { String.Compare("a", "a", (StringComparison)6); return 81; } catch (ArgumentException) { }
        try { "x".CompareTo((object)1); return 82; } catch (ArgumentException) { }

        string input = args[0];
        bool dictionarySwitch = String.Compare(input, 0, "d", 0, 1, true) == 0;
        Console.WriteLine("{0} {1}", input.ToLower(), input.ToUpper());
        return input.Length + (dictionarySwitch ? 32 : 0);
    }
}
