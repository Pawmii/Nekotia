// head [-n N] [FILE] — the first N lines (default 10) of a file or stdin.
using Nekotia;
using Nekotia.User;

namespace HeadProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        long count = 10;
        int i = 0;
        if (i + 1 < args.Length && Str.Equals(args[i], "-n"))
        {
            count = Tool.ParseNumber(args[i + 1], 0);
            i += 2;
        }
        int fd = Tool.OpenInput(args, i);
        if (fd < 0)
            return Tool.Fail("head", args[i], fd);
        LineReader reader = default;
        reader.Open(fd);
        byte[] line = new byte[LineReader.Size];
        for (long n = 0; n < count && reader.Next(line) >= 0; n++)
            Console.WriteLine(line);
        return 0;   // closing stdin here is what tells a writer upstream to stop (broken pipe)
    }
}
