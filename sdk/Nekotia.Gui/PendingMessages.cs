using Nekotia.User;

namespace Nekotia.Gui;

// Input can pile up on either side of the channel: in the server while the app is busy,
// and in the app while Present waits for its buffer. Never block the desktop on a slow reader.
internal unsafe struct PendingMessages
{
    const int Capacity = 128;
    Message* _messages;
    int _head, _count;

    public bool Any => _count > 0;
    public Message* First => _messages + _head;

    public void Pop()
    {
        _head = (_head + 1) % Capacity;
        _count--;
    }

    public void Clear()
    {
        if (_messages != null)
            Memory.Free(_messages);
        _messages = null;
        _head = _count = 0;
    }

    static bool Motion(Message* m) => m->Type == Protocol.Pointer && m->Code == Protocol.PointerMove;

    // Prefer losing a redundant position or frame to losing a button transition or Close.
    static int Priority(Message* m)
    {
        if (Motion(m) || m->Type == Protocol.Frame)
            return 0;
        if (m->Type == Protocol.Close)
            return 3;
        if (m->Type == Protocol.Configure || (m->Type == Protocol.Pointer && m->Code == Protocol.PointerButton))
            return 2;
        return 1;
    }

    public void Push(Message* m)
    {
        if (_messages == null) {
            _messages = Memory.NewArray<Message>(Capacity);
            if (_messages == null)
                return;
        }
        if (_count > 0) {
            Message* last = _messages + (_head + _count - 1) % Capacity;
            if (last->Window == m->Window && last->Type == m->Type &&
                ((Motion(m) && Motion(last)) || m->Type == Protocol.Frame || m->Type == Protocol.Configure || m->Type == Protocol.Close)) {
                *last = *m;
                return;
            }
        }
        if (_count == Capacity) {
            int drop = -1, lowest = Priority(m) + 1;
            for (int i = 0; i < _count; i++) {
                int priority = Priority(_messages + (_head + i) % Capacity);
                if (priority < lowest && priority < 3) {
                    drop = i;
                    lowest = priority;
                    if (priority == 0)
                        break;
                }
            }
            if (drop < 0)
                return;
            for (int i = drop; i > 0; i--)
                _messages[(_head + i) % Capacity] = _messages[(_head + i - 1) % Capacity];
            Pop();
        }
        _messages[(_head + _count) % Capacity] = *m;
        _count++;
    }
}
