// mv FROM TO — renames or moves a file or directory (TO may be a directory to move into); files also across volumes.
using Nekotia.User;

namespace MvProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length != 2)
        {
            Console.WriteLine("usage: mv FROM TO");
            return 2;
        }
        string source = args[0];
        long result = Tool.MoveFile(source, args[1]);
        return result < 0 ? Tool.Fail("mv", source, result) : 0;
    }
}
