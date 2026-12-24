// nc HOST PORT   — connects; stdin goes to the socket, the socket to stdout (Ctrl+D ends sending)
// nc -l PORT     — waits for one connection, then the same
using Nekotia;
using Nekotia.User;

namespace NcProgram;

public static class Program
{
    static int _socket;

    static void SocketToStdout(ulong unused)
    {
        Copy(_socket, 1);
    }

    static void Copy(int source, int destination)
    {
        byte[] buffer = new byte[4096];
        while (true) {
            long n = File.ReadBytes(source, buffer);
            if (n <= 0 || File.WriteAll(destination, buffer, n) < 0)
                break;
        }
    }

    static unsafe ulong StartReader() => Thread.Start(&SocketToStdout);

    public static int Main(string[] args)
    {
        long number = args.Length == 2 ? Tool.ParseNumber(args[1], -1, ushort.MaxValue) : -1;
        if (number < 0) {
            Console.WriteLine("usage: nc HOST PORT  |  nc -l PORT");
            return 2;
        }
        int fd;
        if (Str.Equals(args[0], "-l"))
        {
            int listener = Net.Listen((ushort)number);
            if (listener < 0)
                return Tool.Fail("nc", args[1], listener);
            uint address = 0;
            ushort port = 0;
            fd = Net.Accept(listener, out address, out port);
            File.Close(listener);
            if (fd < 0)
                return Tool.Fail("nc", fd);
            Console.Write(Ansi.Gray);
            Console.Write("connection from ");
            Net.WriteIp(address);
            Console.WriteLine($":{port}{Ansi.Reset}");
        }
        else
        {
            uint ip = 0;
            long e = Net.Resolve(args[0], out ip);
            if (e < 0)
                return Tool.Fail("nc", args[0], e);
            fd = Net.Connect(ip, (ushort)number);
            if (fd < 0)
                return Tool.Fail("nc", args[0], fd);
        }
        _socket = fd;
        ulong reader = StartReader();
        Copy(0, _socket);
        Net.Shutdown(_socket);   // end of our input: the peer sees end of stream
        Thread.Join(reader);
        return 0;
    }
}
