using System;

// Force each boundary through a non-constant CIL operand. Casts truncate
// floating values before the destination range check, and .un interprets a
// high-bit source as unsigned even for a signed destination.
class Checked
{
    static int Limits(int one)
    {
        checked
        {
            uint step = (uint)one;
            long delta = one;
            ulong stride = step;
            try { return uint.MaxValue + step == 0 ? 70 : 71; } catch (OverflowException) { }
            try { return (step - 1u) - step == 0 ? 72 : 73; } catch (OverflowException) { }
            try { return 0x80000000u * (step + 1) == 0 ? 74 : 75; } catch (OverflowException) { }
            try { return long.MaxValue + delta == 0 ? 76 : 77; } catch (OverflowException) { }
            try { return long.MinValue - delta == 0 ? 78 : 79; } catch (OverflowException) { }
            try { return long.MinValue * -delta == 0 ? 80 : 81; } catch (OverflowException) { }
            try { return ulong.MaxValue + stride == 0 ? 82 : 83; } catch (OverflowException) { }
            try { return (stride - 1UL) - stride == 0 ? 84 : 85; } catch (OverflowException) { }
            try { return (1UL << 63) * (stride + 1) == 0 ? 86 : 87; } catch (OverflowException) { }
            if ((ulong.MaxValue - stride) + stride != ulong.MaxValue) return 88;
            if ((long.MinValue + delta) - delta != long.MinValue) return 89;
            if ((uint.MaxValue - step) * step != 0xfffffffeu) return 90;
            if (0x7fffffffffffffffUL * (stride + 1) != ulong.MaxValue - 1) return 91;

            uint high = 0x7fffffffu + step;
            try { return (int)high == 0 ? 92 : 93; } catch (OverflowException) { }
            try { return (byte)high == 0 ? 94 : 95; } catch (OverflowException) { }
            ulong large = (ulong)long.MaxValue + stride;
            try { return (long)large == 0 ? 96 : 97; } catch (OverflowException) { }
            try { return (uint)large == 0 ? 98 : 99; } catch (OverflowException) { }
            try { return (ulong)(-delta) == 0 ? 100 : 101; } catch (OverflowException) { }
            try { return (int)((long)int.MaxValue + delta) == 0 ? 102 : 103; } catch (OverflowException) { }
            double number = one;
            if ((int)(number - 2.75) != -1 || (byte)(254.9 + number) != 255) return 104;
            try { return (int)(number * double.NaN) == 0 ? 105 : 106; } catch (OverflowException) { }
            try { return (ulong)(number / 0.0) == 0 ? 107 : 108; } catch (OverflowException) { }
            try { return (long)(number * 18446744073709551616.0) == 0 ? 109 : 110; }
            catch (OverflowException) { }
        }
        return 0;
    }

    static int Main(string[] args)
    {
        int failure = Limits(args.Length);
        if (failure != 0) return failure;
        int n = int.Parse(args[0]);
        int mask = 0;
        checked
        {
            try { if ((byte)n != n) return 111; mask |= 1; } catch (OverflowException) { }
            try { if ((sbyte)n != n) return 112; mask |= 2; } catch (OverflowException) { }
            try { if ((short)n != n) return 113; mask |= 4; } catch (OverflowException) { }
            try { if ((ushort)n != n) return 114; mask |= 8; } catch (OverflowException) { }
            try { if ((uint)n != (long)n) return 115; mask |= 16; } catch (OverflowException) { }
            try { if (n + 1 != (long)n + 1) return 116; mask |= 32; } catch (OverflowException) { }
            try { if (n - 1 != (long)n - 1) return 117; mask |= 64; } catch (OverflowException) { }
            try { if (n * 3 != (long)n * 3) return 118; mask |= 128; } catch (OverflowException) { }
        }
        Console.WriteLine("checked {0}", mask);
        return mask & 63;
    }
}
