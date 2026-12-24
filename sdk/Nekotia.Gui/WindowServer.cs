using Nekotia.User;

namespace Nekotia.Gui;

/// <summary>A connected application.</summary>
public struct ServerClient
{
    public bool Used;
    public int Fd;
    public bool Greeted;
    internal PendingMessages Outbox;
    internal bool RetryRelease;
    public bool OwesClipboard;   // its ClipboardData did not fit into its queue: sent again until it does
}

/// <summary>
/// A window as the server sees it. The first block is the protocol's (filled by <see cref="WindowServer"/>);
/// the rest belongs to the desktop's policy — where the window is, whether it is minimised… — and is never
/// touched by WindowServer except that a new window starts zeroed.
/// </summary>
public unsafe struct ServerWindow
{
    public bool Used;
    public bool Dying;        // destroyed or its client left: handle WindowGone, then Release it
    public int Client;
    public uint Id;           // the client's number for it
    public int Width, Height; // of the buffer (= the content)
    public uint* Pixels;      // the buffer on show (in the client's shared memory, mapped read-only)
    public byte* Base;        // the whole mapping (both buffers when double buffered)
    public int Current;       // buffer on show
    public int OwedRelease;   // 1 + buffer whose Release could not be sent yet (the client's queue was full)
    public uint Flags;        // Protocol.Flag*
    public fixed byte Title[64];
    public bool WantsFrame;   // sent Damage since the last Frame

    // ---- policy (the desktop's)
    public int X, Y;          // screen position of the content's top-left pixel
    public bool Visible;
    public bool Minimized;
    public bool Maximized;
    public Rect Restore;      // geometry before maximising
    public int Order;         // stacking: higher is on top
    public uint Tag;          // anything
}

/// <summary>A notification some program sent (<see cref="ServerEvent.Notify"/>).</summary>
public unsafe struct ServerNote
{
    public int Window;                            // a window of the sender, or -1
    public fixed byte Title[64];
    public fixed byte Body[Protocol.MaxNote];
}

/// <summary>What happened, for the desktop to act on (<see cref="WindowServer.NextEvent"/>).</summary>
public struct ServerEvent
{
    public const uint WindowNew = 1, WindowGone = 2, Damage = 3, Title = 4, Resized = 5, MoveRequest = 6,
        Notify = 7, DragStart = 8;

    public uint Type;
    public int Window;   // index for WindowServer.Get; Notify: for WindowServer.Note
    public Rect Rect;    // Damage: window coordinates; MoveRequest: X/Y; Resized: old size in W/H
}

/// <summary>
/// The protocol half of a display server, shared by every desktop: it listens for applications, maps their
/// window buffers, turns messages into <see cref="ServerEvent"/>s and sends input and window management
/// messages back. The desktop (policy: placement, decorations, focus, compositing) runs the loop:
/// <code>
/// WindowServer.Start(screenWidth, screenHeight);
/// while (true) {
///     int n = WindowServer.FillPoll(fds, 1);            // fds[0] = the desktop's own (input…)
///     Poll.Wait(fds, (uint)n, timeout);
///     WindowServer.Dispatch(fds, n);
///     while (WindowServer.NextEvent(out ServerEvent e)) …
/// }
/// </code>
/// </summary>
public static unsafe class WindowServer
{
    public const int MaxClients = 24, MaxWindows = 64, QueueSize = 512;

    static int _listener = -1;
    static ServerClient* _clients;
    static ServerWindow* _windows;
    static ServerEvent* _queue;
    static int _head, _count;
    static bool _overflow;
    static int _screenWidth, _screenHeight;
    static int _pollBase;            // where the server's fds start in the caller's poll array
    static byte* _clipboard;         // the clipboard's text (UTF-8), _clipboardLength bytes
    static long _clipboardLength;
    public const int MaxClipboard = 1 << 20;
    const int MaxNotes = 8;
    static ServerNote* _notes;       // the last few, a ring
    static int _nextNote;
    static byte* _drag;              // the dragged text and its label
    static byte* _dragLabel;
    static int _dragLength;
    static int* _pollClient;         // poll slot → client
    static int _pollCount;

    public static int ListenFd => _listener;

    /// <summary>What applications are told the desktop is called; set it before Start.</summary>
    public static string Name = "desktop";

    /// <summary>Starts listening under <see cref="Protocol.ServiceName"/>. False when another server runs.</summary>
    public static bool Start(int screenWidth, int screenHeight)
    {
        int fd = Channel.Listen(Protocol.ServiceName);
        if (fd < 0)
            return false;
        _listener = fd;
        _clients = Memory.NewArray<ServerClient>(MaxClients);
        _windows = Memory.NewArray<ServerWindow>(MaxWindows);
        _queue = Memory.NewArray<ServerEvent>(QueueSize);
        _pollClient = Memory.NewArray<int>(MaxClients + 1);
        _notes = Memory.NewArray<ServerNote>(MaxNotes);
        _drag = Memory.NewArray<byte>(Protocol.MaxDrag);
        _dragLabel = Memory.NewArray<byte>(64);
        _screenWidth = screenWidth;
        _screenHeight = screenHeight;
        return true;
    }

    public static ServerWindow* Get(int index) => index >= 0 && index < MaxWindows ? &_windows[index] : null;

    /// <summary>True (once) when events were lost: redraw everything.</summary>
    public static bool TakeOverflow()
    {
        bool o = _overflow;
        _overflow = false;
        return o;
    }

    // ---------------------------------------------------------------- the loop

    /// <summary>Puts the listener and every client into <paramref name="fds"/> from <paramref name="at"/>; returns the new count.</summary>
    public static int FillPoll(PollFd* fds, int at)
    {
        _pollBase = at;
        int n = at;
        fds[n].Fd = _listener;
        fds[n].Events = Poll.In;
        fds[n].Ready = 0;
        _pollClient[0] = -1;
        n++;
        _pollCount = 1;
        for (int i = 0; i < MaxClients; i++) {
            if (!_clients[i].Used)
                continue;
            fds[n].Fd = _clients[i].Fd;
            fds[n].Events = Poll.In;
            if (_clients[i].Outbox.Any || _clients[i].OwesClipboard || _clients[i].RetryRelease)
                fds[n].Events |= Poll.Out;
            fds[n].Ready = 0;
            _pollClient[_pollCount++] = i;
            n++;
        }
        return n;
    }

    /// <summary>Accepts new clients and reads what the ready ones sent (after Poll.Wait on the array FillPoll made).</summary>
    public static void Dispatch(PollFd* fds, int count)
    {
        for (int k = 0; k < _pollCount && _pollBase + k < count; k++) {
            PollFd* p = &fds[_pollBase + k];
            if (p->Ready == 0)
                continue;
            if (k == 0) {
                Accept();
                continue;
            }
            int client = _pollClient[k];
            if ((p->Ready & Poll.Out) != 0)
                Flush(client);
            if ((p->Ready & (Poll.In | Poll.Hup | Poll.Bad)) != 0)
                Drain(client);
        }
    }

    // A client waiting inside Present or GetClipboard must get its reply even during input floods.
    static void Flush(int client)
    {
        ServerClient* c = &_clients[client];
        if (c->RetryRelease) {
            c->RetryRelease = false;
            for (int i = 0; i < MaxWindows; i++) {
                if (_windows[i].Used && _windows[i].Client == client && _windows[i].OwedRelease != 0)
                    SendRelease(i);
            }
        }
        if (c->OwesClipboard)
            SendClipboard(client);
        while (c->Outbox.Any) {
            if (Channel.Send(c->Fd, c->Outbox.First, (ulong)sizeof(Message), -1) == Process.ErrBusy)
                return;
            c->Outbox.Pop();
        }
    }

    static void Accept()
    {
        int fd = Channel.Accept(_listener);
        if (fd < 0)
            return;
        for (int i = 0; i < MaxClients; i++) {
            if (_clients[i].Used)
                continue;
            _clients[i].Used = true;
            _clients[i].Fd = fd;
            _clients[i].Greeted = false;
            return;
        }
        File.Close(fd);   // full
    }

    /// <summary>Everything client <paramref name="c"/> has queued (up to a limit, so one client cannot starve the rest).</summary>
    static void Drain(int c)
    {
        for (int i = 0; i < 64; i++) {
            PollFd p = default;
            p.Fd = _clients[c].Fd;
            p.Events = Poll.In;
            if (Poll.Wait(&p, 1, 0) <= 0 || p.Ready == 0)
                return;
            Message m = default;
            int fdOut = -1;
            long n = Channel.Receive(_clients[c].Fd, &m, (ulong)sizeof(Message), &fdOut);
            if (n <= 0) {
                if (fdOut >= 0)
                    File.Close(fdOut);
                Disconnect(c);
                return;
            }
            Handle(c, &m, fdOut);
            if (fdOut >= 0)
                File.Close(fdOut);   // a mapping keeps what the server needs
        }
    }

    static void Disconnect(int c)
    {
        for (int i = 0; i < MaxWindows; i++) {
            if (_windows[i].Used && !_windows[i].Dying && _windows[i].Client == c)
                Kill(i);
        }
        File.Close(_clients[c].Fd);
        _clients[c].Outbox.Clear();
        _clients[c] = default;
    }

    static int Find(int client, uint id)
    {
        for (int i = 0; i < MaxWindows; i++) {
            if (_windows[i].Used && !_windows[i].Dying && _windows[i].Client == client && _windows[i].Id == id)
                return i;
        }
        return -1;
    }

    static byte* MapBuffer(int fd, int width, int height, bool twice)
    {
        if (fd < 0 || width < 1 || height < 1 || width > 4096 || height > 4096)
            return null;
        long at = Device.Map(fd, (ulong)width * (ulong)height * 4 * (twice ? 2UL : 1UL), 0);
        return at < 0 ? null : (byte*)at;
    }

    static bool Double(ServerWindow* w) => (w->Flags & Protocol.FlagDoubleBuffered) != 0;

    static void Show(ServerWindow* w, int buffer)
    {
        w->Current = Double(w) ? buffer & 1 : 0;
        w->Pixels = (uint*)(w->Base + (long)w->Current * w->Width * w->Height * 4);
    }

    static void Handle(int c, Message* m, int fd)
    {
        if (m->Type == Protocol.Hello) {
            _clients[c].Greeted = true;
            Message w = default;
            w.Type = Protocol.Welcome;
            w.Width = _screenWidth;
            w.Height = _screenHeight;
            w.Value = Protocol.Version;
            w.SetText(Str.Bytes(Name));
            SendTo(c, &w);
            return;
        }
        if (m->Type == Protocol.ClipboardSet) {
            SetClipboard(fd, m->Width);
            return;
        }
        if (m->Type == Protocol.ClipboardGet) {
            SendClipboard(c);
            return;
        }
        if (m->Type == Protocol.Notify) {
            TakeNote(c, m, fd);
            return;
        }
        if (m->Type == Protocol.CreateWindow) {
            if (Find(c, m->Window) >= 0)
                return;
            byte* pixels = MapBuffer(fd, m->Width, m->Height, (m->Flags & Protocol.FlagDoubleBuffered) != 0);
            if (pixels == null)
                return;
            int slot = -1;
            for (int i = 0; i < MaxWindows && slot < 0; i++) {
                if (!_windows[i].Used)
                    slot = i;
            }
            if (slot < 0) {
                Device.Unmap(pixels);
                return;
            }
            ServerWindow* w = &_windows[slot];
            *w = default;
            w->Used = true;
            w->Client = c;
            w->Id = m->Window;
            w->Width = m->Width;
            w->Height = m->Height;
            w->Base = pixels;
            w->Flags = m->Flags;
            Show(w, 0);
            CopyTitle(w, m);
            Queue(ServerEvent.WindowNew, slot, new Rect(0, 0, m->Width, m->Height));
            return;
        }
        int win = Find(c, m->Window);
        if (win < 0)
            return;
        ServerWindow* sw = &_windows[win];
        switch (m->Type)
        {
            case Protocol.Attach: {
                byte* pixels = MapBuffer(fd, m->Width, m->Height, Double(sw));
                if (pixels == null)
                    return;
                Device.Unmap(sw->Base);
                Rect old = new Rect(0, 0, sw->Width, sw->Height);
                sw->Base = pixels;
                sw->Width = m->Width;
                sw->Height = m->Height;
                Show(sw, 0);
                Queue(ServerEvent.Resized, win, old);
                break;
            }
            case Protocol.Damage:
                if (Double(sw)) {
                    // Switch to the finished buffer now (we are not composing), and give the other one back.
                    Show(sw, (int)m->Value);
                    sw->OwedRelease = 2 - sw->Current;   // 1 + (1 - Current)
                    SendRelease(win);
                }
                sw->WantsFrame = true;
                Queue(ServerEvent.Damage, win, new Rect(m->X, m->Y, m->Width, m->Height).Intersect(new Rect(0, 0, sw->Width, sw->Height)));
                break;
            case Protocol.SetTitle:
                CopyTitle(sw, m);
                Queue(ServerEvent.Title, win, new Rect(0, 0, 0, 0));
                break;
            case Protocol.Destroy:
                Kill(win);
                break;
            case Protocol.DragStart:
                _dragLength = ReadText(fd, m->Width, _drag, Protocol.MaxDrag);
                CopyText(_dragLabel, m);
                if (_dragLength > 0)
                    Queue(ServerEvent.DragStart, win, new Rect(0, 0, 0, 0));
                break;
            case Protocol.Move:
                Queue(ServerEvent.MoveRequest, win, new Rect(m->X, m->Y, 0, 0));
                break;
        }
    }

    /// Text a client attached, into `buffer`, NUL-terminated; its length.
    static int ReadText(int fd, int length, byte* buffer, int capacity)
    {
        buffer[0] = 0;
        if (fd < 0 || length <= 0)
            return 0;
        if (length > capacity - 1)
            length = capacity - 1;
        File.Seek(fd, 0, File.SeekSet);
        long n = File.ReadBytes(fd, buffer, (ulong)length);
        if (n < 0)
            n = 0;
        buffer[n] = 0;
        return (int)n;
    }

    static void TakeNote(int client, Message* m, int fd)
    {
        int slot = _nextNote;
        _nextNote = (_nextNote + 1) % MaxNotes;
        ServerNote* note = &_notes[slot];
        note->Window = -1;
        for (int i = 0; i < MaxWindows && note->Window < 0; i++) {
            if (_windows[i].Used && !_windows[i].Dying && _windows[i].Client == client)
                note->Window = i;
        }
        CopyText(note->Title, m);
        ReadText(fd, m->Width, note->Body, Protocol.MaxNote);
        Queue(ServerEvent.Notify, slot, new Rect(0, 0, 0, 0));
    }

    /// <summary>The notification of a Notify event; read it at once, the place is used again.</summary>
    public static ServerNote* Note(int slot) => &_notes[slot];

    /// <summary>What is being dragged: the text and the label its program gave it.</summary>
    public static byte* DragText => _drag;
    public static byte* DragLabel => _dragLabel;

    static void SetClipboard(int fd, int length)
    {
        if (fd < 0 || length < 0 || length > MaxClipboard)
            return;
        if (_clipboard == null)
            _clipboard = (byte*)Memory.Alloc(MaxClipboard);
        if (_clipboard == null)
            return;
        File.Seek(fd, 0, File.SeekSet);   // the same open file as the sender's: its offset is at the end
        long n = File.ReadBytes(fd, _clipboard, (ulong)length);
        _clipboardLength = n < 0 ? 0 : n;
    }

    static void SendClipboard(int client)
    {
        Message m = default;
        m.Type = Protocol.ClipboardData;
        m.Width = (int)_clipboardLength;
        int fd = -1;
        if (_clipboardLength > 0) {
            int shm = SharedMemory.Create((ulong)_clipboardLength);
            if (shm >= 0) {
                File.WriteBytes(shm, _clipboard, (ulong)_clipboardLength);
                fd = shm;
            }
        }
        if (fd < 0)
            m.Width = 0;
        if (client >= 0 && client < MaxClients && _clients[client].Used) {
            // The client waits for this answer: like Release, it must not be lost to a full queue.
            long r = Channel.Send(_clients[client].Fd, &m, (ulong)sizeof(Message), fd);
            _clients[client].OwesClipboard = r == Process.ErrBusy;
        }
        if (fd >= 0)
            File.Close(fd);
    }

    /// The clipboard's text (the desktop may use it too, e.g. a clipboard menu); its length.
    public static long Clipboard(byte** text)
    {
        *text = _clipboard;
        return _clipboardLength;
    }

    static void CopyText(byte* to, Message* m)
    {
        for (int i = 0; i < 63; i++)
            to[i] = m->Text[i];
        to[63] = 0;
    }

    static void CopyTitle(ServerWindow* w, Message* m) => CopyText(w->Title, m);

    /// <summary>The window is going: the desktop gets WindowGone and calls Release when it has let go of it.</summary>
    static void Kill(int i)
    {
        _windows[i].Dying = true;
        Queue(ServerEvent.WindowGone, i, new Rect(0, 0, _windows[i].Width, _windows[i].Height));
    }

    /// <summary>Frees a window after its WindowGone (unmaps the buffer).</summary>
    public static void Release(int index)
    {
        ServerWindow* w = Get(index);
        if (w == null || !w->Used)
            return;
        if (w->Base != null)
            Device.Unmap(w->Base);
        *w = default;
    }

    static void Queue(uint type, int window, Rect r)
    {
        if (_count == QueueSize) {
            _overflow = true;
            if (type == ServerEvent.Damage)
                return;   // a full redraw covers it
            // structural events must not get lost: drop the oldest damage instead
            for (int k = 0; k < _count; k++) {
                int at = (_head + k) % QueueSize;
                if (_queue[at].Type == ServerEvent.Damage) {
                    _queue[at] = _queue[(_head + _count - 1) % QueueSize];
                    _count--;
                    break;
                }
            }
            if (_count == QueueSize)
                return;
        }
        ServerEvent* e = &_queue[(_head + _count) % QueueSize];
        e->Type = type;
        e->Window = window;
        e->Rect = r;
        _count++;
    }

    public static bool NextEvent(out ServerEvent e)
    {
        e = default;
        if (_count == 0)
            return false;
        e = _queue[_head];
        _head = (_head + 1) % QueueSize;
        _count--;
        return true;
    }

    // ---------------------------------------------------------------- server → client

    static void SendTo(int client, Message* m)
    {
        if (client < 0 || client >= MaxClients || !_clients[client].Used)
            return;
        ServerClient* c = &_clients[client];
        if (c->Outbox.Any || c->RetryRelease || c->OwesClipboard ||
            Channel.Send(c->Fd, m, (ulong)sizeof(Message), -1) == Process.ErrBusy)
            c->Outbox.Push(m);
    }

    /// The client waits for this one, so it must not be lost: kept owed until it fits into the queue.
    static void SendRelease(int index)
    {
        ServerWindow* w = &_windows[index];
        if (w->Dying || !_clients[w->Client].Used) {
            w->OwedRelease = 0;
            return;
        }
        Message m = default;
        m.Type = Protocol.Release;
        m.Window = w->Id;
        m.Value = (uint)(w->OwedRelease - 1);
        if (Channel.Send(_clients[w->Client].Fd, &m, (ulong)sizeof(Message), -1) == Process.ErrBusy)
            _clients[w->Client].RetryRelease = true;
        else
            w->OwedRelease = 0;
    }

    static void SendWindow(int index, Message* m)
    {
        ServerWindow* w = Get(index);
        if (w == null || !w->Used || w->Dying)
            return;
        m->Window = w->Id;
        SendTo(w->Client, m);
    }

    public static void SendKey(int index, InputEvent* e)
    {
        Message m = default;
        m.Type = Protocol.Key;
        m.Code = e->Code;
        m.Value = e->Pressed;
        m.Codepoint = e->Codepoint;
        m.Mods = e->Mods;
        SendWindow(index, &m);
    }

    /// <summary>Pointer event at (x, y) in window coordinates; kind = Protocol.Pointer*.</summary>
    public static void SendPointer(int index, uint kind, int x, int y, uint code, uint value, uint mods)
    {
        Message m = default;
        m.Type = Protocol.Pointer;
        m.Code = kind;
        m.X = x;
        m.Y = y;
        m.Value = value;
        m.Codepoint = code;   // the button, for PointerButton
        m.Mods = mods;
        SendWindow(index, &m);
    }

    /// <summary>The dragged text is over the window (Protocol.DragOver) or has left it (Protocol.DragLeave).</summary>
    public static void SendDrag(int index, uint type, int x, int y)
    {
        Message m = default;
        m.Type = type;
        m.X = x;
        m.Y = y;
        SendWindow(index, &m);
    }

    /// <summary>The dragged text was let go over the window.</summary>
    public static void SendDrop(int index, int x, int y)
    {
        ServerWindow* w = Get(index);
        if (w == null || !w->Used || w->Dying || !_clients[w->Client].Used || _dragLength <= 0)
            return;
        long shm = SharedMemory.Create((ulong)_dragLength);
        if (shm < 0)
            return;
        File.WriteBytes((int)shm, _drag, (ulong)_dragLength);
        Message m = default;
        m.Type = Protocol.Drop;
        m.Window = w->Id;
        m.X = x;
        m.Y = y;
        m.Width = _dragLength;
        Flush(w->Client);   // after the DragOver messages that still wait
        long r = Channel.Send(_clients[w->Client].Fd, &m, (ulong)sizeof(Message), (int)shm);
        File.Close((int)shm);
        if (r == Process.ErrBusy)
            SendDrag(index, Protocol.DragLeave, 0, 0);   // nobody listens: the drop is lost, its mark must not stay
    }

    public static void SendFocus(int index, bool focused)
    {
        Message m = default;
        m.Type = Protocol.Focus;
        m.Value = focused ? 1u : 0u;
        SendWindow(index, &m);
    }

    public static void SendClose(int index)
    {
        Message m = default;
        m.Type = Protocol.Close;
        SendWindow(index, &m);
    }

    public static void SendConfigure(int index, int width, int height)
    {
        Message m = default;
        m.Type = Protocol.Configure;
        m.Width = width;
        m.Height = height;
        SendWindow(index, &m);
    }

    /// <summary>After composing: tells every window that asked that its damage is on screen.</summary>
    public static void SendFrames()
    {
        for (int i = 0; i < MaxWindows; i++) {
            if (!_windows[i].Used || _windows[i].Dying || !_windows[i].WantsFrame)
                continue;
            _windows[i].WantsFrame = false;
            Message m = default;
            m.Type = Protocol.Frame;
            SendWindow(i, &m);
        }
    }
}
