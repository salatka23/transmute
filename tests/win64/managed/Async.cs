using System;
using System.Threading.Tasks;

class Async
{
    static string trace = "";
    static async Task<int> Compute(Task<int> gate, int input)
    {
        trace += "A";
        int scale = await gate;
        trace += "C";
        int shifted = await Task.FromResult(input + 7);
        trace += "D";
        await Task.Yield();
        GC.Collect();
        trace += "E";
        return scale * shifted;
    }
    static async Task<int> Fail(Task<int> gate)
    {
        int value = await gate;
        if (value == 1) throw new InvalidOperationException("async error");
        return value;
    }
    static int Main(string[] args)
    {
        int input = int.Parse(args[0]);
        var ready = Task.FromResult(input);
        if (!ready.IsCompleted || ready.Result != input) return 70;
        var gate = new TaskCompletionSource<int>();
        var pending = Compute(gate.Task, input);
        GC.Collect();
        if (trace != "A" || pending.IsCompleted || gate.Task.IsCompleted) return 71;
        trace += "B";
        gate.SetResult(3);
        int result = pending.GetAwaiter().GetResult();
        if (!pending.IsCompleted || pending.Result != result || trace != "ABCDE") return 72;
        if (gate.TrySetResult(9)) return 73;
        try { gate.SetResult(9); return 74; } catch (InvalidOperationException) { }

        var failing = new TaskCompletionSource<int>();
        var failed = Fail(failing.Task);
        if (failed.IsCompleted) return 75;
        failing.SetResult(1);
        try { return failed.GetAwaiter().GetResult(); }
        catch (InvalidOperationException e) { if (e.Message != "async error") return 76; }
        if (!failed.IsFaulted) return 77;
        try { return failed.Result; }
        catch (AggregateException e) { if (!(e.InnerException is InvalidOperationException)) return 78; }

        Console.WriteLine("{0}:{1}", trace, result);
        return result & 63;
    }
}
