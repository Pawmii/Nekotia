// cp FROM TO — copies a file (TO may be a directory to copy into); works across volumes (/tmp ↔ /mnt).
using Nekotia.User;

namespace CpProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length != 2)
        {
            Console.WriteLine("usage: cp FROM TO");
            return 2;
        }
        string source = args[0];
        long result = Tool.CopyFile(source, args[1]);
        return result < 0 ? Tool.Fail("cp", source, result) : 0;
    }
}
