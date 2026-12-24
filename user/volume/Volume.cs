// volume [0-100] — shows or sets the master volume of the sound device.
using Nekotia.User;

namespace VolumeProgram;

public static class Program
{
    public static int Main(string[] args)
    {
        int fd = Audio.Open();
        if (fd < 0) {
            Console.Write("volume: no sound device: ");
            Console.WriteLine(Process.ErrorText(fd));
            return 1;
        }
        if (args.Length > 0) {
            long v = Tool.ParseNumber(args[0], -1, 100);
            if (v < 0) {
                File.Close(fd);
                Console.WriteLine("usage: volume [0-100]");
                return 2;
            }
            Audio.SetVolume(fd, (uint)v);
        }
        Console.WriteLine($"volume {Audio.Volume(fd)}%");
        File.Close(fd);
        return 0;
    }
}
