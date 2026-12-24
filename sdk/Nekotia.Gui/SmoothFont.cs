using Nekotia.User;

namespace Nekotia.Gui;

/// <summary>One character of a <see cref="SmoothFont"/>, exactly as it is in the file.</summary>
public struct SmoothGlyph
{
    public uint Codepoint;
    public uint Offset;            // of the bitmap, from the start of the file
    public short Left, Top;        // bitmap position: from the pen, and up from the baseline
    public ushort Width, Height;
    public ushort Advance;         // 1/64 pixel
    public ushort Reserved;
}

/// <summary>
/// An anti-aliased proportional font, baked at one size by scripts/bake-font.py (.nkf: a table of glyphs and
/// their coverage bitmaps). Text is UTF-8. For grids of characters (the terminal) there is <see cref="Font"/>.
/// </summary>
public unsafe struct SmoothFont
{
    const uint Magic = 0x31464B4E;   // "NKF1"
    const int HeaderBytes = 12;

    public byte* Data;
    public SmoothGlyph* Glyphs;
    public int Count;
    public int Height;               // of a line
    public int Ascent;
    public int CapHeight;            // of "H": what looks like the height of a label

    public bool Loaded => Data != null;

    public static bool Load(string path, out SmoothFont font)
    {
        font = default;
        long fd = File.Open(path, File.Read);
        if (fd < 0)
            return false;
        FileStat st = default;
        File.Stat((int)fd, out st);
        byte* data = st.Size > HeaderBytes && st.Size < (1 << 22) ? (byte*)Memory.Alloc(st.Size) : null;
        long got = data == null ? -1 : File.ReadBytes((int)fd, data, st.Size);
        File.Close((int)fd);
        if (got != (long)st.Size || *(uint*)data != Magic) {
            Memory.Free(data);
            return false;
        }
        ushort* header = (ushort*)(data + 4);
        int count = header[3];
        SmoothGlyph* glyphs = (SmoothGlyph*)(data + HeaderBytes);
        bool ok = count > 0 && HeaderBytes + (long)count * sizeof(SmoothGlyph) <= got;
        for (int i = 0; ok && i < count; i++)
            ok = glyphs[i].Offset + (long)glyphs[i].Width * glyphs[i].Height <= got;
        if (!ok) {
            Memory.Free(data);
            return false;
        }
        font.Data = data;
        font.Glyphs = glyphs;
        font.Count = count;
        font.Height = header[0];
        font.Ascent = header[1];
        font.CapHeight = header[2];
        return true;
    }

    /// <summary>The glyph for <paramref name="cp"/>, or the one for '?'.</summary>
    public SmoothGlyph* Find(uint cp)
    {
        int low = 0, high = Count - 1;
        while (low <= high) {
            int mid = (low + high) / 2;
            uint at = Glyphs[mid].Codepoint;
            if (at == cp)
                return &Glyphs[mid];
            if (at < cp)
                low = mid + 1;
            else
                high = mid - 1;
        }
        return cp == '?' ? &Glyphs[0] : Find('?');
    }

    /// <summary>Width of one line of text in pixels.</summary>
    public int Measure(byte* text)
    {
        if (!Loaded)
            return 0;
        int pen = 0;
        byte* s = text;
        uint cp;
        while ((cp = Font.NextCodepoint(ref s)) != 0 && cp != '\n')
            pen += Find(cp)->Advance;
        return (pen + 32) >> 6;
    }

    public int Measure(string text) => Measure(Str.Bytes(text));

    void DrawGlyph(Canvas* c, SmoothGlyph* g, int x, int baseline, uint color, uint alpha)
    {
        int left = x + g->Left, top = baseline - g->Top;
        Rect box = new Rect(left, top, g->Width, g->Height).Intersect(c->Clip);
        for (int y = box.Y; y < box.Bottom; y++) {
            byte* cover = Data + g->Offset + (y - top) * g->Width - left;
            uint* row = c->Row(y);
            for (int px = box.X; px < box.Right; px++) {
                uint a = cover[px];
                if (a != 0)
                    row[px] = Color.Blend(row[px], color, a * alpha / 255);
            }
        }
    }

    /// <summary>
    /// One line of text whose capitals are centred on <paramref name="middle"/>; cut with "…" when it is wider
    /// than <paramref name="maxWidth"/> (0 = no limit). Returns the width drawn.
    /// </summary>
    public int Draw(Canvas* c, int x, int middle, byte* text, uint color, uint alpha = 255, int maxWidth = 0)
    {
        if (!Loaded)
            return 0;
        int baseline = middle + (CapHeight + 1) / 2;
        bool cut = maxWidth > 0 && Measure(text) > maxWidth;
        SmoothGlyph* dots = Find(0x2026);
        int limit = cut ? (maxWidth << 6) - dots->Advance : 0;
        if (cut && limit < 0)
            return 0;
        int pen = 0;
        byte* s = text;
        uint cp;
        while ((cp = Font.NextCodepoint(ref s)) != 0 && cp != '\n') {
            SmoothGlyph* g = Find(cp);
            if (cut && pen + g->Advance > limit) {
                DrawGlyph(c, dots, x + ((pen + 32) >> 6), baseline, color, alpha);
                pen += dots->Advance;
                break;
            }
            DrawGlyph(c, g, x + ((pen + 32) >> 6), baseline, color, alpha);
            pen += g->Advance;
        }
        return (pen + 32) >> 6;
    }

    public int Draw(Canvas* c, int x, int middle, string text, uint color, uint alpha = 255, int maxWidth = 0) =>
        Draw(c, x, middle, Str.Bytes(text), color, alpha, maxWidth);

    /// <summary>One line centred in <paramref name="box"/>, cut when it does not fit.</summary>
    public void DrawCentered(Canvas* c, Rect box, byte* text, uint color, uint alpha = 255)
    {
        int w = Measure(text);
        if (w > box.W)
            w = box.W;
        Draw(c, box.X + (box.W - w) / 2, box.Y + box.H / 2, text, color, alpha, box.W);
    }

    public void DrawCentered(Canvas* c, Rect box, string text, uint color, uint alpha = 255) =>
        DrawCentered(c, box, Str.Bytes(text), color, alpha);
}
