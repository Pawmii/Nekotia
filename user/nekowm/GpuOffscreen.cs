// Explicit diagnostic sidecar only; CPU compositor and window protocol remain authoritative.
// Snapshot contains checked clipped content rectangles, never pointers, titles or input.
using Nekotia;
using Nekotia.Gui;
using Nekotia.User;

namespace NekoWm;

public struct GpuLayer
{
    public int Slot, X, Y, W, H, SourceX, SourceY;
}

public static unsafe class GpuOffscreen
{
    const int Extent = 128, MaxLayers = 8, Header = 8, Descriptor = 5;
    const uint Magic = 0x31434b4e;

    static bool Visible(ServerWindow* w) =>
        w != null && w->Used && !w->Dying && w->Visible && !w->Minimized;

    // Long intermediates prevent clipping overflow even if policy geometry is extreme.
    static bool Clip(ServerWindow* w, Rect region, out Rect cropped)
    {
        cropped = default;
        if (!Visible(w) || w->Width < 1 || w->Height < 1 || w->Width > 4096 || w->Height > 4096)
            return false;
        long x0 = w->X > region.X ? w->X : region.X;
        long y0 = w->Y > region.Y ? w->Y : region.Y;
        long x1 = (long)w->X + w->Width;
        long y1 = (long)w->Y + w->Height;
        if (x1 > region.Right) x1 = region.Right;
        if (y1 > region.Bottom) y1 = region.Bottom;
        if (x1 <= x0 || y1 <= y0)
            return false;
        cropped = new Rect((int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0));
        return true;
    }

    static int Layers(Rect region, int* stack, int count, GpuLayer* layers)
    {
        int n = 0;
        for (int i = 0; i < count; i++) {
            ServerWindow* w = WindowServer.Get(stack[i]);
            Rect c = default;
            if (!Clip(w, region, out c))
                continue;
            // The existing synchronous protocol protects completed double-buffered
            // surfaces. No claims about concurrently written single buffers.
            if (n == MaxLayers || w->Pixels == null || (w->Flags & Protocol.FlagDoubleBuffered) == 0)
                return -1;
            for (int j = 0; j < n; j++)
                if (layers[j].Slot == stack[i])
                    return -1;
            layers[n].Slot = stack[i];
            layers[n].X = c.X - region.X;
            layers[n].Y = c.Y - region.Y;
            layers[n].W = c.W;
            layers[n].H = c.H;
            layers[n].SourceX = (int)((long)c.X - w->X);
            layers[n].SourceY = (int)((long)c.Y - w->Y);
            n++;
        }
        if (n < 2)
            return -1;
        uint visible = 0;
        bool overlap = false;
        for (int y = 0; y < region.H; y++)
            for (int x = 0; x < region.W; x++) {
                int cover = 0, top = -1;
                for (int i = 0; i < n; i++) {
                    GpuLayer l = layers[i];
                    if (x >= l.X && y >= l.Y && x < l.X + l.W && y < l.Y + l.H) {
                        cover++;
                        top = i;
                    }
                }
                if (cover >= 2)
                    overlap = true;
                if (top >= 0)
                    visible |= 1u << top;
            }
        if (!overlap || (visible & (visible - 1)) == 0)
            return -1; // a completely covered lower layer is not a meaningful composition test
        return n;
    }

    static int Select(int width, int height, int* stack, int count, GpuLayer* layers, out Rect region)
    {
        region = default;
        if (width < 1 || height < 1 || width > 16384 || height > 16384 ||
            stack == null || count < 2 || count > WindowServer.MaxWindows)
            return -1;
        Rect screen = new Rect(0, 0, width, height);
        for (int i = 0; i < count; i++) {
            Rect a = default;
            if (!Clip(WindowServer.Get(stack[i]), screen, out a))
                continue;
            for (int j = i + 1; j < count; j++) {
                Rect b = default;
                if (!Clip(WindowServer.Get(stack[j]), screen, out b))
                    continue;
                Rect shared = a.Intersect(b);
                if (shared.IsEmpty)
                    continue;
                int x = width <= Extent || shared.X < 32 ? 0 : shared.X - 32;
                int y = height <= Extent || shared.Y < 32 ? 0 : shared.Y - 32;
                region = new Rect(x, y, width - x < Extent ? width - x : Extent,
                                       height - y < Extent ? height - y : Extent);
                int n = Layers(region, stack, count, layers);
                if (n > 0)
                    return n;
            }
        }
        return -1;
    }

    // Called while WindowServer isn't dispatching: current double-buffered
    // content is still held. Copy it once to a private anonymous shm object.
    // The helper maps it read-only; this is not a kernel-sealed fd or DMA import.
    public static long Start(int width, int height, int* stack, int count, bool ipcOnly)
    {
        GpuLayer* layers = stackalloc GpuLayer[MaxLayers];
        Rect region = default;
        int n = Select(width, height, stack, count, layers, out region);
        if (n < 0)
            return Process.ErrNotFound;
        uint words = (uint)(Header + Descriptor * n);
        for (int i = 0; i < n; i++)
            words += (uint)(layers[i].W * layers[i].H);
        ulong bytes = (ulong)words * 4; // <= 8*128*128*4 + fixed metadata
        int shm = SharedMemory.Create(bytes);
        if (shm < 0)
            return shm;
        long addr = Device.Map(shm, bytes, Device.MapWrite);
        if (addr < 0) {
            File.Close(shm);
            return addr;
        }
        uint* data = (uint*)addr;
        data[0] = Magic; data[1] = 1;
        data[2] = (uint)region.W; data[3] = (uint)region.H;
        data[4] = (uint)n; data[5] = words;
        data[6] = 0; data[7] = 0;
        uint off = (uint)(Header + Descriptor * n);
        for (int i = 0; i < n; i++) {
            GpuLayer l = layers[i];
            uint* d = data + Header + Descriptor * i;
            d[0] = (uint)l.X; d[1] = (uint)l.Y;
            d[2] = (uint)l.W; d[3] = (uint)l.H; d[4] = off;
            ServerWindow* w = WindowServer.Get(l.Slot);
            for (int y = 0; y < l.H; y++) {
                uint* from = w->Pixels + (long)(l.SourceY + y) * w->Width + l.SourceX;
                Memory.Copy(data + off, from, (ulong)l.W * 4);
                off += (uint)l.W;
            }
        }
        long unmap = Device.Unmap(data);
        if (unmap < 0 || off != words) {
            File.Close(shm);
            return Process.ErrIo;
        }
        int saved = File.Duplicate(0);
        if (saved < 0) {
            File.Close(shm);
            return saved;
        }
        int redirected = File.Redirect(shm, 0);
        long pid = redirected < 0 ? redirected : Process.Start("vkcompose", ipcOnly ? "--ipc-only" : "");
        int restored = File.Redirect(saved, 0);
        File.Close(saved);
        File.Close(shm);
        if (restored < 0) {
            if (pid > 0)
                Process.Kill((uint)pid);
            return restored;
        }
        return pid;
    }
}
