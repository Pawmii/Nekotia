#include <nv.h>
#include <os-interface.h>
#include <nv-dev-printf.h>
#include "log.h"
#include "bridge.h"

static NvU32 debug_level = ~0u;
enum { LOG_CAPACITY = 1024 };

NvS32 NV_API_CALL os_vsnprintf(char *buf, NvU32 size, const char *fmt, va_list args)
{
    return neko_nv_vsnprintf(buf, size, fmt, args);
}
NvS32 NV_API_CALL os_snprintf(char *buf, NvU32 size, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = os_vsnprintf(buf, size, fmt, args);
    va_end(args);
    return n;
}

static int emit(NvU32 level, const nv_state_t *nv, const char *fmt, va_list args, int filtered)
{
    if (filtered && level < ((__atomic_load_n(&debug_level, __ATOMIC_RELAXED) >> 4) & 3u))
        return 0;
    char line[LOG_CAPACITY];
    unsigned used = 0;
    if (nv)
    {
        int n = os_snprintf(line, sizeof(line), "nvidia " NV_PCI_DEV_FMT ": ", NV_PCI_DEV_FMT_ARGS(nv));
        if (n < 0 || n >= (int)sizeof(line)) return 0;
        used = (unsigned)n;
    }
    int n = neko_nv_public_vsnprintf(line + used, sizeof(line) - used, fmt, args);
    if (n < 0)
    {
        neko_nv_log("[nvidia] unsupported diagnostic format (pointer extensions suppressed)\n");
        return 0;
    }
    neko_nv_log(line);
    return n >= (int)(sizeof(line) - used) ? (int)sizeof(line) - 1 : (int)used + n;
}
int NV_API_CALL nv_vprintf(NvU32 level, const char *fmt, va_list args)
{
    return emit(level, NULL, fmt, args, 1);
}
int NV_API_CALL nv_printf(NvU32 level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = nv_vprintf(level, fmt, args);
    va_end(args);
    return n;
}
int NV_API_CALL nv_dev_vprintf(nv_state_t *nv, NV_LOG_LEVEL level, const char *fmt, va_list args)
{
    if (!nv) return 0;
    return emit((NvU32)level, nv, fmt, args, 1);
}
int NV_API_CALL nv_dev_printf(nv_state_t *nv, NV_LOG_LEVEL level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = nv_dev_vprintf(nv, level, fmt, args);
    va_end(args);
    return n;
}
void NV_API_CALL os_log_error(const char *fmt, va_list args)
{
    (void)emit(NV_DBG_ERRORS, NULL, fmt, args, 0);
}
void NV_API_CALL os_dbg_set_level(NvU32 level)
{
    NvU32 old = __atomic_load_n(&debug_level, __ATOMIC_RELAXED);
    nv_printf(NV_DBG_SETUP, "NVRM: Changing debuglevel from 0x%x to 0x%x\n", old, level);
    __atomic_store_n(&debug_level, level, __ATOMIC_RELAXED);
}
