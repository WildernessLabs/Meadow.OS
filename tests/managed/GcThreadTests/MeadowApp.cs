using System;
using System.Diagnostics;
using System.Threading;
using System.Threading.Tasks;
using Meadow;
using Meadow.Devices;

/// <summary>
/// Starts named threads from several threads while another thread collects.
///
/// A named thread takes its own lock as it starts, and Thread.Start() holds that lock while it waits
/// for the thread.  A collection can therefore suspend the starter while the new thread waits for the
/// lock.  The collector must accept the new thread as stopped; if it does not, every managed thread
/// stops for ever, this app prints nothing more and the test runner reports a timeout.
/// </summary>
public class MeadowApp : App<F7CoreComputeV2>
{
    private const int TestSeconds = 60;
    private const int ReportMilliseconds = 5000;
    private const int JoinMilliseconds = 10000;
    private const int StarterCount = 4;
    private const int CollectorGarbageBytes = 20000;

    private static int started;
    private static int finished;
    private static int collections;
    private static volatile bool stop;
    private static object sink;

    /// <summary>
    /// Start one short thread after another.  The small allocations vary the heap, and so the
    /// alignment of the thread stacks, which come from the same heap.
    /// </summary>
    private static void StartThreads(int seed)
    {
        var random = new Random(seed);
        var held = new byte[8][];
        while (!stop)
        {
            held[random.Next(held.Length)] = new byte[random.Next(16, 3000)];
            var thread = new Thread(() => Interlocked.Increment(ref finished)) { Name = $"start{seed}", IsBackground = true };
            thread.Start();
            Interlocked.Increment(ref started);
            thread.Join();
        }
        sink = held;
    }

    /// <summary>
    /// Collect the nursery over and over.
    /// </summary>
    private static void Collect()
    {
        while (!stop)
        {
            sink = new byte[CollectorGarbageBytes];
            GC.Collect(0);
            Interlocked.Increment(ref collections);
            Thread.Sleep(1);
        }
    }

    public override async Task Run()
    {
        Console.WriteLine("TESTRUN BEGIN gcthreadtests 1");
        var clock = Stopwatch.StartNew();
        var threads = new Thread[StarterCount + 1];
        for (int i = 0; i < StarterCount; i++)
        {
            int seed = i + 1;
            threads[i] = new Thread(() => StartThreads(seed)) { IsBackground = true };
        }
        threads[StarterCount] = new Thread(Collect) { IsBackground = true };
        foreach (var thread in threads)
        {
            thread.Start();
        }

        while (clock.Elapsed.TotalSeconds < TestSeconds)
        {
            await Task.Delay(ReportMilliseconds);
            Console.WriteLine($"TESTRUN INFO progress ms={clock.ElapsedMilliseconds} started={started} finished={finished} collections={collections}");
        }

        stop = true;
        bool joined = true;
        foreach (var thread in threads)
        {
            joined &= thread.Join(JoinMilliseconds);
        }
        bool passed = joined && (started > 0) && (collections > 0) && (started == finished);
        Console.WriteLine($"TESTRUN CASE gcthread.start_during_collection {(passed ? "PASS" : "FAIL")} {clock.ElapsedMilliseconds} started={started} finished={finished} collections={collections} joined={joined}");
        Console.WriteLine($"TESTRUN END failures={(passed ? 0 : 1)} cases=1");
        await Task.Delay(Timeout.Infinite);
    }
}
