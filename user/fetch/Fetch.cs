// fetch [-i] URL — HTTP/1.0 GET; the body goes to stdout (`fetch URL > /mnt/file` downloads),
// -i prints the response headers too. URL: [http://]host[:port][/path]
using Nekotia;
using Nekotia.User;

namespace FetchProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        bool headers = args.Length > 1 && Str.Equals(args[0], "-i");
        if (args.Length != (headers ? 2 : 1))
        {
            Console.WriteLine("usage: fetch [-i] [http://]HOST[:PORT][/PATH]   (e.g. fetch 10.0.2.2:8000/)");
            return 2;
        }
        string input = args[headers ? 1 : 0];
        byte[] url = new byte[Str.Length(input) + 1];
        int length = Utf8.Copy(input, url);
        int pos = Str.StartsWith(input, "http://") ? 7 : 0;
        int startHost = pos;
        while (pos < length && url[pos] != ':' && url[pos] != '/')
            pos++;
        int hostLength = pos - startHost;
        byte[] host = new byte[hostLength + 1];
        for (int i = 0; i < hostLength; i++)
            host[i] = url[startHost + i];

        int port = 80;
        if (url[pos] == ':') {
            pos++;
            port = 0;
            while (url[pos] >= '0' && url[pos] <= '9' && port <= ushort.MaxValue)
                port = port * 10 + url[pos++] - '0';
        }
        if (hostLength == 0 || port == 0 || port > ushort.MaxValue || (pos < length && url[pos] != '/'))
            return Tool.Fail("fetch", input, Process.ErrBadArgument);

        uint ip = 0;
        long e = Net.Resolve(host, out ip);
        if (e < 0)
            return Tool.Fail("fetch", input, e);
        int fd = Net.Connect(ip, (ushort)port);
        if (fd < 0)
            return Tool.Fail("fetch", input, fd);

        Net.WriteAll(fd, "GET ");
        if (pos == length)
            Net.WriteAll(fd, "/");
        else
            File.WriteAll(fd, url, pos, length - pos);
        Net.WriteAll(fd, " HTTP/1.0\r\nHost: ");
        File.WriteAll(fd, host, hostLength);
        Net.WriteAll(fd, "\r\nUser-Agent: nekotia-fetch\r\nConnection: close\r\n\r\n");

        byte[] buffer = new byte[8192];
        int matched = 0;          // how much of "\r\n\r\n" we have seen
        bool inBody = headers;
        while (true)
        {
            long got = File.ReadBytes(fd, buffer);
            if (got <= 0)
                break;
            int start = 0;
            if (!inBody)
            {
                while (start < got && matched < 4)
                {
                    byte c = buffer[start++];
                    matched = c == (matched % 2 == 0 ? '\r' : '\n') ? matched + 1 : (c == '\r' ? 1 : 0);
                }
                if (matched < 4)
                    continue;
                inBody = true;
            }
            if (File.WriteAll(1, buffer, start, got - start) < 0)
                break;
        }
        File.Close(fd);
        return 0;
    }
}
