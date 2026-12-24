// Dedicated virtual integration fixture: two real App clients, real native
// WindowServer mapping and Damage/Release, then the same sidecar as nekowm.
// No screen, no private user windows, no GPU/Vulkan operation in IPC-only.
using Nekotia;
using Nekotia.Gui;
using Nekotia.User;
using NekoWm;

namespace VCompFixture;
public static unsafe class Probe
{
    static int Client(uint rgb)
    {
        Window window = default;
        if (App.Connect() < 0 || App.CreateWindow("vkcompose fixture", 24, 24, 0, out window) < 0)
            return 1;
        window.Canvas.Clear(rgb);
        App.Present(ref window); // genuine double-buffered Damage and waits for Release
        ulong deadline = Time.UptimeMs() + 10000;
        while (Time.UptimeMs() < deadline) {
            Message m = default;
            int r = App.Next(out m, 100);
            if (r < 0)
                break;
            if (r > 0 && m.Type == Protocol.Frame && m.Window == window.Id) {
                App.Destroy(ref window);
                return 0;
            }
        }
        App.Destroy(ref window);
        return 1;
    }

    static int WaitWindow(int x, int y)
    {
        int slot = -1;
        PollFd* fds = stackalloc PollFd[WindowServer.MaxClients + 1];
        ulong deadline = Time.UptimeMs() + 5000;
        while (Time.UptimeMs() < deadline) {
            int n = WindowServer.FillPoll(fds, 0);
            Poll.Wait(fds, (uint)n, 100);
            WindowServer.Dispatch(fds, n);
            ServerEvent e = default;
            while (WindowServer.NextEvent(out e)) {
                if (e.Type == ServerEvent.WindowNew && slot < 0) {
                    slot = e.Window;
                    ServerWindow* w = WindowServer.Get(slot);
                    w->X = x; w->Y = y; w->Visible = true;
                    if ((w->Flags & Protocol.FlagDoubleBuffered) == 0)
                        return -1;
                }
                if (e.Type == ServerEvent.WindowGone && e.Window == slot)
                    return -1;
                if (e.Type == ServerEvent.Damage && e.Window == slot)
                    return slot;
            }
        }
        return -1;
    }

    public static int Main(string[] args)
    {
        if (args.Length > 0 && Str.Equals(args[0], "--client-a"))
            return Client(0x11aa55);
        if (args.Length > 0 && Str.Equals(args[0], "--client-b"))
            return Client(0x3366ee);
        if (args.Length != 1 || !Str.Equals(args[0], "--ipc-only"))
            return 2;
        WindowServer.Name = "vkcompose fixture";
        if (!WindowServer.Start(64, 64))
            return 1;
        long a = Process.Start("vkcompfixture", "--client-a");
        if (a < 0)
            return 1;
        int ia = WaitWindow(8, 8);
        long b = ia >= 0 ? Process.Start("vkcompfixture", "--client-b") : -1;
        int ib = b >= 0 ? WaitWindow(20, 16) : -1;
        long code = -1;
        if (ia >= 0 && ib >= 0) {
            int* stack = stackalloc int[2];
            stack[0] = ia; stack[1] = ib;
            long child = GpuOffscreen.Start(64, 64, stack, 2, true);
            if (child > 0)
                code = Process.Wait((uint)child);
        }
        if (code == 0) {
            WindowServer.SendFrames();
            long first = Process.Wait((uint)a), second = Process.Wait((uint)b);
            if (first == 0 && second == 0) {
                Console.WriteLine("vkcompfixture: real App/WindowServer surfaces and IPC-only helper passed");
                return 0;
            }
        } else {
            Process.Kill((uint)a); Process.Wait((uint)a);
            if (b > 0) { Process.Kill((uint)b); Process.Wait((uint)b); }
        }
        Console.WriteLine("vkcompfixture: native surface/IPC verification failed");
        return 1;
    }
}
