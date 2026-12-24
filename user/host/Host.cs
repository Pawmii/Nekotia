// host NAME… — looks names up in DNS (the server DHCP gave us; QEMU forwards to the host's resolver).
using Nekotia.User;

namespace HostProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        if (args.Length == 0)
        {
            Console.WriteLine("usage: host NAME…   (e.g. host example.com)");
            return 2;
        }
        int status = 0;
        foreach (string name in args)
        {
            uint ip = 0;
            long e = Net.Resolve(name, out ip);
            if (e < 0)
            {
                status = Tool.Fail("host", name, e);
                continue;
            }
            Console.Write(name);
            Console.Write(" has address ");
            Net.WriteIp(ip);
            Console.WriteLine();
        }
        return status;
    }
}
