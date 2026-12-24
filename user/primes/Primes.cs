// primes [N] [THREADS] — counts the primes below N (default 2 000 000) with 1 thread, then with THREADS
// (default 4) threads sharing the work, and prints the speed-up: the threads really run on several CPUs.
using Nekotia.User;

namespace PrimesProgram;

public static class Program
{
    const int MaxThreads = 16;
    const long Chunk = 10000;

    static long _limit;
    static long _next, _found;

    public static int Main(string[] args)
    {
        _limit = args.Length > 0 ? Tool.ParseNumber(args[0], 2000000, 10000000000) : 2000000;
        long threads = args.Length > 1 ? Tool.ParseNumber(args[1], 4) : 4;
        if (threads < 1) threads = 1;
        if (threads > MaxThreads) threads = MaxThreads;

        ulong single = Run(1);
        long count = Atomic.Load(ref _found);
        ulong parallel = Run((int)threads);
        Console.WriteLine($"{count} primes below {_limit}");
        Console.WriteLine($"1 thread: {single} ms, {threads} threads: {parallel} ms — x{(double)single / (parallel == 0 ? 1 : parallel):F2}");
        return Atomic.Load(ref _found) == count ? 0 : 1;
    }

    static unsafe ulong StartWorker() => Thread.Start(&Work);

    static ulong Run(int threads)
    {
        Atomic.Store(ref _next, 2);
        Atomic.Store(ref _found, 0);
        ulong start = Time.UptimeMs();
        ulong[] handles = new ulong[threads];
        for (int i = 1; i < threads; i++)
            handles[i] = StartWorker();
        Work(0);   // the main thread works too
        for (int i = 1; i < threads; i++)
            Thread.Join(handles[i]);
        return Time.UptimeMs() - start;
    }

    static void Work(ulong unused)
    {
        while (true) {
            long from = Atomic.Add(ref _next, Chunk) - Chunk;
            if (from >= _limit)
                return;
            long to = from + Chunk < _limit ? from + Chunk : _limit;
            long found = 0;
            for (long n = from; n < to; n++)
                if (IsPrime(n))
                    found++;
            Atomic.Add(ref _found, found);
        }
    }

    static bool IsPrime(long n)
    {
        if (n < 2) return false;
        if (n % 2 == 0) return n == 2;
        for (long d = 3; d * d <= n; d += 2)
            if (n % d == 0)
                return false;
        return true;
    }
}
