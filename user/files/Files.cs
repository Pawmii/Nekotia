// files — the file manager: a directory listing (folders first) and a preview of the selected file.
//
//   click / ↑↓          select            double click / Enter  open: a folder, a program in /bin (runs it), a text file
//   Backspace / ←      the parent folder  wheel                  scroll
//   Delete (twice)     remove             Ctrl+N                 new folder
//   Ctrl+C             the path → clipboard   Ctrl+V             copy the file whose path is on the clipboard here
//   drag               a file to another window: its path; dropped here (on a folder: into it) a file is copied
//   F5 refresh, F2 rename, Ctrl+L edit location, Alt+Left/Right history
using Nekotia;
using Nekotia.Gui;
using Nekotia.User;

namespace FilesApp;

public unsafe struct Item
{
    public fixed byte Name[64];
    public byte Type;        // 1 file, 2 directory, 3 device
    public ulong Size;
}

public static unsafe class Program
{
    const int MaxItems = 512;
    const int Toolbar = 50, Header = 32, Row = 28, Status = 30, MaxHistory = 32;
    const int Location = 1, Create = 2, Rename = 3;
    static int Sidebar => _win->Width >= 700 && _win->Height >= 320 ? 150 : 0;
    static int Split => Sidebar + (_win->Width - Sidebar) / 2;
    static byte* _history;
    static int _current = -1, _last = -1;
    static byte* _input;
    static int _edit, _length;
    static bool _replace;

    static Window* _win;
    static SmoothFont* _font;
    static Font* _mono;          // the preview (text files are made of columns) and the arrows
    static byte* _path;          // current folder, absolute
    static Item* _items;
    static int _count, _selected = -1, _scroll;
    static byte* _preview;       // text of the selected file (NUL-terminated), or null
    static long _previewSize;
    static byte* _status;
    static bool _confirmDelete;
    static ulong _lastClick;
    static int _lastClickRow = -1;
    static int _hoverButton = -1;
    static int _pressRow = -1, _pressX, _pressY;   // may become a drag
    static bool _dropHere;       // something is dragged over the list…
    static int _dropRow = -1;    // …over this folder

    public static int Main(string[] args)
    {
        if (App.Connect() < 0) {
            Console.WriteLine("files: no desktop is running (start one with `nekowm`)");
            return 1;
        }
        _font = App.UiFont;
        _mono = App.SystemFont;
        _path = (byte*)Memory.AllocZeroed(File.MaxPath);
        _items = Memory.NewArray<Item>(MaxItems);
        _preview = (byte*)Memory.AllocZeroed(8192);
        _status = (byte*)Memory.AllocZeroed(160);
        _history = (byte*)Memory.AllocZeroed(MaxHistory * File.MaxPath);
        _input = (byte*)Memory.AllocZeroed(File.MaxPath);
        _win = Memory.New<Window>();
        if (App.CreateWindow("File Explorer", 880, 536, 0, out *_win) < 0)
            return 1;
        if (!Navigate(Str.Bytes(args.Length > 0 ? args[0] : "/")))
            Navigate(Str.Bytes("/"));
        while (true) {
            Message m = default;
            if (App.Next(out m, -1) < 0 || m.Type == Protocol.Close)
                break;
            if (m.Type == Protocol.Configure) {
                App.Resize(ref *_win, m.Width < 480 ? 480 : m.Width, m.Height < 300 ? 300 : m.Height);
                if (_scroll + ListRows() > _count)
                    _scroll = _count > ListRows() ? _count - ListRows() : 0;
                Draw();
            } else if (m.Type == Protocol.Key && m.Value != 0) {
                OnKey(m.Code, m.Codepoint, m.Mods);
            } else if (m.Type == Protocol.Pointer) {
                OnPointer(&m);
            } else if (m.Type == Protocol.DragOver) {
                AimDrop(true, m.X, m.Y);
            } else if (m.Type == Protocol.DragLeave) {
                AimDrop(false, 0, 0);
            } else if (m.Type == Protocol.Drop) {
                OnDrop(m.X, m.Y);
            }
        }
        App.Destroy(ref *_win);
        return 0;
    }

    // ---------------------------------------------------------------- the folder

    static bool Navigate(byte* path, int historyIndex = -1)
    {
        long result = File.ChangeDirectory(path);
        if (result >= 0) {
            result = File.CurrentDirectory(_path, File.MaxPath);
            if (result < 0)
                File.ChangeDirectory(_path);
        }
        if (result < 0) {
            Say(Process.ErrorText(result));
            Draw();
            return false;
        }
        if (historyIndex >= 0)
            _current = historyIndex;
        else if (_current < 0 || !Str.Equals(_path, _history + _current * File.MaxPath)) {
            if (_current == MaxHistory - 1) {
                Memory.Move(_history, _history + File.MaxPath, (MaxHistory - 1) * File.MaxPath);
                _current--;
            }
            _current++;
            _last = _current;
            Memory.Copy(_history + _current * File.MaxPath, _path, File.MaxPath);
        }
        Load();
        Draw();
        return true;
    }

    static void History(int direction)
    {
        int index = _current + direction;
        if (index >= 0 && index <= _last)
            Navigate(_history + index * File.MaxPath, index);
    }

    static void Say(string text)
    {
        Text t = new Text(_status, 160);
        t.Write(text);
    }

    /// Path of item `i` into `out`.
    static void ItemPath(int i, byte* output)
    {
        Path.Join(_path, _items[i].Name, output, File.MaxPath);
    }

    static void Load()
    {
        _edit = 0;
        _lastClickRow = -1;
        _count = 0;
        _scroll = 0;
        _previewSize = 0;
        _selected = -1;
        _preview[0] = 0;
        _confirmDelete = false;
        int fd = File.Open(_path, File.Read);
        if (fd < 0) {
            Text t = new Text(_status, 160);
            t.Write("cannot open the folder: ");
            t.Write(Process.ErrorText(fd));
            return;
        }
        DirEntry e = default;
        for (uint i = 0; _count < MaxItems && File.ReadDirectory(fd, i, out e) == 1; i++) {
            Item* it = &_items[_count++];
            for (int k = 0; k < 64; k++)
                it->Name[k] = e.Name[k];
            it->Type = e.Type;
            it->Size = e.Size;
        }
        File.Close(fd);
        Sort();
        Text s = new Text(_status, 160);
        if (_count == MaxItems)
            s.Write("Showing first 512 items");
        else if (_count == 1)
            s.Write("1 item");
        else
            s.Write($"{_count} items");
    }

    static bool Before(Item* a, Item* b)
    {
        bool ad = a->Type == 2, bd = b->Type == 2;
        if (ad != bd)
            return ad;
        for (int k = 0; k < 64; k++) {
            byte x = a->Name[k], y = b->Name[k];
            if (x >= 'A' && x <= 'Z')
                x = (byte)(x + 32);
            if (y >= 'A' && y <= 'Z')
                y = (byte)(y + 32);
            if (x != y)
                return x < y;
            if (x == 0)
                return false;
        }
        return false;
    }

    static void Sort()
    {
        for (int i = 1; i < _count; i++) {
            Item key = _items[i];
            int j = i - 1;
            while (j >= 0 && Before(&key, &_items[j])) {
                _items[j + 1] = _items[j];
                j--;
            }
            _items[j + 1] = key;
        }
    }

    static void Up() => Navigate(Str.Bytes(".."));

    static void Select(int i)
    {
        if (i < 0 || i >= _count)
            return;
        _selected = i;
        if (_confirmDelete)
            Say("Cancelled");
        _confirmDelete = false;
        int visible = ListRows();
        if (_selected < _scroll)
            _scroll = _selected;
        if (_selected >= _scroll + visible)
            _scroll = _selected - visible + 1;
        LoadPreview();
        Draw();
    }

    static void LoadPreview()
    {
        _preview[0] = 0;
        _previewSize = 0;
        if (_selected < 0 || _items[_selected].Type != 1)
            return;
        int fd = File.Open(_items[_selected].Name, File.Read);
        if (fd < 0)
            return;
        long n = File.ReadBytes(fd, _preview, 8191);
        File.Close(fd);
        if (n < 0)
            n = 0;
        _preview[n] = 0;
        _previewSize = n;
        for (long i = 0; i < n; i++) {
            if (_preview[i] == 0 || (_preview[i] < 9 && _preview[i] != 0)) {   // binary: no text preview
                _preview[0] = 0;
                _previewSize = -1;
                return;
            }
        }
    }

    static bool IsProgram(int i)
    {
        return Str.StartsWith(_path, "/bin") && (_path[4] == 0 || (_path[4] == '/' && _path[5] == 0)) && _items[i].Type == 1;
    }

    static void Open(int i)
    {
        if (i < 0 || i >= _count)
            return;
        if (_items[i].Type == 2) {
            Navigate(_items[i].Name);
            return;
        }
        if (IsProgram(i)) {
            byte* p = stackalloc byte[File.MaxPath];
            ItemPath(i, p);
            long pid = Process.Start(p, null);
            Text t = new Text(_status, 160);
            if (pid < 0) {
                t.Write("cannot start: ");
                t.Write(Process.ErrorText(pid));
            } else {
                t.Write($"started {_items[i].Name} (pid {pid})");
            }
            Draw();
            return;
        }
        Select(i);
    }

    static void Delete()
    {
        if (_selected < 0)
            return;
        if (!_confirmDelete) {
            _confirmDelete = true;
            Text t = new Text(_status, 160);
            t.Write("Confirm delete: ");
            t.Write(_items[_selected].Name);
            Draw();
            return;
        }
        long r = File.Delete(_items[_selected].Name);
        int keep = _selected;
        Load();
        Text t2 = new Text(_status, 160);
        if (r < 0) {
            t2.Write("cannot remove: ");
            t2.Write(Process.ErrorText(r));
        } else {
            t2.Write("removed");
        }
        Select(keep < _count ? keep : _count - 1);
        Draw();
    }

    static void BeginEdit(int mode)
    {
        if (mode == Rename && _selected < 0)
            return;
        _edit = mode;
        _confirmDelete = false;
        _lastClickRow = -1;
        Text input = new Text(_input, File.MaxPath);
        if (mode == Location)
            input.Write(_path);
        if (mode == Rename)
            input.Write(_items[_selected].Name);
        _length = input.Length;
        _replace = _length > 0;
        Say(mode == Create ? "New folder name" : mode == Rename ? "Rename selected item" : "Go to folder");
        Draw();
    }

    static void EditKey(uint code, uint cp)
    {
        if (code == Keys.Escape) {
            _edit = 0;
            Say("Cancelled");
        } else if (code == Keys.Enter || cp == '\n') {
            ApplyEdit();
        } else if (code == Keys.Backspace) {
            if (_replace)
                _length = 0;
            else if (_length > 0) {
                do { _length--; } while (_length > 0 && (_input[_length] & 0xC0) == 0x80);
            }
            _replace = false;
            _input[_length] = 0;
        } else if (code == Keys.End || code == Keys.Right)
            _replace = false;
        else if (cp == 1)
            _replace = true;
        else if (cp >= 32 && cp <= 0x10FFFF && (cp != '/' || _edit == Location)) {
            byte* bytes = stackalloc byte[4];
            int n = Font.EncodeCodepoint(cp, bytes);
            if (_replace)
                _length = 0;
            _replace = false;
            if (_length + n < (_edit == Location ? File.MaxPath : 64)) {
                for (int i = 0; i < n; i++)
                    _input[_length++] = bytes[i];
                _input[_length] = 0;
            }
        }
        Draw();
    }

    static void ApplyEdit()
    {
        if (_length == 0)
            return;
        if (_edit == Location) {
            Navigate(_input);
            return;
        }
        if (Str.Equals(_input, ".") || Str.Equals(_input, "..") || File.Exists(_input)) {
            Say("Name already in use");
            return;
        }
        if ((int)Str.Length(_path) + _length + (_path[1] == 0 ? 0 : 1) >= File.MaxPath) {
            Say("Path too long");
            return;
        }
        long result = _edit == Create ? File.CreateDirectory(_input) : File.Rename(_items[_selected].Name, _input);
        if (result < 0) {
            Say(Process.ErrorText(result));
            return;
        }
        Load();
        for (int i = 0; i < _count; i++) {
            if (Str.Equals(_items[i].Name, _input)) {
                Select(i);
                break;
            }
        }
    }

    static void CopyPath()
    {
        if (_selected < 0)
            return;
        _confirmDelete = false;
        byte* p = stackalloc byte[File.MaxPath];
        ItemPath(_selected, p);
        if (!Str.Equals(Path.BaseName(p), _items[_selected].Name)) {
            Say("Path too long");
            Draw();
            return;
        }
        App.SetClipboard(p, (long)Str.Length(p));
        Say("path copied");
        Draw();
    }

    /// The clipboard holds a file's path: copy that file into this folder.
    static void Paste()
    {
        _confirmDelete = false;
        byte* from = stackalloc byte[File.MaxPath];
        long n = App.GetClipboard(from, File.MaxPath);
        while (n > 0 && (from[n - 1] == '\n' || from[n - 1] == ' '))
            from[--n] = 0;
        if (n <= 0 || !File.Exists(from)) {
            Say("the clipboard holds no file path");
            Draw();
            return;
        }
        CopyInto(from, _path);
    }

    /// Copies a file into a folder; never over something that is there.
    static void CopyInto(byte* from, byte* folder)
    {
        byte* to = stackalloc byte[File.MaxPath];
        Path.Join(folder, Path.BaseName(from), to, File.MaxPath);
        _confirmDelete = false;
        if (!File.Exists(from)) {
            Say("that is not a file");
        } else if (File.IsDirectory(from)) {
            Say("folders cannot be copied yet");
        } else if (Str.Equals(from, to)) {
            Say("that file is already here");
        } else if (!Str.Equals(Path.BaseName(from), Path.BaseName(to))) {
            Say("Path too long");
        } else if (File.Exists(to)) {
            Text t = new Text(_status, 160);
            t.Write("there already is a ");
            t.Write(to);
        } else {
            long r = Tool.CopyFile(from, to);
            Load();
            Text t = new Text(_status, 160);
            if (r < 0) {
                t.Write("cannot copy: ");
                t.Write(Process.ErrorText(r));
            } else {
                t.Write("copied to ");
                t.Write(to);
            }
        }
        Draw();
    }

    // ---------------------------------------------------------------- dragging

    /// The row at a place in the window, or -1.
    static int RowAt(int x, int y)
    {
        int start = Toolbar + Header;
        if (x < Sidebar || x >= Split || y < start || y >= start + ListRows() * Row)
            return -1;
        int row = _scroll + (y - start) / Row;
        return row < _count ? row : -1;
    }

    static void AimDrop(bool here, int x, int y)
    {
        int row = here ? RowAt(x, y) : -1;
        if (row >= 0 && _items[row].Type != 2)
            row = -1;
        if (here == _dropHere && row == _dropRow)
            return;
        _dropHere = here;
        _dropRow = row;
        Draw();
    }

    static void OnDrop(int x, int y)
    {
        AimDrop(true, x, y);
        int row = _dropRow;
        _dropHere = false;
        _dropRow = -1;
        byte* folder = stackalloc byte[File.MaxPath];
        if (row >= 0)
            ItemPath(row, folder);
        CopyInto(App.DropText, row >= 0 ? folder : _path);
    }

    static void StartDrag()
    {
        byte* p = stackalloc byte[File.MaxPath];
        ItemPath(_pressRow, p);
        App.StartDrag(ref *_win, _items[_pressRow].Name, p);
        _pressRow = -1;
        _lastClickRow = -1;
    }

    // ---------------------------------------------------------------- input

    static void OnKey(uint code, uint cp, uint mods)
    {
        if (_edit != 0) {
            EditKey(code, cp);
            return;
        }
        if (code == Keys.Escape && _confirmDelete) {
            _confirmDelete = false;
            Say("Cancelled");
            Draw();
        } else if ((mods & Keys.ModAlt) != 0 && (code == Keys.Left || code == Keys.Right))
            History(code == Keys.Left ? -1 : 1);
        else if (code == Keys.F2)
            BeginEdit(Rename);
        else if (cp == 12)
            BeginEdit(Location);
        else if (code == Keys.Down)
            Select(_selected < 0 ? 0 : _selected + 1);
        else if (code == Keys.Up)
            Select(_selected <= 0 ? 0 : _selected - 1);
        else if (code == Keys.Home)
            Select(0);
        else if (code == Keys.End)
            Select(_count - 1);
        else if (cp == '\n')
            Open(_selected);
        else if (cp == '\b' || code == Keys.Left)
            Up();
        else if (code == Keys.Delete)
            Delete();
        else if (code == Keys.F5) {
            Load();
            Draw();
        } else if (cp == 14)    // Ctrl+N
            BeginEdit(Create);
        else if (cp == 3)       // Ctrl+C
            CopyPath();
        else if (cp == 22)      // Ctrl+V
            Paste();
    }

    static Rect NavButton(int i) => new Rect(10 + 36 * i, 9, 32, 32);
    static Rect Address() => new Rect(122, 9, _win->Width - 260, 32);
    static Rect FolderButton() => new Rect(_win->Width - 128, 9, 118, 32);
    static Rect Place(int i) => new Rect(8, Toolbar + Header + i * 34, Sidebar - 16, 31);
    static Rect ActionButton(int i) => new Rect(_win->Width - 9 - (4 - i) * 75, _win->Height - Status + 2, 71, 26);
    static int ListRows() => (_win->Height - Toolbar - Header - Status) / Row;
    static string PlaceName(int i) => i switch {
        0 => "Home", 1 => "Root", 2 => "Disk", 3 => "Programs", 4 => "Settings", _ => "USB drives"
    };
    static string PlacePath(int i) => i switch {
        0 => "/home/neko", 1 => "/", 2 => "/mnt", 3 => "/bin", 4 => "/etc", _ => "/media"
    };
    static int ButtonAt(int x, int y)
    {
        for (int i = 0; i < 3; i++)
            if (NavButton(i).Contains(x, y))
                return i;
        if (FolderButton().Contains(x, y))
            return 3;
        if (Address().Contains(x, y))
            return 4;
        if (Sidebar > 0)
            for (int i = 0; i < 6; i++)
                if (Place(i).Contains(x, y))
                    return 5 + i;
        for (int i = 0; i < 4; i++)
            if (ActionButton(i).Contains(x, y))
                return 11 + i;
        return -1;
    }

    static void OnPointer(Message* m)
    {
        int x = m->X, y = m->Y;
        if (m->Code == Protocol.PointerWheel) {
            _scroll += (int)m->Value * 3;
            int max = _count - ListRows();
            _scroll = _scroll < 0 ? 0 : _scroll > (max < 0 ? 0 : max) ? (max < 0 ? 0 : max) : _scroll;
            Draw();
            return;
        }
        int hover = m->Code == Protocol.PointerLeave ? -1 : ButtonAt(x, y);
        if (hover != _hoverButton) {
            _hoverButton = hover;
            Draw();
        }
        if (m->Code == Protocol.PointerMove && _pressRow >= 0) {
            int dx = x - _pressX, dy = y - _pressY;
            if ((m->Value & 1) == 0)
                _pressRow = -1;
            else if (dx * dx + dy * dy > 36)
                StartDrag();
            return;
        }
        if (m->Code == Protocol.PointerButton && m->Codepoint == 0)
            _pressRow = -1;
        if (m->Code != Protocol.PointerButton || m->Value == 0 || m->Codepoint != 0)
            return;
        if (_edit != 0) {
            if (hover == 3)
                ApplyEdit();
            else if (hover != 4) {
                _edit = 0;
                Say("Cancelled");
            }
            Draw();
            return;
        }
        if (hover >= 0) {
            if (hover < 2) History(hover == 0 ? -1 : 1);
            else if (hover == 2) Up();
            else if (hover == 3) BeginEdit(Create);
            else if (hover == 4) BeginEdit(Location);
            else if (hover < 11) Navigate(Str.Bytes(PlacePath(hover - 5)));
            else if (hover == 11) CopyPath();
            else if (hover == 12) Paste();
            else if (hover == 13) BeginEdit(Rename);
            else Delete();
            return;
        }
        int row = RowAt(x, y);
        if (row >= 0) {
            ulong now = Time.UptimeMs();
            if (row == _lastClickRow && now - _lastClick < 400) {
                _lastClickRow = -1;
                Open(row);
                return;
            }
            _lastClick = now;
            _lastClickRow = row;
            Select(row);
            _pressRow = row;
            _pressX = x;
            _pressY = y;
        }
    }

    // ---------------------------------------------------------------- drawing

    static void Icon(Canvas* c, int x, int y, byte type)
    {
        if (type == 2) {   // a folder
            c->FillRoundRect(new Rect(x, y + 2, 7, 4), 1, 0xE0B45A);
            c->FillRoundRect(new Rect(x, y + 4, 16, 11), 2, 0xF2C66D);
        } else if (type == 3) {
            c->FillRoundRect(new Rect(x + 1, y + 2, 14, 12), 2, Theme.TextMuted);
        } else {
            c->FillRoundRect(new Rect(x + 2, y, 12, 16), 2, 0xC9C5DA);
            c->FillRect(new Rect(x + 4, y + 5, 8, 1), 0x8E89A6);
            c->FillRect(new Rect(x + 4, y + 8, 8, 1), 0x8E89A6);
            c->FillRect(new Rect(x + 4, y + 11, 6, 1), 0x8E89A6);
        }
    }

    static void Draw()
    {
        Canvas* c = &_win->Canvas;
        int w = _win->Width, h = _win->Height, left = Sidebar, split = Split;
        int bottom = h - Status;
        c->Clear(Theme.Window);
        c->GradientV(new Rect(0, 0, w, Toolbar), 0x2A2540, 0x221E33);
        c->HLine(0, Toolbar - 1, w, Theme.Border);
        for (int i = 0; i < 3; i++) {
            Rect button = NavButton(i);
            bool enabled = i == 0 ? _current > 0 : i == 1 ? _current < _last : _path[1] != 0;
            if (_hoverButton == i && enabled)
                c->FillRoundRect(button, 6, Theme.SurfaceHover);
            _mono->DrawCentered(c, button, i == 0 ? "←" : i == 1 ? "→" : "↑", enabled ? Theme.Text : Theme.TextMuted);
        }
        Theme.Button(c, _font, FolderButton(), _edit == 0 ? "+ New folder" : _edit == Location ? "Go" : _edit == Create ? "Create" : "Rename",
            _edit != 0 ? 3 : _hoverButton == 3 ? 1 : 0);
        Rect field = Address();
        Theme.Field(c, field, _edit != 0 || _hoverButton == 4);
        if (_edit == 0)
            _font->Draw(c, field.X + 10, field.Y + 16, _path, Theme.Text, 255, field.W - 20);
        else {
            byte* visible = _input;
            while (_font->Measure(visible) > field.W - 24)
                Font.NextCodepoint(ref visible);
            int width = _font->Measure(visible);
            if (_replace)
                c->FillRect(new Rect(field.X + 10, field.Y + 6, width, 20), 0x594578);
            _font->Draw(c, field.X + 10, field.Y + 16, visible, Theme.Text);
            c->VLine(field.X + 11 + width, field.Y + 7, 18, Theme.Accent);
        }
        if (left > 0) {
            c->FillRect(new Rect(0, Toolbar, left, bottom - Toolbar), 0x191625);
            _font->Draw(c, 16, Toolbar + 17, "PLACES", Theme.TextMuted);
            for (int i = 0; i < 6; i++) {
                Rect r = Place(i);
                bool current = Str.Equals(_path, PlacePath(i));
                if (current || _hoverButton == 5 + i)
                    c->FillRoundRect(r, 6, current ? 0x413354u : Theme.SurfaceHover);
                Icon(c, r.X + 9, r.Y + 7, i == 2 ? (byte)3 : (byte)2);
                _font->Draw(c, r.X + 35, r.Y + 16, PlaceName(i), current ? Theme.Accent : Theme.Text);
            }
            c->VLine(left - 1, Toolbar, bottom - Toolbar, Theme.Border);
        }
        _font->Draw(c, left + 14, Toolbar + 17, "NAME", Theme.TextMuted);
        _font->Draw(c, split - 49, Toolbar + 17, "SIZE", Theme.TextMuted);
        c->HLine(left, Toolbar + Header - 1, split - left, Theme.Border);
        int rows = ListRows();
        byte* size = stackalloc byte[24];
        for (int r = 0; r < rows && _scroll + r < _count; r++) {
            int i = _scroll + r;
            Item* it = &_items[i];
            Rect line = new Rect(left + 5, Toolbar + Header + r * Row, split - left - 10, Row);
            if (i == _selected)
                c->FillRoundRect(line, 5, 0x43345F);
            if (i == _dropRow)
                c->DrawRoundRect(line, 5, Theme.Accent);
            Icon(c, line.X + 8, line.Y + 6, it->Type);
            _font->Draw(c, line.X + 34, line.Y + 14, it->Name, Theme.Text, 255, line.W - (it->Type == 1 ? 118 : 44));
            if (it->Type == 1) {
                Text t = new Text(size, 24);
                t.Write($"{it->Size:size}");
                _font->Draw(c, line.Right - _font->Measure(size) - 10, line.Y + 14, size, Theme.TextMuted);
            }
        }
        if (_count == 0)
            _font->Draw(c, left + 16, Toolbar + Header + 22, "Empty folder", Theme.TextMuted);
        if (_count > rows) {
            int track = bottom - Toolbar - Header;
            int thumb = track * rows / _count;
            if (thumb < 18) thumb = 18;
            c->FillRoundRect(new Rect(split - 6, Toolbar + Header + (track - thumb) * _scroll / (_count - rows), 4, thumb), 2, Theme.TextMuted);
        }
        c->VLine(split, Toolbar, bottom - Toolbar, Theme.Border);
        if (_dropHere && _dropRow < 0)
            c->DrawRoundRect(new Rect(left + 2, Toolbar + Header + 2, split - left - 4, bottom - Toolbar - Header - 4), 6, Theme.Accent);

        int px = split + 16, py = Toolbar + 9, pw = w - px - 14;
        _font->Draw(c, px, py + 8, "PREVIEW", Theme.TextMuted);
        py += 36;
        if (_selected >= 0) {
            Item* it = &_items[_selected];
            Icon(c, px, py, it->Type);
            _font->Draw(c, px + 24, py + 8, it->Name, Theme.Accent, 255, pw - 24);
            py += 26;
            byte* info = stackalloc byte[80];
            Text t = new Text(info, 80);
            if (it->Type == 2)
                t.Write("Folder · Enter to open");
            else if (it->Type == 3)
                t.Write("Device");
            else if (IsProgram(_selected))
                t.Write($"Program · {it->Size:size} · Enter to run");
            else if (_previewSize < 0)
                t.Write($"Binary file · {it->Size:size}");
            else
                t.Write($"Text file · {it->Size:size}");
            _font->Draw(c, px, py + 8, info, Theme.TextMuted, 255, pw);
            py += 28;
            if (_previewSize > 0)
                DrawText(c, new Rect(px, py, pw, bottom - py - 12));
        } else {
            int cx = split + (w - split) / 2, cy = (Toolbar + bottom) / 2;
            c->FillRoundRect(new Rect(cx - 26, cy - 50, 23, 15), 4, 0xD79249);
            c->FillRoundRect(new Rect(cx - 26, cy - 43, 52, 32), 5, 0xEBAB59);
            c->FillRoundRect(new Rect(cx - 21, cy - 39, 42, 16), 2, 0xFFF1C6);
            c->FillRoundRect(new Rect(cx - 26, cy - 33, 52, 24), 4, 0xFFD37D);
            _font->DrawCentered(c, new Rect(px, cy + 7, pw, 22), "Select a file to preview", Theme.Text);
            _font->DrawCentered(c, new Rect(px, cy + 31, pw, 22), "Ctrl+L to enter a path", Theme.TextMuted);
        }
        c->FillRect(new Rect(0, bottom, w, Status), 0x15131E);
        _font->Draw(c, 12, bottom + 15, _status, _confirmDelete ? Theme.Warn : Theme.TextMuted, 255, w - 334);
        if (_edit != 0) {
            _font->Draw(c, w - 230, bottom + 15, "Enter to apply · Esc to exit", Theme.TextMuted);
        } else {
            for (int i = 0; i < 4; i++) {
                Rect button = ActionButton(i);
                bool enabled = i == 1 || _selected >= 0;
                if (enabled && _hoverButton == 11 + i)
                    c->FillRoundRect(button, 5, Theme.SurfaceHover);
                _font->DrawCentered(c, button, i == 0 ? "Copy" : i == 1 ? "Paste" : i == 2 ? "Rename" : _confirmDelete ? "Confirm" : "Delete",
                    !enabled ? Theme.TextMuted : i == 3 ? Theme.Accent : Theme.Text);
            }
        }
        App.Present(ref *_win);
    }

    /// The preview text, wrapped at the pane's width, as many lines as fit.
    static void DrawText(Canvas* c, Rect box)
    {
        c->FillRoundRect(box, 6, 0x15131E);
        int cols = (box.W - 16) / _mono->Width, lines = (box.H - 12) / _mono->Height;
        int x = 0, y = 0;
        byte* s = _preview;
        uint cp;
        bool wordStart = true;
        while ((cp = Font.NextCodepoint(ref s)) != 0 && y < lines) {
            if (cp == '\r')
                continue;
            if (cp == '\t')
                cp = ' ';
            // Keep short words together. Long tokens can span multiple lines.
            int width = 1;
            if (wordStart && cp > ' ' && x > 0) {
                byte* next = s;
                while (width <= cols && Font.NextCodepoint(ref next) > ' ')
                    width++;
            }
            wordStart = cp <= ' ';
            if (cp == '\n' || x == cols || (width <= cols && x + width > cols)) {
                x = 0;
                y++;
                if (wordStart)
                    continue;
                if (y >= lines)
                    break;
            }
            _mono->DrawChar(c, box.X + 8 + x * _mono->Width, box.Y + 6 + y * _mono->Height, cp, Theme.Text);
            x++;
        }
    }
}
