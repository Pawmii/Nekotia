// The smallest tour of user mode: arguments, system calls, the heap and floating point — all in ring 3.
using Nekotia;
using Nekotia.User;

namespace Hello;

public static class Program
{
    public static int Main(string[] args)
    {
        Console.WriteLine(Ansi.Cyan, "Hello from ring 3!");
        Console.WriteLine($"I am a C# program running as process {Process.Id()}, {Time.UptimeMs()} ms after boot.");

        Console.Write($"arguments: {args.Length}");
        for (int i = 0; i < args.Length; i++)
        {
            Console.Write(i == 0 ? " — " : ", ");
            Console.Write(args[i]);
        }
        Console.WriteLine();

        ulong[] squares = new ulong[10000];
        for (int i = 0; i < squares.Length; i++)
            squares[i] = (ulong)i * (ulong)i;
        ulong sum = 0;
        foreach (ulong square in squares)
            sum += square;
        Console.WriteLine($"sum of 10000 squares: {sum} (my heap: {Memory.TotalBytes():size})");

        Console.WriteLine($"sqrt(2) = {Maths.Sqrt(2.0)}, e = {Maths.Exp(1.0)}");
        return 0;
    }
}
