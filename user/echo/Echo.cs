// echo ARGS… — prints its arguments separated by spaces.
using Nekotia.User;

namespace EchoProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        for (int i = 0; i < args.Length; i++)
        {
            if (i > 0)
                Console.WriteChar((byte)' ');
            Console.Write(args[i]);
        }
        Console.WriteLine();
        return 0;
    }
}
