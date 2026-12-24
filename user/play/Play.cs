// play FILE.wav… — plays WAV files (PCM, 8 or 16 bits, mono or stereo, any rate: converted to 48 kHz stereo).
using Nekotia.User;

namespace PlayProgram;

public static class Program
{
    const int Chunk = 4096;   // frames per write

    public static int Main(string[] args)
    {
        if (args.Length == 0) {
            Console.WriteLine("usage: play FILE.wav…   (try: play /usr/share/sounds/meow.wav)");
            return 2;
        }
        int audio = Audio.Open();
        if (audio < 0) {
            Console.Write("play: no sound device: ");
            Console.WriteLine(Process.ErrorText(audio));
            return 1;
        }
        int failed = 0;
        foreach (string path in args) {
            if (PlayFile(audio, path) != 0)
                failed++;
        }
        Audio.Drain(audio);
        File.Close(audio);
        return failed == 0 ? 0 : 1;
    }

    static uint U32(byte[] data, long at) => U16(data, at) | (U16(data, at + 2) << 16);
    static uint U16(byte[] data, long at) => (uint)data[at] | ((uint)data[at + 1] << 8);

    static int Fail(string path, string why)
    {
        Console.Write("play: ");
        Console.Write(path);
        Console.Write(": ");
        Console.WriteLine(why);
        return 1;
    }

    static int PlayFile(int audio, string path)
    {
        int fd = File.Open(path, File.Read);
        if (fd < 0)
            return Fail(path, Process.ErrorText(fd));
        FileStat st = default;
        File.Stat(fd, out st);
        if (st.Size < 44 || st.Size > (64ul << 20)) {
            File.Close(fd);
            return Fail(path, "not a WAV file (or larger than 64 MiB)");
        }
        byte[] data = new byte[st.Size];
        long got = 0;
        while ((ulong)got < st.Size) {
            long n = File.ReadBytes(fd, data, (int)got, data.Length - got);
            if (n <= 0)
                break;
            got += n;
        }
        File.Close(fd);
        return Decode(audio, path, data, got);
    }

    static int Decode(int audio, string path, byte[] data, long size)
    {
        if (size < 44 || U32(data, 0) != 0x46464952 || U32(data, 8) != 0x45564157)   // "RIFF" … "WAVE"
            return Fail(path, "not a WAV file");
        uint format = 0, channels = 0, rate = 0, bits = 0;
        long samples = -1;
        long length = 0;
        long at = 12;
        while (at + 8 <= size) {
            uint id = U32(data, at), chunk = U32(data, at + 4);
            long body = at + 8;
            if (id == 0x20746D66 && chunk >= 16 && body + 16 <= size) {   // "fmt "
                format = U16(data, body);
                channels = U16(data, body + 2);
                rate = U32(data, body + 4);
                bits = U16(data, body + 14);
            } else if (id == 0x61746164) {           // "data"
                samples = body;
                length = (long)chunk;
                if (at + 8 + length > size)
                    length = size - at - 8;
            }
            at += 8 + (long)chunk + (long)(chunk & 1);
        }
        if (samples < 0 || format != 1 || (bits != 8 && bits != 16) || channels < 1 || channels > 2 || rate < 1000 || rate > 192000)
            return Fail(path, "unsupported WAV (PCM, 8/16 bits, 1-2 channels only)");
        uint frameBytes = channels * bits / 8;
        long frames = length / frameBytes;
        Console.WriteLine($"{path}: {rate} Hz, {bits}-bit, {(channels == 1 ? "mono" : "stereo")}, {frames / rate}.{frames % rate * 10 / rate} s");

        short[] output = new short[Chunk * 2];
        // Linear interpolation: the position in the input advances by rate / 48000 per output frame (32.32 fixed point).
        ulong step = ((ulong)rate << 32) / Audio.Rate;
        ulong position = 0;
        int n = 0;
        while (true) {
            long index = (long)(position >> 32);
            if (index >= frames)
                break;
            long next = index + 1 < frames ? index + 1 : index;
            int fraction = (int)((position >> 16) & 0xFFFF);
            for (uint c = 0; c < 2; c++) {
                uint source = c < channels ? c : 0;
                int a = Sample(data, samples, index, source, frameBytes, bits), b = Sample(data, samples, next, source, frameBytes, bits);
                output[n * 2 + (int)c] = (short)(a + (((b - a) * fraction) >> 16));
            }
            n++;
            position += step;
            if (n == Chunk) {
                if (Audio.WriteFrames(audio, output, n) < 0)
                    break;
                n = 0;
            }
        }
        if (n > 0)
            Audio.WriteFrames(audio, output, n);
        return 0;
    }

    static int Sample(byte[] data, long samples, long frame, uint channel, uint frameBytes, uint bits)
    {
        long at = samples + frame * frameBytes + channel * (bits / 8);
        if (bits == 8)
            return ((int)data[at] - 128) << 8;
        return (short)U16(data, at);
    }
}
