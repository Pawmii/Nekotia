using Nekotia;
using Nekotia.Hal;
using Nekotia.IO;
using Nekotia.Processes;

namespace Nekotia.OS;

internal static unsafe class BootSession
{
    const int MaxInitNameBytes = 127;

    public static void Run(BootArguments arguments)
    {
        Splash.Finish();
        LaunchInit(arguments);
        Shell.Run();
    }

    static void LaunchInit(BootArguments arguments)
    {
        if (arguments.InitLength == 0)
        {
            return;
        }

        if (arguments.InitLength > MaxInitNameBytes)
        {
            Terminal.WriteLine("init: program name is too long");
            return;
        }

        byte* name = stackalloc byte[MaxInitNameBytes + 1];
        for (int i = 0; i < arguments.InitLength; i++)
        {
            name[i] = arguments.InitName[i];
        }
        name[arguments.InitLength] = 0;

        long pid = Process.Start(name, (byte*)null);
        if (pid < 0)
        {
            Terminal.Write(AnsiColor.BrightRed, "init: ");
            Terminal.Write(name);
            Terminal.Write(": ");
            Terminal.WriteLine(Process.ErrorText(pid));
            return;
        }

        long exitCode = Process.Wait((uint)pid);
        Terminal.SetColor(AnsiColor.Gray);
        Terminal.Write("[init ");
        Terminal.Write(name);
        Terminal.Write($" exited with code {exitCode} — kernel shell]");
        Terminal.ResetColor();
        Terminal.WriteLine();
    }

    /// /etc/motd from the initrd, if there is one.
    public static void ShowMessageOfTheDay()
    {
        OpenFile* file = null;
        if (Vfs.Open("/etc/motd", Vfs.Read, out file) < 0)
        {
            return;
        }
        byte* buffer = stackalloc byte[1025];
        long length = Vfs.ReadFile(file, buffer, 1024);
        Vfs.Close(file);
        if (length <= 0)
        {
            return;
        }
        buffer[length] = 0;
        Terminal.WriteLine();
        Terminal.SetColor(AnsiColor.Cyan);
        Terminal.Write(buffer);
        Terminal.ResetColor();
    }

    public static void ShowBanner()
    {
        Terminal.WriteLine();
        Terminal.SetColor(AnsiColor.BrightMagenta);
        Terminal.WriteLine("   /\\_/\\   ");
        Terminal.Write("  ( o.o )   ");
        Terminal.SetColor(AnsiColor.BrightWhite);
        Terminal.WriteLine($"Nekotia {Kernel.Version}");
        Terminal.SetColor(AnsiColor.BrightMagenta);
        Terminal.Write("   > ^ <    ");
        Terminal.ResetColor();
        Terminal.WriteLine("kernel in C# → C++ (nekoc) → x86_64");
        Terminal.WriteLine();
    }
}
