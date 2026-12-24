// wc [FILE…] — lines, words and bytes of files or stdin.
using Nekotia.User;

namespace WcProgram;

public static class Program
{
    static ulong _lines, _words, _bytes;

    public static int Main(string[] args)
    {
        if (args.Length == 0)
        {
            Count(0);
            Report(_lines, _words, _bytes, null);
            return 0;
        }
        ulong tl = 0, tw = 0, tb = 0;
        int status = 0;
        foreach (string path in args)
        {
            int fd = File.Open(path, File.Read);
            if (fd < 0)
            {
                status = Tool.Fail("wc", path, fd);
                continue;
            }
            _lines = _words = _bytes = 0;
            Count(fd);
            File.Close(fd);
            Report(_lines, _words, _bytes, path);
            tl += _lines;
            tw += _words;
            tb += _bytes;
        }
        if (args.Length > 1)
            Report(tl, tw, tb, "total");
        return status;
    }

    static void Count(int fd)
    {
        byte[] buffer = new byte[4096];
        bool inWord = false;
        while (true)
        {
            long n = File.ReadBytes(fd, buffer);
            if (n <= 0)
                return;
            _bytes += (ulong)n;
            for (int i = 0; i < n; i++)
            {
                byte c = buffer[i];
                if (c == '\n')
                    _lines++;
                bool space = c == ' ' || c == '\n' || c == '\t' || c == '\r';
                if (!space && !inWord)
                    _words++;
                inWord = !space;
            }
        }
    }

    static void Column(ulong v)
    {
        int digits = 1;
        for (ulong x = v; x >= 10; x /= 10)
            digits++;
        for (int i = digits; i < 8; i++)
            Console.WriteChar((byte)' ');
        Console.WriteDec(v);
    }

    static void Report(ulong lines, ulong words, ulong bytes, string name)
    {
        Column(lines);
        Column(words);
        Column(bytes);
        if (name != null)
        {
            Console.Write(" ");
            Console.Write(name);
        }
        Console.WriteLine();
    }
}
