// Bounded kernel-style formatting. Floating point and %n are intentionally
// unsupported, as in the Linux in-kernel formatter. Count the output that
// would have been written without iterating through arbitrarily wide padding.
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <limits.h>
#include "log.h"

struct Writer { char *buf; uint32_t size; uint64_t count; };
static void repeat(struct Writer *w, char c, uint64_t n)
{
    uint64_t capacity = w->size ? w->size - 1u : 0;
    if (w->count < capacity)
    {
        uint64_t avail = capacity - w->count;
        uint64_t actual = n < avail ? n : avail;
        for (uint64_t i = 0; i < actual; ++i)
            w->buf[w->count + i] = c;
    }
    w->count += n;
}
static void bytes(struct Writer *w, const char *s, uint64_t n)
{
    uint64_t capacity = w->size ? w->size - 1u : 0;
    if (w->count < capacity)
    {
        uint64_t avail = capacity - w->count;
        uint64_t actual = n < avail ? n : avail;
        for (uint64_t i = 0; i < actual; ++i)
            w->buf[w->count + i] = s[i];
    }
    w->count += n;
}
static int number(const char **fmt)
{
    unsigned n = 0;
    while (**fmt >= '0' && **fmt <= '9')
    {
        unsigned digit = *(*fmt)++ - '0';
        n = n > (INT_MAX - digit) / 10u ? INT_MAX : 10u*n + digit;
    }
    return (int)n;
}

enum Length { NORMAL, HH, H, L, LL, Z, T, J };
static int format(char *buf, uint32_t size, const char *fmt, va_list input, int public_log)
{
    if (!fmt || (!buf && size)) return -1;
    struct Writer w = {buf, size, 0};
    va_list args;
    va_copy(args, input);
    while (*fmt && w.count <= INT_MAX)
    {
        if (*fmt != '%') { repeat(&w, *fmt++, 1); continue; }
        ++fmt;
        if (*fmt == '%') { repeat(&w, *fmt++, 1); continue; }
        int left = 0, plus = 0, space = 0, zero = 0, alt = 0;
        for (;;)
        {
            if (*fmt == '-') left = 1;
            else if (*fmt == '+') plus = 1;
            else if (*fmt == ' ') space = 1;
            else if (*fmt == '0') zero = 1;
            else if (*fmt == '#') alt = 1;
            else break;
            ++fmt;
        }
        uint64_t width;
        if (*fmt == '*')
        {
            ++fmt;
            int n = va_arg(args, int);
            if (n < 0) { left = 1; width = (uint64_t)-(int64_t)n; }
            else width = (unsigned)n;
        }
        else width = (unsigned)number(&fmt);
        int precision = -1;
        if (*fmt == '.')
        {
            ++fmt;
            if (*fmt == '*') { ++fmt; precision = va_arg(args, int); }
            else precision = number(&fmt);
        }
        enum Length length = NORMAL;
        if (*fmt == 'h') { ++fmt; length = H; if (*fmt == 'h') { ++fmt; length = HH; } }
        else if (*fmt == 'l') { ++fmt; length = L; if (*fmt == 'l') { ++fmt; length = LL; } }
        else if (*fmt == 'z') { ++fmt; length = Z; }
        else if (*fmt == 't') { ++fmt; length = T; }
        else if (*fmt == 'j') { ++fmt; length = J; }
        char spec = *fmt;
        if (!spec) goto invalid;
        ++fmt;
        if (spec == 's' || spec == 'c')
        {
            if (length != NORMAL) goto invalid;
            char ch;
            const char *s;
            uint64_t n;
            if (spec == 'c') { ch = (char)va_arg(args, int); s = &ch; n = 1; }
            else
            {
                s = va_arg(args, const char *);
                if (!s) s = "(null)";
                n = 0;
                while ((precision < 0 || n < (unsigned)precision) && s[n]) ++n;
            }
            uint64_t pad = width > n ? width - n : 0;
            if (!left) repeat(&w, ' ', pad);
            bytes(&w, s, n);
            if (left) repeat(&w, ' ', pad);
            continue;
        }
        int sign = 0, is_signed = spec == 'd' || spec == 'i';
        unsigned base = 10;
        if (spec == 'x' || spec == 'X' || spec == 'p') base = 16;
        else if (spec == 'o') base = 8;
        else if (!is_signed && spec != 'u') goto invalid;
        uint64_t v;
        if (spec == 'p')
        {
            if (length != NORMAL) goto invalid;
            v = (uintptr_t)va_arg(args, void *);
        }
        else if (is_signed)
        {
            int64_t s;
            switch (length)
            {
                case HH: s = (signed char)va_arg(args, int); break;
                case H: s = (short)va_arg(args, int); break;
                case L: s = va_arg(args, long); break;
                case LL: s = va_arg(args, long long); break;
                case Z: case T: s = va_arg(args, ptrdiff_t); break;
                case J: s = va_arg(args, intmax_t); break;
                default: s = va_arg(args, int); break;
            }
            if (s < 0) { sign = '-'; v = 0 - (uint64_t)s; }
            else { v = (uint64_t)s; sign = plus ? '+' : space ? ' ' : 0; }
        }
        else
        {
            switch (length)
            {
                case HH: v = (unsigned char)va_arg(args, unsigned int); break;
                case H: v = (unsigned short)va_arg(args, unsigned int); break;
                case L: v = va_arg(args, unsigned long); break;
                case LL: v = va_arg(args, unsigned long long); break;
                case Z: case T: v = va_arg(args, size_t); break;
                case J: v = va_arg(args, uintmax_t); break;
                default: v = va_arg(args, unsigned int); break;
            }
        }
        // Public diagnostics must not expose machine addresses. Linux's
        // special %p suffixes (including %pK, %px and %pV) are not supported
        // here; fail closed instead of interpreting extension arguments.
        if (public_log && spec == 'p' &&
            ((*fmt >= 'a' && *fmt <= 'z') || (*fmt >= 'A' && *fmt <= 'Z')))
            goto invalid;
        // Also redact high-half kernel addresses passed as raw 64-bit
        // integers, a common pattern in upstream assert/RC messages.
        if (public_log && (spec == 'p' || (!is_signed && v >= UINT64_C(0xffff800000000000))))
        {
            const char hidden[] = "<ptr>";
            uint64_t pad = width > sizeof(hidden)-1u ? width - (sizeof(hidden)-1u) : 0;
            if (!left) repeat(&w, ' ', pad);
            bytes(&w, hidden, sizeof(hidden)-1u);
            if (left) repeat(&w, ' ', pad);
            continue;
        }
        const char *digits = spec == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
        char reverse[24];
        unsigned n = 0;
        uint64_t val = v;
        if (v || precision != 0 || spec == 'p')
        {
            do { reverse[n++] = digits[v % base]; v /= base; } while (v);
        }
        uint64_t zeros = precision > (int)n ? (unsigned)precision - n : 0;
        // Alternate octal is a leading zero, including %#.0o for zero.
        if (alt && base == 8 && (!n || (reverse[n-1] != '0' && !zeros))) ++zeros;
        unsigned prefix = spec == 'p' || (alt && base == 16 && val) ? 2u : 0u;
        uint64_t len = (sign != 0) + prefix + zeros + n;
        uint64_t pad = width > len ? width - len : 0;
        if (!left && !(zero && precision < 0)) repeat(&w, ' ', pad);
        if (sign) repeat(&w, (char)sign, 1);
        if (prefix) { repeat(&w, '0', 1); repeat(&w, spec == 'X' ? 'X' : 'x', 1); }
        if (!left && zero && precision < 0) repeat(&w, '0', pad);
        repeat(&w, '0', zeros);
        while (n) repeat(&w, reverse[--n], 1);
        if (left) repeat(&w, ' ', pad);
    }
    va_end(args);
    if (size) buf[w.count < size ? w.count : size-1] = 0;
    return w.count <= INT_MAX ? (int)w.count : -1;
invalid:
    va_end(args);
    if (size) buf[w.count < size ? w.count : size-1] = 0;
    return -1;
}

int neko_nv_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list args)
{
    return format(buf, size, fmt, args, 0);
}
int neko_nv_public_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list args)
{
    return format(buf, size, fmt, args, 1);
}
