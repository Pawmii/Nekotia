// grep [-v] [-i] [-c] PATTERN [FILE…] — lines containing PATTERN (a plain substring), from files or stdin.
using Nekotia;
using Nekotia.User;

namespace GrepProgram;

public static class Program
{
    static bool _invert, _ignoreCase, _count;

    public static int Main(string[] args)
    {
        int i = 0;
        while (i < args.Length && Str.StartsWith(args[i], "-") && !Str.Equals(args[i], "-"))
        {
            for (int j = 1; j < (int)Str.Length(args[i]); j++)
            {
                byte flag = Str.ByteAt(args[i], j);
                if (flag == 'v') _invert = true;
                else if (flag == 'i') _ignoreCase = true;
                else if (flag == 'c') _count = true;
                else return Usage();
            }
            i++;
        }
        if (i >= args.Length)
            return Usage();
        string needle = args[i++];
        byte[] pattern = new byte[(int)Str.Length(needle)];
        Utf8.Copy(needle, pattern);
        bool multiple = args.Length - i > 1;
        long matches = 0;
        int status = 0;
        if (i >= args.Length)
            matches += Search(0, pattern, null);
        for (; i < args.Length; i++)
        {
            int fd = File.Open(args[i], File.Read);
            if (fd < 0)
            {
                status = Tool.Fail("grep", args[i], fd);
                continue;
            }
            matches += Search(fd, pattern, multiple ? args[i] : null);
            File.Close(fd);
        }
        if (_count)
            Console.WriteLine($"{matches}");
        return status != 0 ? 2 : matches > 0 ? 0 : 1;
    }

    static int Usage()
    {
        Console.WriteLine("usage: grep [-v] [-i] [-c] PATTERN [FILE…]   (-v: non-matching, -i: any case, -c: count)");
        return 2;
    }

    static byte Lower(byte c) => c >= 'A' && c <= 'Z' ? (byte)(c + 32) : c;

    static bool Contains(byte[] line, byte[] pattern)
    {
        if (pattern.Length == 0)
            return true;
        for (int i = 0; i <= line.Length - pattern.Length && line[i] != 0; i++) {
            int j = 0;
            while (j < pattern.Length && line[i + j] != 0) {
                byte a = line[i + j], b = pattern[j];
                if (_ignoreCase ? Lower(a) != Lower(b) : a != b)
                    break;
                j++;
            }
            if (j == pattern.Length)
                return true;
        }
        return false;
    }

    static long Search(int fd, byte[] pattern, string name)
    {
        LineReader reader = default;
        reader.Open(fd);
        byte[] line = new byte[LineReader.Size];
        long matches = 0;
        while (reader.Next(line) >= 0)
        {
            if (Contains(line, pattern) == _invert)
                continue;
            matches++;
            if (_count)
                continue;
            if (name != null)
            {
                Console.Write(Ansi.Magenta);
                Console.Write(name);
                Console.Write(Ansi.Reset);
                Console.Write(":");
            }
            Console.WriteLine(line);
        }
        return matches;
    }
}
