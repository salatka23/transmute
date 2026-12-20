using System;

// Runtime faults must participate in the same typed search as explicit
// throws. A failing type initializer must run only once, even after catch.
class Faults
{
    static int starts;
    sealed class Failure : Exception
    {
        public readonly int Code;
        public Failure(int code) : base("failed") { Code = code; }
    }

    sealed class Broken
    {
        public static int Value;
        static Broken()
        {
            Value = ++starts;
            throw new Failure(93);
        }
    }

    static int Probe(int n, int[] data)
    {
        switch (n)
        {
            case 0: return data[0] / n;
            case 1: return data[n];
            case 2:
                object[] names = new string[1];
                names[0] = data;
                return 0;
            case 3: return ((string)(object)data).Length;
            case 4: return (new string[1])[0].Length;
            case 5: return Int32.Parse("bad");
            case 6: return Int32.Parse("2147483648");
            case 7: throw new Failure(57);
            case 8: return Broken.Value;
            case 9:
                try { throw new Failure(91); }
                finally { throw new InvalidOperationException("supersede"); }
            case 10: return Int32.Parse(null);
            default: return n;
        }
    }

    static int Classify(int n)
    {
        try { return Probe(n, new int[1]); }
        catch (OverflowException) { return 16; }
        catch (ArithmeticException) { return 10; }
        catch (IndexOutOfRangeException) { return 11; }
        catch (ArrayTypeMismatchException) { return 12; }
        catch (InvalidCastException) { return 13; }
        catch (NullReferenceException) { return 14; }
        catch (FormatException) { return 15; }
        catch (Failure e) { return e.Message == "failed" ? e.Code : -1; }
        catch (TypeInitializationException e) { return ((Failure)e.InnerException).Code; }
        catch (InvalidOperationException e) { return e.Message == "supersede" ? 19 : -1; }
        catch (ArgumentNullException) { return 20; }
        catch (Exception) { return -2; }
    }

    public static int Main(string[] args)
    {
        int n = Int32.Parse(args[0]);
        int first = Classify(n), second = Classify(n);
        Console.WriteLine("{0},{1},{2}", first, second, starts);
        return (first + second + starts) & 127;
    }
}
