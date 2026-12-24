/*
 * libnsfb surface for Nekotia: a window on the desktop (nekowm or any server of the Nekotia window protocol,
 * sdk/Nekotia.Gui/Protocol.cs). Part of ports/netsurf.sh, copied into libnsfb/src/surface/.
 *
 * The program is a Linux binary; the protocol needs Nekotia's own system calls (IPC channels, shared memory,
 * mmap of it, poll), which the Linux layer passes through at 0x4E00 + n (runtime/src/core/linux.cpp).
 * Pixels: two XRGB8888 buffers in one shared memory object; libnsfb draws into the back one, update() sends
 * Damage, waits for the server to Release the other, copies the changed rectangle across and swaps.
 * Input: Key/Pointer messages become libnsfb events (US key positions; the shift state rides along as
 * shift key events); Close becomes NSFB_CONTROL_QUIT; Configure (the user resized) becomes NSFB_EVENT_RESIZE.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "libnsfb.h"
#include "libnsfb_event.h"
#include "libnsfb_plot.h"

#include "nsfb.h"
#include "plot.h"
#include "surface.h"

/* ---- Nekotia system calls through the Linux layer */

static long nk(long n, long a, long b, long c, long d)
{
    long r;
    register long r10 __asm__("r10") = d;
    __asm__ volatile("syscall" : "=a"(r) : "a"(0x4E00 + n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return r;
}

enum { NK_POLL = 36, NK_MMAP = 37, NK_SHM = 39, NK_CONNECT = 65, NK_SEND = 67, NK_RECV = 68, NK_UNMAP = 34, NK_CLOSE = 17 };

struct nk_pollfd {
    int32_t fd;
    uint16_t events, revents;
};

/* ---- the protocol */

struct msg {
    uint32_t type, window;
    int32_t x, y, width, height;
    uint32_t code, value, codepoint, mods, flags, reserved;
    char text[64];
};

enum {
    HELLO = 1, CREATE = 2, ATTACH = 3, DAMAGE = 4, SET_TITLE = 5, DESTROY = 6,
    WELCOME = 101, CONFIGURE = 102, CLOSE = 103, FOCUS = 104, KEY = 105, POINTER = 106, FRAME = 107, RELEASE = 108,
    P_MOVE = 0, P_BUTTON = 1, P_WHEEL = 2, P_ENTER = 3, P_LEAVE = 4,
    FLAG_DOUBLE = 8, MOD_SHIFT = 1, MOD_CTRL = 2, MOD_ALT = 4
};

struct nekotia {
    int fd;
    uint8_t* base;          /* both buffers */
    size_t buffer_bytes;
    int back;               /* the buffer libnsfb draws into */
    int width, height;
    int pending_attach;     /* new shm after a resize, sent with the next update */
    struct msg queue[64];   /* messages that arrived while update() waited */
    int head, count;
    uint32_t mods;          /* modifier state already reported */
    bool open;
};

static struct nekotia g;

static long send_msg(struct msg* m, int attach)
{
    for (int tries = 0; tries < 200; tries++) {
        long r = nk(NK_SEND, g.fd, (long)m, sizeof(*m), attach);
        if (r != -17) /* kErrBusy: the server's queue is full for a moment */
            return r;
        usleep(2000);
    }
    return -17;
}

static long recv_msg(struct msg* m)
{
    int fd_out = -1;
    long n = nk(NK_RECV, g.fd, (long)m, sizeof(*m), (long)&fd_out);
    if (fd_out >= 0)
        close(fd_out);
    return n;
}

static void keep(const struct msg* m)
{
    /* update() can read a whole channel of input before RELEASE. Do not evict
     * the quit request or fill the local queue with intermediate positions. */
    if (m->type == FRAME || m->type == FOCUS || (g.count && g.queue[g.head].type == CLOSE))
        return;
    if (m->type == CLOSE)
        g.count = 0;
    if (g.count && m->type == POINTER && m->code == P_MOVE) {
        struct msg* last = &g.queue[(g.head + g.count - 1) % 64];
        if (last->type == POINTER && last->code == P_MOVE) {
            *last = *m;
            return;
        }
        if (g.count == 64)
            return;
    }
    if (g.count == 64) {
        g.head = (g.head + 1) % 64;
        g.count--;
    }
    g.queue[(g.head + g.count) % 64] = *m;
    g.count++;
}

/* Two buffers of width × height in fresh shared memory; the fd, or < 0. */
static long new_buffers(int width, int height)
{
    size_t bytes = (size_t)width * height * 4;
    long shm = nk(NK_SHM, bytes * 2, 0, 0, 0);
    if (shm < 0)
        return shm;
    long at = nk(NK_MMAP, shm, bytes * 2, 1, 0);
    if (at < 0) {
        close(shm);
        return at;
    }
    if (g.base)
        nk(NK_UNMAP, (long)g.base, g.buffer_bytes * 2, 0, 0);
    g.base = (uint8_t*)at;
    g.buffer_bytes = bytes;
    g.back = 0;
    g.width = width;
    g.height = height;
    return shm;
}

static void point(nsfb_t* nsfb)
{
    nsfb->ptr = g.base + (size_t)g.back * g.buffer_bytes;
    nsfb->linelen = g.width * 4;
}

/* ---- surface routines */

static int nk_defaults(nsfb_t* nsfb)
{
    nsfb->width = 1024;
    nsfb->height = 700;
    nsfb->format = NSFB_FMT_XRGB8888;
    select_plotters(nsfb);
    return 0;
}

static int nk_initialise(nsfb_t* nsfb)
{
    if (g.open)
        return -1;
    long fd = nk(NK_CONNECT, (long)"display", 0, 0, 0);
    if (fd < 0) {
        fprintf(stderr, "netsurf: no desktop is running (start one with `nekowm`), error %ld\n", fd);
        return -1;
    }
    g.fd = (int)fd;
    struct msg m = {0};
    m.type = HELLO;
    m.value = 1;
    send_msg(&m, -1);
    int screen_w = 0, screen_h = 0;
    for (;;) {
        long n = recv_msg(&m);
        if (n <= 0) {
            fprintf(stderr, "netsurf: the desktop did not answer (%ld)\n", n);
            return -1;
        }
        if (m.type == WELCOME) {
            screen_w = m.width;
            screen_h = m.height;
            break;
        }
    }
    /* What NetSurf asked for, but never larger than the screen leaves room for. */
    if (screen_w > 0 && nsfb->width > screen_w - 40)
        nsfb->width = screen_w - 40;
    if (screen_h > 0 && nsfb->height > screen_h - 90)
        nsfb->height = screen_h - 90;
    long shm = new_buffers(nsfb->width, nsfb->height);
    if (shm < 0) {
        fprintf(stderr, "netsurf: no shared memory for a %dx%d window (%ld)\n", nsfb->width, nsfb->height, shm);
        return -1;
    }
    memset(m.text, 0, sizeof m.text);
    m.type = CREATE;
    m.window = 1;
    m.width = g.width;
    m.height = g.height;
    m.flags = FLAG_DOUBLE | 4; /* double buffered, centred */
    strcpy(m.text, "NetSurf");
    long r = send_msg(&m, (int)shm);
    close(shm);
    if (r < 0) {
        fprintf(stderr, "netsurf: the desktop refused the window (%ld)\n", r);
        return -1;
    }
    g.pending_attach = -1;
    g.open = true;
    point(nsfb);
    return 0;
}

static int nk_finalise(nsfb_t* nsfb)
{
    (void)nsfb;
    if (!g.open)
        return 0;
    struct msg m = {0};
    m.type = DESTROY;
    m.window = 1;
    send_msg(&m, -1);
    close(g.fd);
    g.open = false;
    return 0;
}

static int nk_geometry(nsfb_t* nsfb, int width, int height, enum nsfb_format_e format)
{
    (void)format;
    if (width <= 0)
        width = nsfb->width;
    if (height <= 0)
        height = nsfb->height;
    nsfb->format = NSFB_FMT_XRGB8888;
    select_plotters(nsfb);
    if (!g.open) { /* before initialise: just the size to open with */
        nsfb->width = width;
        nsfb->height = height;
        return 0;
    }
    if (width == g.width && height == g.height)
        return 0;
    long shm = new_buffers(width, height);
    if (shm < 0)
        return -1;
    if (g.pending_attach >= 0)
        close(g.pending_attach);
    g.pending_attach = (int)shm;
    nsfb->width = width;
    nsfb->height = height;
    point(nsfb);
    return 0;
}

/* US key positions (set-1 scancodes) → libnsfb key codes. */
static int keycode(uint32_t code)
{
    static const char row[] = "\0\0" "1234567890-=\0\0qwertyuiop[]\0\0asdfghjkl;'`\0\\zxcvbnm,./";
    switch (code) {
    case 0x01: return NSFB_KEY_ESCAPE;
    case 0x0E: return NSFB_KEY_BACKSPACE;
    case 0x0F: return NSFB_KEY_TAB;
    case 0x1C: case 0x11C: return NSFB_KEY_RETURN;
    case 0x39: return NSFB_KEY_SPACE;
    case 0x2A: return NSFB_KEY_LSHIFT;
    case 0x36: return NSFB_KEY_RSHIFT;
    case 0x1D: return NSFB_KEY_LCTRL;
    case 0x11D: return NSFB_KEY_RCTRL;
    case 0x38: return NSFB_KEY_LALT;
    case 0x138: return NSFB_KEY_RALT;
    case 0x148: return NSFB_KEY_UP;
    case 0x150: return NSFB_KEY_DOWN;
    case 0x14B: return NSFB_KEY_LEFT;
    case 0x14D: return NSFB_KEY_RIGHT;
    case 0x147: return NSFB_KEY_HOME;
    case 0x14F: return NSFB_KEY_END;
    case 0x149: return NSFB_KEY_PAGEUP;
    case 0x151: return NSFB_KEY_PAGEDOWN;
    case 0x152: return NSFB_KEY_INSERT;
    case 0x153: return NSFB_KEY_DELETE;
    }
    if (code >= 0x3B && code <= 0x44)
        return NSFB_KEY_F1 + (int)(code - 0x3B);
    if (code == 0x57)
        return NSFB_KEY_F11;
    if (code == 0x58)
        return NSFB_KEY_F12;
    if (code < sizeof(row) - 1 && row[code])
        return (unsigned char)row[code];
    return 0;
}

/* One protocol message → one libnsfb event (false when it means nothing to the program). */
static bool translate(nsfb_t* nsfb, const struct msg* m, nsfb_event_t* e)
{
    switch (m->type) {
    case CLOSE:
        e->type = NSFB_EVENT_CONTROL;
        e->value.controlcode = NSFB_CONTROL_QUIT;
        return true;
    case CONFIGURE:
        if (m->width < 200 || m->height < 150 || (m->width == g.width && m->height == g.height))
            return false;
        e->type = NSFB_EVENT_RESIZE;
        e->value.resize.w = m->width;
        e->value.resize.h = m->height;
        return true;
    case KEY: {
        /* Shift / ctrl as their own key events, so the program's modifier state follows ours. */
        int k = keycode(m->code);
        if (!k)
            return false;
        e->type = m->value ? NSFB_EVENT_KEY_DOWN : NSFB_EVENT_KEY_UP;
        e->value.keycode = k;
        g.mods = m->mods;
        return true;
    }
    case POINTER:
        switch (m->code) {
        case P_MOVE:
        case P_ENTER:
            e->type = NSFB_EVENT_MOVE_ABSOLUTE;
            e->value.vector.x = m->x;
            e->value.vector.y = m->y;
            e->value.vector.z = 0;
            return true;
        case P_BUTTON:
            e->type = m->value ? NSFB_EVENT_KEY_DOWN : NSFB_EVENT_KEY_UP;
            e->value.keycode = m->codepoint == 0 ? NSFB_KEY_MOUSE_1 : m->codepoint == 1 ? NSFB_KEY_MOUSE_3 : NSFB_KEY_MOUSE_2;
            return true;
        case P_WHEEL: {
            /* One notch = a press of button 4 (up) or 5 (down); the release follows in the next call. */
            e->type = NSFB_EVENT_KEY_DOWN;
            e->value.keycode = (int32_t)m->value < 0 ? NSFB_KEY_MOUSE_4 : NSFB_KEY_MOUSE_5;
            struct msg up = {0};
            up.type = 0xFFFF; /* our own marker: the release */
            keep(&up);
            return true;
        }
        }
        return false;
    }
    (void)nsfb;
    return false;
}

static int pending_wheel_release;

static bool nk_input(nsfb_t* nsfb, nsfb_event_t* event, int timeout)
{
    for (;;) {
        struct msg m;
        if (g.count) {
            m = g.queue[g.head];
            g.head = (g.head + 1) % 64;
            g.count--;
            if (m.type == 0xFFFF) { /* the release half of a wheel notch */
                event->type = NSFB_EVENT_KEY_UP;
                event->value.keycode = pending_wheel_release;
                return true;
            }
        } else {
            struct nk_pollfd p = {g.fd, 1, 0};
            long ready = nk(NK_POLL, (long)&p, 1, timeout < 0 ? -1L : timeout, 0);
            if (ready < 0)
                return false;
            if (ready == 0) {
                event->type = NSFB_EVENT_CONTROL;
                event->value.controlcode = NSFB_CONTROL_TIMEOUT;
                return true;
            }
            if (recv_msg(&m) <= 0) { /* the server is gone */
                event->type = NSFB_EVENT_CONTROL;
                event->value.controlcode = NSFB_CONTROL_QUIT;
                return true;
            }
        }
        if (m.type == RELEASE || m.type == FRAME || m.type == FOCUS)
            continue;
        if (translate(nsfb, &m, event)) {
            if (m.type == POINTER && m.code == P_WHEEL)
                pending_wheel_release = event->value.keycode;
            return true;
        }
        if (timeout == 0) {
            event->type = NSFB_EVENT_CONTROL;
            event->value.controlcode = NSFB_CONTROL_TIMEOUT;
            return true;
        }
    }
}

static int nk_claim(nsfb_t* nsfb, nsfb_bbox_t* box)
{
    (void)nsfb;
    (void)box;
    return 0;
}

static int nk_update(nsfb_t* nsfb, nsfb_bbox_t* box)
{
    if (!g.open)
        return -1;
    int x0 = box->x0 < 0 ? 0 : box->x0, y0 = box->y0 < 0 ? 0 : box->y0;
    int x1 = box->x1 > g.width ? g.width : box->x1, y1 = box->y1 > g.height ? g.height : box->y1;
    struct msg m = {0};
    if (g.pending_attach >= 0) { /* a new buffer pair goes out with its first picture */
        m.type = ATTACH;
        m.window = 1;
        m.width = g.width;
        m.height = g.height;
        send_msg(&m, g.pending_attach);
        close(g.pending_attach);
        g.pending_attach = -1;
        x0 = y0 = 0;
        x1 = g.width;
        y1 = g.height;
    }
    if (x1 <= x0 || y1 <= y0)
        return 0;
    memset(&m, 0, sizeof m);
    m.type = DAMAGE;
    m.window = 1;
    m.x = x0;
    m.y = y0;
    m.width = x1 - x0;
    m.height = y1 - y0;
    m.value = (uint32_t)g.back;
    if (send_msg(&m, -1) < 0)
        return -1;
    for (;;) { /* until the server lets go of the other buffer */
        struct msg got;
        if (recv_msg(&got) <= 0)
            return -1;
        if (got.type == RELEASE && got.window == 1) {
            if (got.value == (uint32_t)(1 - g.back))
                break;
            continue;
        }
        keep(&got);
    }
    uint8_t* from = g.base + (size_t)g.back * g.buffer_bytes;
    uint8_t* to = g.base + (size_t)(1 - g.back) * g.buffer_bytes;
    for (int y = y0; y < y1; y++)
        memcpy(to + ((size_t)y * g.width + x0) * 4, from + ((size_t)y * g.width + x0) * 4, (size_t)(x1 - x0) * 4);
    g.back = 1 - g.back;
    point(nsfb);
    return 0;
}

static int nk_cursor(nsfb_t* nsfb, struct nsfb_cursor_s* cursor)
{
    /* The desktop draws the pointer: nothing to plot here. */
    (void)nsfb;
    (void)cursor;
    return true;
}

static const nsfb_surface_rtns_t nekotia_rtns = {
    .defaults = nk_defaults,
    .initialise = nk_initialise,
    .finalise = nk_finalise,
    .input = nk_input,
    .claim = nk_claim,
    .update = nk_update,
    .cursor = nk_cursor,
    .geometry = nk_geometry,
};

/* NSFB_SURFACE_LINUX is otherwise unused in this libnsfb, and the lowest type wins as NetSurf's default. */
NSFB_SURFACE_DEF(nekotia, NSFB_SURFACE_LINUX, &nekotia_rtns)
