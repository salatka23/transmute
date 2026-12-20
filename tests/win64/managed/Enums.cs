using System;

class Enums
{
    enum Level : sbyte { Lost = -1, Low = 0, Mid = 5, High = 127 }
    enum Status : byte { Unknown = 0, Seen = 1, Last = 255 }
    enum Large : ulong { First = 1, Last = 0x8000000000000000UL }

    // The compiler initializes these tables from FieldRVA data. Validate
    // both lane width and signed extension independently of reflection.
    static readonly Level[] Signs = {
        Level.Lost, Level.Low, Level.High, Level.Mid, Level.Lost, Level.Mid, Level.Low, Level.High
    };
    static readonly Large[] Bits = {
        Large.First, Large.Last, Large.First, Large.Last
    };

    static int Main(string[] args)
    {
        if ((int)Signs[0] != -1 || (int)Signs[2] != 127 || (int)Signs[4] != -1 || (int)Signs[5] != 5)
            return 83;
        if ((ulong)Bits[1] != 0x8000000000000000UL || (ulong)Bits[2] != 1UL ||
            (ulong)Bits[3] != 0x8000000000000000UL) return 84;
        Type t = typeof(Level);
        if (!t.IsEnum || !t.IsValueType || t.IsPrimitive || typeof(int).IsEnum) return 70;
        if (Enum.GetUnderlyingType(t) != typeof(sbyte) || Enum.GetUnderlyingType(typeof(Large)) != typeof(ulong))
            return 71;
        var names = Enum.GetNames(t);
        if (names.Length != 4 || names[0] != "Low" || names[1] != "Mid" ||
            names[2] != "High" || names[3] != "Lost") return 72;
        var values = (Level[])Enum.GetValues(t);
        if (values.Length != 4 || values[3] != Level.Lost || (int)values[2] != 127) return 73;
        object boxed = Level.Lost;
        if (!(boxed is Enum) || !(boxed is Level) || boxed.GetType() != t || (Level)boxed != Level.Lost)
            return 74;
        if (Enum.GetName(t, (sbyte)-1) != "Lost" || Enum.GetName(t, (sbyte)9) != null) return 75;
        if (!Enum.IsDefined(t,"Mid") || Enum.IsDefined(t,"mid") || Enum.IsDefined(t,(sbyte)12)) return 76;
        if ((Level)Enum.Parse(t," mid ",true) != Level.Mid) return 77;
        try { Enum.Parse(t,"mid"); return 78; } catch (ArgumentException) { }
        try { Enum.Parse(t,"128"); return 79; } catch (OverflowException) { }
        try { Enum.GetValues(typeof(string)); return 80; } catch (ArgumentException) { }
        if (Enum.GetName(typeof(Large),Large.Last) != "Last") return 81;
        Status[] state = new Status[2];
        state[1] = Status.Last;
        if (state[0] != Status.Unknown || (int)state[1] != 255) return 82;
        var level = (Level)Enum.Parse(t,args[0],true);
        Console.WriteLine("{0} {1}",level.ToString(), (int)level);
        return (int)level & 63;
    }
}
