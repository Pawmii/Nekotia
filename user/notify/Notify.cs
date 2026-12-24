// notify TITLE [TEXT…] — shows a notification on the desktop that is running.
using Nekotia;
using Nekotia.Gui;
using Nekotia.User;

namespace NotifyProgram;

public static unsafe class Program
{
    public static int Main(int argc, byte** argv)
    {
        if (argc < 2) {
            Console.WriteLine("usage: notify TITLE [TEXT…]");
            return 2;
        }
        if (App.Connect() < 0) {
            Console.WriteLine("notify: no desktop is running");
            return 1;
        }
        byte* body = stackalloc byte[Protocol.MaxNote];
        Text t = new Text(body, Protocol.MaxNote);
        for (int i = 2; i < argc; i++) {
            if (i > 2)
                t.WriteChar((byte)' ');
            t.Write(argv[i]);
        }
        long r = App.Notify(argv[1], body);
        if (r < 0) {
            Console.Write("notify: ");
            Console.WriteLine(Process.ErrorText(r));
            return 1;
        }
        return 0;
    }
}
