namespace Nekotia.User;

/// <summary>Path strings (NUL-terminated UTF-8, '/'-separated).</summary>
public static unsafe class Path
{
    /// <summary>The part after the last '/' (points into <paramref name="path"/>).</summary>
    public static byte* BaseName(byte* path)
    {
        byte* name = path;
        for (byte* c = path; *c != 0; c++)
        {
            if (*c == '/' && c[1] != 0)
                name = c + 1;
        }
        return name;
    }

    /// <summary><paramref name="directory"/> + "/" + <paramref name="name"/> into <paramref name="output"/> (truncated to fit).</summary>
    public static void Join(byte* directory, byte* name, byte* output, int capacity)
    {
        int n = 0;
        for (byte* d = directory; *d != 0 && n < capacity - 2; d++)
            output[n++] = *d;
        if (n > 0 && output[n - 1] != '/')
            output[n++] = (byte)'/';
        for (byte* c = name; *c != 0 && *c != '/' && n < capacity - 1; c++)
            output[n++] = *c;
        output[n] = 0;
    }
}

/// <summary>Helpers shared by the command-line tools in user/.</summary>
public static unsafe class Tool
{
    /// <summary>Unsigned decimal with optional surrounding spaces. Rejects overflow and trailing junk.</summary>
    public static long ParseNumber(string text, long fallback, long max = long.MaxValue, int start = 0)
    {
        if (text == null || start < 0)
            return fallback;
        nuint length = Str.Length(text);
        if ((nuint)start >= length || length > int.MaxValue)
            return fallback;
        return ParseNumber(Str.Bytes(text) + start, (int)length - start, fallback, max);
    }

    public static long ParseNumber(byte[] text, long fallback, long max = long.MaxValue)
    {
        fixed (byte* p = text) {
            return ParseNumber(p, text.Length, fallback, max);
        }
    }

    static long ParseNumber(byte* text, int length, long fallback, long max)
    {
        int i = 0;
        while (i < length && text[i] == ' ')
            i++;
        if (max < 0 || i == length || text[i] < '0' || text[i] > '9')
            return fallback;
        long value = 0;
        while (i < length && text[i] >= '0' && text[i] <= '9') {
            int digit = text[i++] - '0';
            if (value > max / 10 || (value == max / 10 && digit > max % 10))
                return fallback;
            value = value * 10 + digit;
        }
        while (i < length && text[i] == ' ')
            i++;
        return i == length || text[i] == 0 ? value : fallback;
    }

    public static int Fail(string tool, string path, long error) => Fail(tool, Str.Bytes(path), error);
    public static int Fail(string tool, long error) => Fail(tool, (byte*)null, error);

    /// <summary>Prints "TOOL: PATH: error text" in red and returns exit code 1.</summary>
    public static int Fail(string tool, byte* path, long error)
    {
        Console.Write(Ansi.Red);
        Console.Write(tool);
        Console.Write(": ");
        if (path != null)
        {
            Console.Write(path);
            Console.Write(": ");
        }
        Console.Write(Process.ErrorText(error));
        Console.WriteLine(Ansi.Reset);
        return 1;
    }

    /// <summary>Copy or move to a file or into a directory. Resolve the destination before opening it.</summary>
    public static long CopyFile(string from, string to) => Transfer(from, to, false);
    public static long MoveFile(string from, string to) => Transfer(from, to, true);

    static long Transfer(string from, string to, bool move)
    {
        byte* source = Str.Bytes(from);
        byte* target = Str.Bytes(to);
        byte* joined = stackalloc byte[File.MaxPath];
        if (File.IsDirectory(target)) {
            byte* name = Path.BaseName(source);
            int n = (int)Str.Length(target);
            int slash = n > 0 && target[n - 1] != '/' ? 1 : 0;
            if (n + slash + (int)Str.Length(name) >= File.MaxPath)
                return Process.ErrNameTooLong;
            Path.Join(target, name, joined, File.MaxPath);
            target = joined;
        }
        if (move) {
            long result = File.Rename(source, target);
            if (result != Process.ErrNotSupported || File.IsDirectory(source))
                return result;
        }
        if (File.IsDirectory(source))
            return Process.ErrIsDirectory;
        long copied = CopyFile(source, target);
        return move && copied == 0 ? File.Delete(source) : copied;
    }

    /// <summary>Copies the file <paramref name="from"/> to <paramref name="to"/> (created or replaced). 0 or an error.</summary>
    public static long CopyFile(byte* from, byte* to)
    {
        byte[] buffer = new byte[16384];
        int src = File.Open(from, File.Read);
        if (src < 0)
            return src;
        FileStat original = default, existing = default;
        if (File.Stat(src, out original) == 0 && File.Stat(to, out existing) == 0 && original.Id == existing.Id) {
            File.Close(src);
            return Process.ErrBadArgument;
        }
        int dst = File.Open(to, File.Write | File.Create | File.Truncate);
        if (dst < 0)
        {
            File.Close(src);
            return dst;
        }
        long result;
        while ((result = File.ReadBytes(src, buffer)) > 0) {
            result = File.WriteAll(dst, buffer, result);
            if (result < 0)
                break;
        }
        File.Close(src);
        File.Close(dst);
        return result;
    }

    public static int OpenInput(string[] args, int index)
    {
        return (uint)index >= (uint)args.Length || Str.Equals(args[index], "-") ? 0 : File.Open(args[index], File.Read);
    }

    /// <summary>Opens argv[index] for reading, or returns 0 (stdin) when there is no such argument or it is "-".</summary>
    public static int OpenInput(int argc, byte** argv, int index)
    {
        if (index >= argc || Str.Equals(argv[index], "-"))
            return 0;
        return File.Open(argv[index], File.Read);
    }
}

/// <summary>Reads a file descriptor line by line (lines longer than the destination are truncated).</summary>
public unsafe struct LineReader
{
    int _fd;
    fixed byte _buffer[Size];
    int _length;
    int _position;
    bool _end;

    public const int Size = 4096;

    public void Open(int fd)
    {
        _fd = fd;
        _length = 0;
        _position = 0;
        _end = false;
    }

    public void Close() { _end = true; _position = _length; }

    public long Next(byte[] line)
    {
        fixed (byte* p = line) {
            return Next(p, line.Length);
        }
    }

    /// <summary>Copies the next line (without '\n', NUL-terminated) into <paramref name="line"/>; its length, or -1 at the end.</summary>
    public long Next(byte* line, int capacity)
    {
        if (capacity <= 0)
            return -1;
        int n = 0;
        bool any = false;
        while (true)
        {
            if (_position == _length)
            {
                if (_end)
                    break;
                long got;
                fixed (byte* p = _buffer) {
                    got = File.ReadBytes(_fd, p, Size);
                }
                if (got <= 0)
                {
                    _end = true;
                    break;
                }
                _length = (int)got;
                _position = 0;
            }
            any = true;
            byte c = _buffer[_position++];
            if (c == '\n')
                break;
            if (n < capacity - 1)
                line[n++] = c;
        }
        line[n] = 0;
        return any ? n : -1;
    }
}
