// rm PATH… — removes files and empty directories.
using Nekotia.User;

namespace RmProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length == 0)
        {
            Console.WriteLine("usage: rm PATH…   (files and empty directories)");
            return 2;
        }
        int status = 0;
        foreach (string path in args)
        {
            long e = File.Delete(path);
            if (e < 0)
                status = Tool.Fail("rm", path, e);
        }
        return status;
    }
}
