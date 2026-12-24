namespace Nekotia.Gui;

/// <summary>Short UTF-8 labels with inline storage. Copying a label also copies its text.</summary>
public unsafe struct Label
{
    const int Capacity = 256;
    fixed byte _text[Capacity];
    int _length;

    public void Clear()
    {
        _length = 0;
        _text[0] = 0;
    }

    public void WriteByte(byte value)
    {
        if (_length < Capacity - 1) {
            _text[_length++] = value;
            _text[_length] = 0;
        }
    }

    public void Write(string text)
    {
        fixed (byte* p = _text) {
            Text tail = new Text(p + _length, (ulong)(Capacity - _length));
            tail.Write(text);
            _length += tail.Length;
        }
    }

    public void WriteDec(long number)
    {
        fixed (byte* p = _text) {
            Text tail = new Text(p + _length, (ulong)(Capacity - _length));
            tail.WriteDec(number);
            _length += tail.Length;
        }
    }

    public void WriteDec(ulong number)
    {
        fixed (byte* p = _text) {
            Text tail = new Text(p + _length, (ulong)(Capacity - _length));
            tail.WriteDec(number);
            _length += tail.Length;
        }
    }

    [Native("Write")]
    public extern void Write(Interpolated text);

    public static void Draw(ref Canvas canvas, int x, int y, string text, uint color, int scale = 1)
    {
        fixed (Canvas* c = &canvas) {
            App.SystemFont->Draw(c, x, y, text, color, scale);
        }
    }

    public void DrawClipped(ref Canvas canvas, int x, int y, uint color, int maxWidth)
    {
        fixed (Canvas* c = &canvas) {
            fixed (byte* p = _text) {
                App.SystemFont->DrawClipped(c, x, y, p, color, maxWidth);
            }
        }
    }

    public void DrawCentered(ref Canvas canvas, Rect box, uint color)
    {
        fixed (Canvas* c = &canvas) {
            fixed (byte* p = _text) {
                App.SystemFont->DrawCentered(c, box, p, color);
            }
        }
    }
}
