// Guess the number: reads the keyboard through the read system call (implemented in the kernel's C#).
using Nekotia.User;

namespace Guess;

public static class Program
{
    public static int Main()
    {
        ulong seed = Time.UptimeMs() * 6364136223846793005UL + 1442695040888963407UL;
        int secret = (int)((seed >> 33) % 100) + 1;
        byte[] line = new byte[64];

        Console.WriteLine(Ansi.Cyan, "I am thinking of a number between 1 and 100.");
        for (int tries = 1; ; tries++)
        {
            Console.Write($"guess #{tries}: ");
            if (Console.ReadLine(line) < 0)
            {
                Console.WriteLine();
                Console.WriteLine($"giving up? it was {secret}.");
                return 1;
            }
            long guess = Tool.ParseNumber(line, -1, 100);
            if (guess < 1 || guess > 100)
                Console.WriteLine(Ansi.Yellow, "a number from 1 to 100, please");
            else if (guess < secret)
                Console.WriteLine("higher");
            else if (guess > secret)
                Console.WriteLine("lower");
            else
            {
                Console.Write(Ansi.Green);
                Console.Write($"yes! {secret} in {tries} tries");
                Console.WriteLine(Ansi.Reset);
                return 0;
            }
        }
    }
}
