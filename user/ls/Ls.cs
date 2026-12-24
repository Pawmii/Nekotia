// ls [PATH…] — lists directories (names, then sizes); a file path prints just that file.
using Nekotia;
using Nekotia.User;

namespace LsProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length == 0)
            return List(".", false);
        int status = 0;
        foreach (string path in args)
            status |= List(path, args.Length > 1);
        return status;
    }

    static int List(string path, bool heading)
    {
        FileStat st = default;
        long e = File.Stat(path, out st);
        if (e < 0)
            return Tool.Fail("ls", path, e);
        if (st.Type != (byte)NodeType.Directory)
        {
            Console.Write(path);
            Console.WriteLine($"  {st.Size:size}");
            return 0;
        }
        int fd = File.Open(path, File.Read);
        if (fd < 0)
            return Tool.Fail("ls", path, fd);
        if (heading)
        {
            Console.Write(path);
            Console.WriteLine(":");
        }
        DirEntry entry = default;
        uint n = 0;
        for (uint i = 0; File.ReadDirectory(fd, i, out entry) == 1; i++)
        {
            if (entry.Type == (byte)NodeType.Directory)
                Console.Write(Ansi.Blue);
            else if (entry.Type == (byte)NodeType.Device)
                Console.Write(Ansi.Yellow);
            int width = Console.WriteName(ref entry);
            if (entry.Type == (byte)NodeType.Directory) {
                Console.Write("/");
                width++;
            }
            Console.Write(Ansi.Reset);
            for (int pad = width; pad < 20; pad++)
                Console.WriteChar((byte)' ');
            if (entry.Type == (byte)NodeType.Directory && entry.Size == 1)
                Console.WriteLine("1 entry");
            else if (entry.Type == (byte)NodeType.Directory)
                Console.WriteLine($"{entry.Size} entries");
            else if (entry.Type == (byte)NodeType.Device)
                Console.WriteLine("device");
            else
                Console.WriteLine($"{entry.Size:size}");
            n++;
        }
        File.Close(fd);
        if (n == 0)
            Console.WriteLine(Ansi.Gray, "(empty)");
        return 0;
    }
}
