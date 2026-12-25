// Run the exact RM object linked into the signed image with synthetic PCI and BAR0 values.
#include "bridge.h"
#include "pci.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

uint32_t neko_nv_pid(void) { return 0; }
void neko_nv_process_name(char *dest, uint32_t size) { if (size) *dest = 0; }
static unsigned log_count;
static char last_log[1024];
void neko_nv_log(const char *message) {
    ++log_count;
    snprintf(last_log, sizeof(last_log), "%s", message);
}
extern int os_snprintf(char *, uint32_t, const char *, ...);
extern int nv_printf(uint32_t, const char *, ...);
extern void os_dbg_set_level(uint32_t);

static void check_format(void) {
    char native[128], host[128], tiny[5] = {0,0,0,0,'!'};
    int n = os_snprintf(native, sizeof(native), "%#08x %-6s %+.5d %llu %zu %.*s %%", 0x2au,
                        "abc", -13, 18446744073709551615ull, (size_t)42, 2, "abcd");
    int h = snprintf(host, sizeof(host), "%#08x %-6s %+.5d %llu %zu %.*s %%", 0x2au,
                     "abc", -13, 18446744073709551615ull, (size_t)42, 2, "abcd");
    assert(n == h && !strcmp(native, host));
    n = os_snprintf(native, sizeof(native), "%lld %#.0o %hhd %hu", LLONG_MIN, 0u, (signed char)-17, (unsigned short)65535u);
    h = snprintf(host, sizeof(host), "%lld %#.0o %hhd %hu", LLONG_MIN, 0u, (signed char)-17, (unsigned short)65535u);
    assert(n == h && !strcmp(native, host));
    assert(os_snprintf(tiny, 4, "%s", "abcdef") == 6 && !strcmp(tiny, "abc") && tiny[4] == '!');
    assert(os_snprintf(NULL, 0, "%08x", 2u) == 8);
    assert(os_snprintf(tiny, 4, "%2147483647u", 0u) == INT_MAX && tiny[3] == 0 && tiny[4] == '!');
    assert(os_snprintf(native, sizeof(native), "%n", &n) < 0);
    unsigned before = log_count;
    assert(nv_printf(0, "suppressed %d", 3) == 0 && log_count == before);
    assert(nv_printf(4, "err %04x", 42u) == 8 && !strcmp(last_log, "err 002a"));
    assert(nv_printf(4, "p=%p raw=%llx", (void*)(uintptr_t)0xffffffff81234567ull, 0xffffffff81234567ull) == 17);
    assert(!strcmp(last_log, "p=<ptr> raw=<ptr>"));
    assert(nv_printf(4, "p=%px", (void*)(uintptr_t)0xffffffff81234567ull) == 0);
    assert(strstr(last_log, "pointer extensions suppressed"));
    assert(os_snprintf(native, sizeof(native), "%p", (void*)(uintptr_t)0xffffffff81234567ull) == 18);
    assert(!strcmp(native, "0xffffffff81234567"));
    os_dbg_set_level(0);
    assert(nv_printf(0, "info %s", "yes") == 8 && !strcmp(last_log, "info yes"));
    os_dbg_set_level(UINT32_MAX);
}

// This standalone formatting/chip-selection test links the exact RM
// bridge object, but has no native kernel VFS, firmware or adapter context.
// No-resource host path only; the signed guest separately exercises the
// genuine snapshot registry, verified bytes, paired and stale lifetimes.
static unsigned firmware_requests;
int neko_nv_integration_test(void) { return 0; }
struct nv_state_t;
// A standalone host formatting probe has neither a native control object
// nor any real adapter tickets. These absent-resource bindings never issue
// a view, successful acquisition, reference release or firmware ownership.
struct nv_state_t *nv_get_ctl_state(void) { return NULL; }
int neko_nv_adapter_hold_native(const void *native, NekoNvAdapterRef *out) {
    (void)native; (void)out;
    return 0;
}
int neko_nv_adapter_ref_view(const NekoNvAdapterRef *ref, NekoNvAdapterView *out) {
    (void)ref; (void)out;
    return 0;
}
enum NekoNvPciResult neko_nv_adapter_ref_pci(const NekoNvAdapterRef *ref, void **handle) {
    (void)ref; (void)handle;
    return NEKO_NV_PCI_INVALID_DEVICE;
}
int neko_nv_adapter_ref_release(NekoNvAdapterRef *ref) { (void)ref; return 0; }
void neko_nv_adapter_lifetime_fault(void) { abort(); }
const void *neko_nv_firmware_snapshot_acquire(NekoNvAdapterRef *lease, const void *owner,
    const void *pci, const char *path, const void **data, uint32_t *size) {
    assert(!lease && !owner && !pci && data && size);
    assert(!strcmp(path, "/lib/firmware/nvidia/620.73.04/gsp_ga10x.bin") ||
           !strcmp(path, "/lib/firmware/nvidia/620.73.04/ucodes_ga10x.bin"));
    ++firmware_requests;
    return NULL; // pinned failure leaves both output fields untouched
}
int neko_nv_firmware_snapshot_matches(const void *handle, const void *owner,
    const void *pci, const char *path, const void *data, uint32_t size) {
    (void)handle; (void)owner; (void)pci; (void)path; (void)data; (void)size;
    assert(0 && "host fixture has no live firmware snapshot");
    return 0;
}
int neko_nv_firmware_snapshot_release(const void *handle, int preflight) {
    (void)handle; (void)preflight;
    assert(0 && "host fixture has no firmware handle to release");
    return 0;
}
int neko_nv_firmware_snapshot_idle(void) { return 1; }

// Exact integer values of the pinned Linux nv-firmware.h selector (not
// VMware's extra bindata enum). Invoke the actual bridge under the ordinary
// host no-resource fixture; no vendor headers or fake device are needed.
enum { HOST_GSP = 0, HOST_GSP_LOG = 1, HOST_UCODES = 2, HOST_GA10X = 4, HOST_AD10X = 5 };
extern const void *nv_get_firmware(struct nv_state_t *, unsigned int, unsigned int,
                                   const void **, uint32_t *);
static void check_firmware_failure(void) {
    uint32_t size = 17;
    const void *data = &size;
    unsigned before = firmware_requests;
    assert(!nv_get_firmware(NULL, HOST_GSP, HOST_GA10X, &data, &size) &&
           data == &size && size == 17 && firmware_requests == before);
    assert(!neko_nv_firmware_preflight_get(HOST_GSP_LOG, HOST_GA10X, &data, &size) &&
           data == &size && size == 17 && firmware_requests == before);
    assert(!neko_nv_firmware_preflight_get(HOST_GSP, HOST_AD10X, &data, &size) &&
           data == &size && size == 17 && firmware_requests == before);
    assert(!neko_nv_firmware_preflight_get(HOST_GSP, HOST_GA10X, &data, &size) &&
           data == &size && size == 17 && firmware_requests == before + 1);
    assert(!neko_nv_firmware_preflight_get(HOST_UCODES, HOST_GA10X, &data, &size) &&
           data == &size && size == 17 && firmware_requests == before + 2);
    assert(!neko_nv_verify_ga10x() && firmware_requests == before + 4);
}

int main(void) {
    check_format();
    check_firmware_failure();
    assert(neko_nv_match(3, 0, 0x10de, 0x2504, 0, 0));
    assert(neko_nv_match(3, 2, 0x10de, 0x2504, 0, 0));
    assert(!neko_nv_match(4, 3, 0x10de, 0x228e, 0, 0));
    assert(!neko_nv_match(3, 0, 0x1234, 0x1111, 0, 0));
    assert(neko_nv_boot_offset() == 0xa00);
    struct NvChip chip = {0};
    assert(neko_nv_chip(0x17600000, &chip) && chip.id == 0x176);
    assert(!strcmp(chip.gsp, "/lib/firmware/nvidia/620.73.04/gsp_ga10x.bin"));
    assert(!strcmp(chip.ucodes, "/lib/firmware/nvidia/620.73.04/ucodes_ga10x.bin"));
    assert(neko_nv_chip(0x16600000, &chip) && chip.id == 0x166);
    assert(!strcmp(chip.gsp, "/lib/firmware/nvidia/620.73.04/gsp_tu10x.bin"));
    assert(!neko_nv_chip(0x13600000, &chip)); // Pascal
    assert(!neko_nv_chip(0x17f00000, &chip)); // unknown implementation
    assert(!neko_nv_chip(0xffffffff, &chip)); // unreachable
    assert(!neko_nv_chip(0, &chip));
    puts("NVIDIA RM: native formatting, filtering, PCI, BOOT42 and firmware selection passed");
}
