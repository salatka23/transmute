using System;
using System.Runtime.CompilerServices;

sealed class InputError : Exception
{
    public InputError(string message) : base(message) { }
}

class Diagnostics
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Origin(string message)
    {
        throw new InputError(message);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Through(string message, bool reset)
    {
        try { Origin(message); }
        catch (InputError e)
        {
            GC.Collect();
            if (reset) throw e;
            throw;
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Wrap(string message, bool reset)
    {
        try { Through(message, reset); }
        catch (Exception e) { throw new InvalidOperationException("outer", e); }
    }

    static int Main(string[] args)
    {
        var plain = new Exception("Ω");
        if (plain.StackTrace != null || plain.ToString() != "System.Exception: Ω" ||
            plain.GetBaseException() != plain) return 91;

        bool reset = args[0] == "reset";
        try { Wrap(args[1], reset); }
        catch (InvalidOperationException e)
        {
            GC.Collect();
            var cause = e.GetBaseException();
            if (cause != e.InnerException || !(cause is InputError) || cause.Message != args[1]) return 92;
            var inner = cause.StackTrace;
            if (inner.Contains("Diagnostics.Origin") == reset) return 93;
            if (!inner.Contains("Diagnostics.Through") || !inner.Contains("Diagnostics.Wrap") ||
                inner.Contains("Diagnostics.Main")) return 94;
            if (!e.StackTrace.Contains("Diagnostics.Wrap") || !e.StackTrace.Contains("Diagnostics.Main")) return 95;
            string diagnostic = String.Format("{0}", e);
            if (!diagnostic.StartsWith("System.InvalidOperationException: outer", StringComparison.Ordinal) ||
                !diagnostic.Contains("InputError: " + args[1]) ||
                !diagnostic.Contains("Diagnostics.Through") || !diagnostic.Contains("Diagnostics.Main")) return 96;
            Console.WriteLine("{0}:{1}:{2}", args[0], e.Message, cause.Message);
            return 0;
        }
        return 97;
    }
}
