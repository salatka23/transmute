using System;

namespace Owned
{
    // Method, field and string tokens are local to this assembly.
    public sealed class Accumulator
    {
        public static int Calls;
        public int Value;
        static Accumulator() { Calls = 2; }
        public Accumulator(int value) { Value = value; }
        // The two MemberRef forms differ only inside a generic signature.
        public int Visit(Func<string,string> transform, int delta) { return -1024; }
        public int Visit(Func<int,int> transform, int delta)
        {
            ++Calls;
            Value += delta;
            return transform(Value);
        }
    }

    public static class Shared
    {
        public static T Identity<T>(T value) { return value; }
        public static int Read(Accumulator value) { return value.Value; }
        public static int Select(int value) { return 7 * value - 2; }
        public static string Select(string value) { return value + " + DLL"; }
        public static void Check(int n)
        {
            if (n < 0) throw new InvalidOperationException("negative");
        }
    }
}
