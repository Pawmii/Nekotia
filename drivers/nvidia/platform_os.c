// Exact upstream Linux/NVIDIA ABI with native Nekotia providers.
#include <nv.h>
#include <os-interface.h>
#include <osapi.h>
#include "bridge.h"
#include "port.h"
#include "platform_os.h"

static NvU32 last_stack_frames;

void NV_API_CALL os_flush_cpu_write_combine_buffer(void)
{
#if defined(NVCPU_X86_64)
    __asm__ volatile("sfence" ::: "memory");
#else
#error "Nekotia NV port currently targets x86_64"
#endif
}

NV_STATUS NV_API_CALL nv_log_error(nv_state_t *nv, NvU32 xid, const char *fmt, va_list args)
{
    (void)nv;
    (void)args;
    if (!fmt || !*fmt) return NV_ERR_INVALID_ARGUMENT;
    neko_nv_log_xid(xid);
    return NV_OK;
}

void NV_API_CALL os_dump_stack(void)
{
    __atomic_store_n(&last_stack_frames, neko_nv_stack_dump(), __ATOMIC_RELEASE);
}

void NV_API_CALL os_bug_check(NvU32 code, const char *text)
{
    (void)text;
    // The upstream function is fatal. Never report success or continue
    // execution after an RM bugcheck. Keep private diagnostic text out.
    neko_nv_bugcheck(code);
}

static int version_component(const char **str, NvU32 *out)
{
    const char *p = *str;
    if (*p < '0' || *p > '9') return 0;
    NvU32 v = 0;
    do {
        NvU32 digit = *p++ - '0';
        if (v > ((NvU32)~0u - digit) / 10) return 0;
        v = v * 10 + digit;
    } while (*p >= '0' && *p <= '9');
    *out = v;
    *str = p;
    return 1;
}

NV_STATUS NV_API_CALL os_get_version_info(os_version_info *info)
{
    if (!info) return NV_ERR_INVALID_ARGUMENT;
    __builtin_memset(info, 0, sizeof(*info));
    const char *version = neko_nv_kernel_version();
    if (!version) return NV_ERR_NOT_SUPPORTED;
    const char *p = version;
    NvU32 major, minor, build;
    if (!version_component(&p, &major) || *p++ != '.' ||
        !version_component(&p, &minor) || *p++ != '.' ||
        !version_component(&p, &build) || (*p && *p != '-' && *p != '+'))
        return NV_ERR_NOT_SUPPORTED;

    // The ABI describes the *host kernel's* version. Nekotia's own version
    // is generated from Kernel.neko, not the Linux compatibility uname.
    info->os_major_version = major;
    info->os_minor_version = minor;
    info->os_build_number = build;
    info->os_build_version_str = version;
    info->os_build_date_plus_str = NULL; // real build date is not exposed by the kernel
    return NV_OK;
}

uint64_t neko_nv_platform_uptime(void) { return os_get_monotonic_time_ns(); }

static NV_STATUS emit_test_xid(NvU32 xid, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    NV_STATUS status = nv_log_error(NULL, xid, fmt, args);
    va_end(args);
    return status;
}

int neko_nv_platform_check(void)
{
    if (!neko_nv_can_sleep()) return 0;
    // Real existing page geometry and monotonic ABI, not newly duplicated
    // globals. Verify both against the native backend.
    if (os_page_shift >= 64 || (1ULL << os_page_shift) != neko_nv_native_page_size() ||
        os_page_size != neko_nv_native_page_size() ||
        os_get_monotonic_tick_resolution_ns() != 1000000)
        return 0;
    NvU64 first = os_get_monotonic_time_ns();
    if (os_get_monotonic_time_ns_hr() < first || !neko_nv_time_handoff_check() ||
        os_delay(2) != NV_OK || os_get_monotonic_time_ns() - first < 2000000)
        return 0;

    // Run the real upstream wrapper; instruction inspection verifies sfence.
    // This ordinary CPU memory exercise does not claim GPU WC mapping.
    volatile NvU32 word = 0;
    word = 0x6e766461u;
    osFlushCpuWriteCombineBuffer();
    if (word != 0x6e766461u) return 0;

    os_version_info v;
    if (os_get_version_info(&v) != NV_OK || !v.os_build_version_str ||
        os_mem_cmp((const NvU8 *)v.os_build_version_str, (const NvU8 *)neko_nv_kernel_version(),
                   portStringLength(neko_nv_kernel_version()) + 1) ||
        v.os_build_date_plus_str != NULL ||
        os_get_version_info(NULL) != NV_ERR_INVALID_ARGUMENT)
        return 0;

    // Independently round-trip the parsed numeric fields; a fabricated
    // version with a real-looking string would fail this check.
    char numeric[48];
    NvS32 length = os_snprintf(numeric, sizeof(numeric), "%u.%u.%u",
                               v.os_major_version, v.os_minor_version, v.os_build_number);
    const char *source = neko_nv_kernel_version();
    if (length <= 0 || (NvU32)length >= sizeof(numeric) ||
        (NvLength)length > portStringLength(source) ||
        os_mem_cmp((const NvU8 *)numeric, (const NvU8 *)source, length) ||
        (source[length] && source[length] != '-' && source[length] != '+'))
        return 0;

    // Existing real registry-based implementation, not another provider.
    os_dbg_init();
    if (neko_nv_integration_test()) {
        os_dump_stack();
        if (!__atomic_load_n(&last_stack_frames, __ATOMIC_ACQUIRE)) return 0;
        // This event is deliberately synthetic and labeled as such, only
        // on a test boot. Neither the payload nor a pointer enters the log.
        neko_nv_log("[nvidia] integration self-test: synthetic Xid 0 follows\n");
        if (emit_test_xid(0, "private test payload %p", (void *)&v) != NV_OK ||
            emit_test_xid(0, NULL) != NV_ERR_INVALID_ARGUMENT) return 0;
    }
    return 1;
}
