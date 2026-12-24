// kill [-SIGNAL] PID… — sends a signal (default TERM: the program may clean up; -9 / -KILL cannot be caught).
// SIGNAL is a number or one of INT, KILL, USR1, USR2, PIPE, TERM.
using Nekotia;
using Nekotia.User;

namespace KillProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length == 0)
        {
            Console.WriteLine("usage: kill [-SIGNAL] PID…   (pids: ps; SIGNAL: number, INT, KILL, USR1, USR2, PIPE, TERM)");
            return 2;
        }
        int first = 0;
        int sig = Signal.Term;
        string firstArg = args[0];
        if (Str.StartsWith(firstArg, "-"))
        {
            sig = SignalNumber(firstArg);
            if (sig <= 0)
            {
                Console.WriteLine("kill: unknown signal");
                return 2;
            }
            first = 1;
        }
        int failed = 0;
        for (int i = first; i < args.Length; i++)
        {
            long pid = Tool.ParseNumber(args[i], -1, uint.MaxValue);
            if (pid <= 0 || Signal.Send((uint)pid, sig) != 0)
            {
                Console.Write("kill: no process ");
                Console.Write(args[i]);
                Console.WriteLine();
                failed++;
            }
        }
        return failed == 0 ? 0 : 1;
    }

    static int SignalNumber(string s)
    {
        if (Str.Equals(s, "-INT")) return Signal.Int;
        if (Str.Equals(s, "-KILL")) return Signal.Kill;
        if (Str.Equals(s, "-USR1")) return Signal.Usr1;
        if (Str.Equals(s, "-USR2")) return Signal.Usr2;
        if (Str.Equals(s, "-PIPE")) return Signal.Pipe;
        if (Str.Equals(s, "-TERM")) return Signal.Term;
        long n = Tool.ParseNumber(s, -1, 31, 1);
        return n > 0 && n <= 31 ? (int)n : -1;
    }
}
