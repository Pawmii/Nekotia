// about — "About Nekotia": the logo, the version, the machine and the graphics stack it is running on.
using Nekotia;
using Nekotia.Gui;
using Nekotia.User;

namespace AboutApp;

public static class Program
{
    static Window _win;
    static bool _hover;

    public static int Main()
    {
        if (App.Connect() < 0) {
            Console.WriteLine("about: no desktop is running (start one with `nekowm`)");
            return 1;
        }
        if (App.CreateWindow("About Nekotia", 480, 360, Protocol.FlagFixedSize | Protocol.FlagCentered, out _win) < 0)
            return 1;
        Draw();
        while (true) {
            Message m = default;
            if (App.Next(out m, -1) < 0 || m.Type == Protocol.Close)
                break;
            if (m.Type == Protocol.Key && m.Value != 0 && (m.Codepoint == '\n' || m.Code == Keys.Escape))
                break;
            if (m.Type == Protocol.Pointer) {
                bool over = OkButton().Contains(m.X, m.Y) && m.Code != Protocol.PointerLeave;
                if (m.Code == Protocol.PointerButton && m.Value != 0 && over)
                    break;
                if (over != _hover) {
                    _hover = over;
                    Draw();
                }
            }
        }
        App.Destroy(ref _win);
        return 0;
    }

    static Rect OkButton() => new Rect(_win.Width - 110, _win.Height - 46, 96, 32);

    static void Draw()
    {
        Canvas c = _win.Canvas;
        int w = _win.Width, h = _win.Height;
        c.GradientV(new Rect(0, 0, w, h), 0x2C2547, 0x1B1827);

        // the logo: a big cat face
        double cx = 92, cy = 112, s = 46;
        c.FillCircle(cx, cy + 6, s + 18, Theme.Accent, 18);
        c.FillTriangle((int)(cx - s), (int)(cy - s / 3), (int)(cx - s / 3), (int)(cy - s * 1.6), (int)(cx - s / 6), (int)(cy - s + 2), Theme.Accent);
        c.FillTriangle((int)(cx + s), (int)(cy - s / 3), (int)(cx + s / 3), (int)(cy - s * 1.6), (int)(cx + s / 6), (int)(cy - s + 2), Theme.Accent);
        c.FillCircle(cx, cy, s, Theme.Accent);
        c.FillCircle(cx - s * 0.38, cy - s * 0.08, 6, 0x1B1827);
        c.FillCircle(cx + s * 0.38, cy - s * 0.08, 6, 0x1B1827);
        c.FillCircle(cx - s * 0.38 + 2, cy - s * 0.08 - 2, 2, 0xFFFFFF);
        c.FillCircle(cx + s * 0.38 + 2, cy - s * 0.08 - 2, 2, 0xFFFFFF);
        c.FillTriangle((int)(cx - 5), (int)(cy + 10), (int)(cx + 5), (int)(cy + 10), (int)cx, (int)(cy + 16), 0x8A3E6A);
        c.LineAA(cx - s * 0.9, cy + 8, cx - s * 0.45, cy + 12, 1.2, 0x8A3E6A);
        c.LineAA(cx + s * 0.9, cy + 8, cx + s * 0.45, cy + 12, 1.2, 0x8A3E6A);

        int x = 176;
        Label.Draw(ref c, x, 54, "Nekotia", Theme.Text, 3);
        Label version = default;
        version.Write("version ");
        ReadValue("/proc/version", "Nekotia ", ref version, true);
        version.DrawClipped(ref c, x + 2, 110, Theme.Accent, w - x - 16);
        Label.Draw(ref c, x + 2, 132, "a kernel in C#, translated to C++", Theme.TextMuted);

        int y = 186;
        Row(ref c, y, "Processor", "/proc/cpuinfo", "model name:");
        Row(ref c, y + 24, "Processors", "/proc/cpuinfo", "processors:");
        Row(ref c, y + 48, "Memory", "/proc/meminfo", "MemTotal:");
        Row(ref c, y + 72, "Display", "/proc/display", "fb0 ");
        Label.Draw(ref c, 24, y + 96, "Desktop", Theme.TextMuted);
        Label desktop = default;
        App.WriteServerName(ref desktop);
        desktop.Write(" · CPU compositor");
        desktop.DrawClipped(ref c, 130, y + 96, Theme.Text, w - 150);

        Theme.Button(ref c, OkButton(), "OK", _hover ? 1 : 3);
        App.Present(ref _win);
    }

    static void Row(ref Canvas c, int y, string label, string path, string key)
    {
        Label.Draw(ref c, 24, y, label, Theme.TextMuted);
        Label value = default;
        ReadValue(path, key, ref value, false);
        value.DrawClipped(ref c, 130, y, Theme.Text, _win.Width - 150);
    }

    // Read the value following a key at the start of a /proc line.
    static void ReadValue(string path, string key, ref Label value, bool firstWord)
    {
        byte[] line = new byte[1024];
        int fd = File.Open(path, File.Read);
        if (fd >= 0) {
            LineReader reader = default;
            reader.Open(fd);
            int length = (int)Str.Length(key);
            long n;
            while ((n = reader.Next(line)) >= 0) {
                int i = 0;
                while (i < n && i < length && line[i] == Str.ByteAt(key, i))
                    i++;
                if (i != length)
                    continue;
                File.Close(fd);
                while (i < n && line[i] == ' ')
                    i++;
                while (i < n && (!firstWord || line[i] != ' '))
                    value.WriteByte(line[i++]);
                return;
            }
            File.Close(fd);
        }
        value.Write("—");
    }
}
