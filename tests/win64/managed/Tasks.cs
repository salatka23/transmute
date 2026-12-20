using System;
using System.Threading.Tasks;
using System.Collections.Generic;

// Completion order differs from argument order. The same task appears twice.
class Tasks
{
    static async Task<int> Score(Task<int> first, Task<int> second, int input)
    {
        Task<int[]> group = Task.WhenAll(second, first, second);
        int[] values = await group.ConfigureAwait(false);
        GC.Collect();
        await Task.WhenAll(new Task[] { first, second }).ConfigureAwait(true);
        await Task.Delay(0).ConfigureAwait(false);
        if (values.Length != 3 || !group.IsCompleted) return -1;
        int total = 0;
        foreach (int value in values) total = total * 31 + value;
        return total + input;
    }

    static async Task<int> Forward(Task<int> task)
    {
        return await task.ConfigureAwait(false);
    }

    static int Main(string[] args)
    {
        int input = int.Parse(args[0]);
        var first = new TaskCompletionSource<int>();
        var second = new TaskCompletionSource<int>();
        Task<int> result = Score(first.Task, second.Task, input);
        Task plain = Task.WhenAll(new Task[] { first.Task, second.Task });
        if (result.IsCompleted || plain.IsCompleted) return 70;
        first.SetResult(input);
        if (result.IsCompleted || plain.IsCompleted) return 71;
        GC.Collect();
        second.SetResult(input + 7);
        plain.Wait();
        int answer = result.GetAwaiter().GetResult();
        if (answer != 994 * input + 6734 || !plain.IsCompleted) return 72;
        var list = new List<Task<int>> { second.Task, first.Task };
        int[] fromList = Task.WhenAll(list).Result;
        if (fromList.Length != 2 || fromList[0] != input + 7 || fromList[1] != input) return 92;
        if (!Task.WhenAll(new Task[0]).IsCompleted || Task.WhenAll(new Task<int>[0]).Result.Length != 0)
            return 73;
        try { Task.WhenAll((Task[])null); return 74; } catch (ArgumentNullException) { }
        try { Task.WhenAll(new Task[] { plain, null }); return 75; } catch (ArgumentException) { }
        try { Task.Delay(-2); return 76; } catch (ArgumentOutOfRangeException) { }

        var canceled = new TaskCompletionSource<int>();
        var failed = new TaskCompletionSource<int>();
        var combined = Task.WhenAll(canceled.Task, failed.Task);
        if (!canceled.TrySetCanceled() || canceled.TrySetCanceled()) return 77;
        if (!canceled.Task.IsCanceled || canceled.Task.IsFaulted || canceled.Task.Exception != null ||
            combined.IsCompleted) return 78;
        try { canceled.Task.GetAwaiter().GetResult(); return 79; }
        catch (TaskCanceledException) { }
        try { canceled.Task.Wait(); return 80; }
        catch (AggregateException e) { if (!(e.InnerException is OperationCanceledException)) return 81; }
        var canceledGroup = Task.WhenAll(first.Task, canceled.Task);
        if (!canceledGroup.IsCanceled || canceledGroup.IsFaulted) return 82;
        try { canceledGroup.GetAwaiter().GetResult(); return 83; }
        catch (OperationCanceledException) { }
        failed.SetException(new InvalidOperationException("batch error"));
        if (!combined.IsFaulted || combined.IsCanceled || combined.Exception.InnerException.Message != "batch error")
            return 84;
        try { combined.GetAwaiter().GetResult(); return 85; }
        catch (InvalidOperationException e) { if (e.Message != "batch error") return 86; }
        if (!Forward(canceled.Task).IsCanceled) return 87;
        var explicitFault = new TaskCompletionSource<int>();
        explicitFault.SetException(new OperationCanceledException());
        if (!explicitFault.Task.IsFaulted || explicitFault.Task.IsCanceled) return 88;

        // Both components fault. Await unwraps the first argument's failure
        // even though the second was completed first on this CLI profile.
        var left = new TaskCompletionSource<int>();
        var right = new TaskCompletionSource<int>();
        var ordered = Task.WhenAll(left.Task, right.Task);
        right.SetException(new ArgumentException("right"));
        if (ordered.IsCompleted) return 89;
        left.SetException(new InvalidOperationException("left"));
        var errors = ordered.Exception.InnerExceptions;
        if (errors.Count != 2 || errors[0].Message != "left" || errors[1].Message != "right") return 93;
        try { ordered.GetAwaiter().GetResult(); return 90; }
        catch (InvalidOperationException e) { if (e.Message != "left") return 91; }

        Console.WriteLine("batch {0}", answer);
        return answer & 63;
    }
}
