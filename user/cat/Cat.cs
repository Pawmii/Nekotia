// cat [FILE…] — copies files (or, without arguments, its standard input) to standard output.
using Nekotia.User;

namespace CatProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length == 0)
            return Copy(0, "stdin");
        int status = 0;
        foreach (string path in args)
        {
            int fd = File.Open(path, File.Read);
            if (fd < 0)
            {
                status = Tool.Fail("cat", path, fd);
                continue;
            }
            status |= Copy(fd, path);
            File.Close(fd);
        }
        return status;
    }

    static int Copy(int fd, string name)
    {
        byte[] buffer = new byte[4096];
        while (true) {
            long n = File.ReadBytes(fd, buffer);
            if (n <= 0)
                return n < 0 ? Tool.Fail("cat", name, n) : 0;
            long result = File.WriteAll(1, buffer, n);
            if (result < 0)
                return Tool.Fail("cat", "stdout", result);
        }
    }
}
