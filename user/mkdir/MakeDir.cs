// mkdir DIR… — creates directories.
using Nekotia.User;

namespace MkdirProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length == 0)
        {
            Console.WriteLine("usage: mkdir DIR…");
            return 2;
        }
        int status = 0;
        foreach (string path in args)
        {
            long e = File.CreateDirectory(path);
            if (e < 0)
                status = Tool.Fail("mkdir", path, e);
        }
        return status;
    }
}
