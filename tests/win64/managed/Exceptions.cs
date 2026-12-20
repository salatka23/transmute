using System;

// Filters must run during search, before finally unwinds the inner call.
// Returning from a using block and rethrowing from a filter handler both
// exercise cleanup paths that plain try/catch programs cannot distinguish.
class Exceptions
{
    static int trace;
    static void Record(int digit) { trace = trace * 10 + digit; }
    sealed class Resource : IDisposable
    {
        public void Dispose() { Record(3); }
    }

    static bool Select(InvalidOperationException error, int n)
    {
        Record(2);
        return n < 0 && error.Message == "bad";
    }

    static int Work(int n)
    {
        using (new Resource())
        {
            Record(1);
            if (n <= 0) throw new InvalidOperationException("bad");
            return 120 / n;
        }
    }

    static int Dispatch(int n)
    {
        try { return Work(n); }
        catch (InvalidOperationException error) when (Select(error, n))
        {
            Record(4);
            throw;
        }
        finally { Record(5); }
    }

    public static int Main(string[] args)
    {
        int result = -1;
        try
        {
            result = Dispatch(Int32.Parse(args[0]));
            Record(6);
        }
        catch (InvalidOperationException error)
        {
            Record(7);
            Console.WriteLine(error.Message);
        }
        finally { Record(8); }
        Console.WriteLine("{0}:{1}", result, trace);
        return (result ^ trace) & 127;
    }
}
