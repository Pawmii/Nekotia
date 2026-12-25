// Native read-only PCI DVSEC3 PDI and no-SoC-IRQ facts for pinned 620.73.04.
// No reset, IRQ programming, device-specific identifier log or userspace PDI.
#include <nv.h>
#include <os-interface.h>
#include "bridge.h"
#include "pci.h"
#include "adapter_state.h"
#include "device_facts_os.h"

#if !NVCPU_IS_X86_64
#error "Review actual platform IRQ and PCI provenance for this target"
#endif

// Pinned kernel-open/common/inc/nv-pci.h (its other declarations require
// Linux struct pci_dev and headers). No direct Linux PCI object or MMIO use.
// The pinned maximum iterations assumes at least eight bytes per extended
// capability. Use checked native config transport for every DWORD read.
enum {
    EXT_START = 0x100,
    EXT_END = 0x1000,
    EXT_MIN_BYTES = 8,
    EXT_MAX_ITERATIONS = (EXT_END - EXT_START) / EXT_MIN_BYTES,
    EXT_DVSEC_ID = 0x0023,
    DVSEC_H1 = 4,
    DVSEC_H2 = 8,
    DVSEC_HEADER_BYTES = 12,
    DVSEC_NV_VENDOR = 0x10de,
    DVSEC_PDI_DESIGNATED_ID = 3,
    DVSEC_PDI_BYTES = 0x14,
    DVSEC_PDI_LOW = 0xc,
    DVSEC_PDI_HIGH = 0x10,
    BITMAP_WORDS = EXT_END / 4 / 32
};

typedef NV_STATUS (*ReadDword)(void *, NvU32, NvU32 *);

static int valid_header(NvU32 offset)
{
    return offset >= EXT_START && offset <= EXT_END - EXT_MIN_BYTES && !(offset & 3u);
}

static int bit_test(const NvU32 *bitmap, NvU32 offset)
{
    NvU32 index = offset / 4;
    return !!(bitmap[index / 32] & (1u << (index % 32)));
}

static void bit_set(NvU32 *bitmap, NvU32 offset)
{
    NvU32 index = offset / 4;
    bitmap[index / 32] |= 1u << (index % 32);
}

static int claim_span(NvU32 *occupied, NvU32 offset, NvU32 length)
{
    // Caller established alignment and length <= EXT_END-offset.
    // Mark rounded DWORD extent of known headers / declared DVSEC body.
    for (NvU32 i = 0; i < length; i += 4)
        if (bit_test(occupied, offset + i)) return 0;
    for (NvU32 i = 0; i < length; i += 4)
        bit_set(occupied, offset + i);
    return 1;
}

static NV_STATUS read_required(ReadDword read, void *context, NvU32 offset, NvU32 *value)
{
    if (offset < EXT_START || offset > EXT_END - 4 || (offset & 3u))
        return NV_ERR_INVALID_OFFSET;
    NV_STATUS status = read(context, offset, value);
    // Missing config access after an accepted extended header is a failure,
    // not a claim that the original device lacks a PDI.
    return status == NV_ERR_NOT_SUPPORTED ? NV_ERR_INVALID_READ : status;
}

static NV_STATUS read_pdi_chain(ReadDword read, void *context, NvU64 *out)
{
    if (!read || !out) return NV_ERR_INVALID_ARGUMENT;
    NvU32 visited[BITMAP_WORDS] = {0};
    NvU32 occupied[BITMAP_WORDS] = {0};
    NvU32 offset = EXT_START, target = 0, target_h0 = 0, target_h1 = 0, target_h2 = 0;
    NvU32 count = 0;

    while (offset) {
        if (count++ == EXT_MAX_ITERATIONS) return NV_ERR_CYCLE_DETECTED;
        if (!valid_header(offset)) return NV_ERR_INVALID_OFFSET;
        if (bit_test(visited, offset)) return NV_ERR_CYCLE_DETECTED;
        if (bit_test(occupied, offset)) return NV_ERR_INVALID_OFFSET;
        bit_set(visited, offset);

        NvU32 h0;
        NV_STATUS status = offset == EXT_START && count == 1
                         ? read(context, offset, &h0)
                         : read_required(read, context, offset, &h0);
        if (status != NV_OK) return status;
        // The first zero header means no extended capabilities. A zero
        // header reached by an explicit next pointer is malformed.
        if (!h0 && count == 1) return NV_ERR_NOT_SUPPORTED;
        if (h0 == NV_U32_MAX) return NV_ERR_INVALID_READ;
        NvU32 id = h0 & 0xffffu;
        NvU32 version = (h0 >> 16) & 0xfu;
        NvU32 next = h0 >> 20;
        if (!id || id == 0xffffu || !version) return NV_ERR_INVALID_DATA;
        NvU32 length = EXT_MIN_BYTES;
        if (next && !valid_header(next)) return NV_ERR_INVALID_OFFSET;

        if (id == EXT_DVSEC_ID) {
            if (offset > EXT_END - DVSEC_HEADER_BYTES ||
                bit_test(occupied, offset + DVSEC_H1) ||
                bit_test(occupied, offset + DVSEC_H2) ||
                (next > offset && next - offset < DVSEC_HEADER_BYTES))
                return NV_ERR_INVALID_OFFSET;
            NvU32 h1, h2;
            status = read_required(read, context, offset + DVSEC_H1, &h1);
            if (status != NV_OK) return status;
            status = read_required(read, context, offset + DVSEC_H2, &h2);
            if (status != NV_OK) return status;
            length = h1 >> 20;
            if (length < DVSEC_HEADER_BYTES) return NV_ERR_INVALID_DATA;
            if (length > EXT_END - offset) return NV_ERR_INVALID_OFFSET;
            if ((h1 & 0xffffu) == DVSEC_NV_VENDOR &&
                (h2 & 0xffffu) == DVSEC_PDI_DESIGNATED_ID) {
                if (length < DVSEC_PDI_BYTES || target) return NV_ERR_INVALID_DATA;
                target = offset;
                target_h0 = h0;
                target_h1 = h1;
                target_h2 = h2;
            }
        }

        // Check the complete chain, including entries after our target. No
        // duplicate DVSEC3 selection, cyclic next pointer, or overlapping
        // known capability extent is allowed to publish an identifier.
        if (!claim_span(occupied, offset, length)) return NV_ERR_INVALID_OFFSET;
        offset = next;
    }
    if (!target) return NV_ERR_NOT_SUPPORTED;

    // Verify the target headers are unchanged before consuming the PDI.
    // Its minimum body and complete declared length were already validated.
    NvU32 h0, h1, h2, low, high, low_again, high_again;
    NV_STATUS status = read_required(read, context, target, &h0);
    if (status != NV_OK) return status;
    status = read_required(read, context, target + DVSEC_H1, &h1);
    if (status != NV_OK) return status;
    status = read_required(read, context, target + DVSEC_H2, &h2);
    if (status != NV_OK) return status;
    if (h0 != target_h0 || h1 != target_h1 || h2 != target_h2) return NV_ERR_INVALID_DATA;
    status = read_required(read, context, target + DVSEC_PDI_LOW, &low);
    if (status != NV_OK) return status;
    status = read_required(read, context, target + DVSEC_PDI_HIGH, &high);
    if (status != NV_OK) return status;
    status = read_required(read, context, target + DVSEC_PDI_LOW, &low_again);
    if (status != NV_OK) return status;
    status = read_required(read, context, target + DVSEC_PDI_HIGH, &high_again);
    if (status != NV_OK) return status;
    if (low != low_again || high != high_again) return NV_ERR_INVALID_DATA;

    NvU64 value = ((NvU64)high << 32) | low;
    // Exact upstream invalid PDI values. Do not publish or log these.
    if (!value || value == NV_U64_MAX) return NV_ERR_NOT_SUPPORTED;
    *out = value;
    return NV_OK;
}

static NV_STATUS config_status(enum NekoNvPciResult result)
{
    switch (result) {
        case NEKO_NV_PCI_OK: return NV_OK;
        case NEKO_NV_PCI_INVALID_DEVICE:
        case NEKO_NV_PCI_INVALID_ARGUMENT: return NV_ERR_INVALID_ARGUMENT;
        case NEKO_NV_PCI_UNSUPPORTED: return NV_ERR_NOT_SUPPORTED;
        case NEKO_NV_PCI_GONE: return NV_ERR_GPU_IS_LOST;
        case NEKO_NV_PCI_NOT_READY: return NV_ERR_NOT_READY;
        case NEKO_NV_PCI_IO: return NV_ERR_INVALID_READ;
    }
    return NV_ERR_INVALID_READ;
}

static NV_STATUS native_read(void *handle, NvU32 offset, NvU32 *value)
{
    return config_status(neko_nv_pci_read(handle, offset, 4, value));
}

static NV_STATUS provenance(const NekoNvAdapterRef *ref, void **handle)
{
    enum NekoNvPciResult result = neko_nv_adapter_ref_pci(ref, handle);
    // An unsupported/incomplete live PCI resource snapshot is not proof
    // of missing extended capability. Reserve NOT_SUPPORTED for a checked
    // device with no usable PDI/extended config.
    return result == NEKO_NV_PCI_UNSUPPORTED ? NV_ERR_NOT_READY : config_status(result);
}

NV_STATUS NV_API_CALL nv_pci_read_gpu_pdi_from_dvsec(nv_state_t *nv, NvU64 *pdi)
{
    if (!nv || !pdi) return NV_ERR_INVALID_ARGUMENT;
    NekoNvAdapterRef ref = {0};
    // Only address equality against actual published native records is
    // performed before the held reference. Never dereference foreign nv.
    if (!neko_nv_adapter_hold_native(nv, &ref)) return NV_ERR_INVALID_ARGUMENT;
    void *handle = NULL;
    NvU64 candidate = 0;
    NV_STATUS status = provenance(&ref, &handle);
    if (status == NV_OK) {
        status = read_pdi_chain(native_read, handle, &candidate);
        if (status == NV_OK || status == NV_ERR_NOT_SUPPORTED) {
            void *current = NULL;
            NV_STATUS live = provenance(&ref, &current);
            if (live != NV_OK) status = live;
            else if (current != handle) status = NV_ERR_GPU_IS_LOST;
        }
    }
    // The actual held receipt spans the complete PCI walk/recheck and output.
    // Already admitted operations may finish while terminal closure denies
    // new holds; their storage cannot retire until exact release.
    if (status == NV_OK) *pdi = candidate;
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
    return status;
}

static nv_soc_irq_type_t soc_irq_type(const nv_state_t *nv, NV_STATUS *private_status)
{
    // On current x86 discrete adapters the genuine registered state has
    // current_soc_irq == -1 and no native SoC source. The pinned lookup
    // returns INVALID_TYPE when no entry matches; private data returns
    // GENERIC when no SoC interrupt is in progress. An unproven/foreign
    // state has no representable irq type either, but cannot supply data.
    if (!nv)
        *private_status = NV_ERR_INVALID_ARGUMENT;
    else if (neko_nv_adapter_soc_irq_idle(nv))
        *private_status = NV_ERR_GENERIC;
    else
        *private_status = NV_ERR_NOT_READY;
    return NV_SOC_IRQ_INVALID_TYPE;
}

nv_soc_irq_type_t NV_API_CALL nv_get_current_irq_type(nv_state_t *nv)
{
    NV_STATUS private_status;
    return soc_irq_type(nv, &private_status);
}

NV_STATUS NV_API_CALL nv_get_current_irq_priv_data(nv_state_t *nv, NvU32 *data)
{
    if (!data) return NV_ERR_INVALID_ARGUMENT;
    NV_STATUS status;
    (void)soc_irq_type(nv, &status);
    return status; // no SoC source, output untouched
}

// os_is_bif_reset_supported intentionally remains unresolved. The pinned
// Linux provider's inverse (osIsInitOnProbeEnabled) controls persistence
// semantics; false would falsely assert completed init-on-probe here.
// nv_get_dev_minor/IRQ owner/nv_requires_dma_remap likewise require the
// actual registration/domain/activation lifecycle, never the PCI identity.

struct FixtureDword { NvU32 offset, value; };
struct FixtureConfig {
    struct FixtureDword words[12];
    NvU32 count;
    NvU32 fail_at;
    NV_STATUS fail_status;
    NvU32 unstable_at;
    NvU32 unstable_reads;
    int bad_read;
};

static void fixture_put(struct FixtureConfig *cfg, NvU32 offset, NvU32 value)
{
    for (NvU32 i = 0; i < cfg->count; ++i) {
        if (cfg->words[i].offset == offset) {
            cfg->words[i].value = value;
            return;
        }
    }
    if (cfg->count == sizeof(cfg->words) / sizeof(cfg->words[0])) {
        cfg->bad_read = 1;
        return;
    }
    cfg->words[cfg->count++] = (struct FixtureDword){offset, value};
}

static NV_STATUS fixture_read(void *context, NvU32 offset, NvU32 *value)
{
    struct FixtureConfig *cfg = context;
    if (offset < EXT_START || offset > EXT_END - 4 || (offset & 3u)) {
        cfg->bad_read = 1;
        return NV_ERR_INVALID_OFFSET;
    }
    if (offset == cfg->fail_at) return cfg->fail_status;
    *value = 0;
    for (NvU32 i = 0; i < cfg->count; ++i)
        if (cfg->words[i].offset == offset) *value = cfg->words[i].value;
    if (offset == cfg->unstable_at && cfg->unstable_reads++ != 0) *value ^= 1;
    return NV_OK;
}

static NvU32 fixture_header(NvU32 id, NvU32 next)
{
    return id | (1u << 16) | (next << 20);
}

static void fixture_target(struct FixtureConfig *cfg, NvU32 at, NvU32 next, NvU32 length,
                           NvU32 low, NvU32 high)
{
    fixture_put(cfg, at, fixture_header(EXT_DVSEC_ID, next));
    fixture_put(cfg, at + DVSEC_H1, (length << 20) | DVSEC_NV_VENDOR);
    fixture_put(cfg, at + DVSEC_H2, DVSEC_PDI_DESIGNATED_ID);
    fixture_put(cfg, at + DVSEC_PDI_LOW, low);
    fixture_put(cfg, at + DVSEC_PDI_HIGH, high);
}

static int expect_fixture(struct FixtureConfig *cfg, NV_STATUS expected, NvU64 expected_value)
{
    NvU64 out = 0xa1a2a3a4a5a6a7a8ull; // private untouched-output sentinel
    NV_STATUS status = read_pdi_chain(fixture_read, cfg, &out);
    return !cfg->bad_read && status == expected &&
           out == (expected == NV_OK ? expected_value : 0xa1a2a3a4a5a6a7a8ull);
}

static int parser_fixture(void)
{
    // A synthetic in-memory extended config chain, NOT a PCI function. Its
    // dummy PDI is never registered, logged, or injected into real hardware.
    struct FixtureConfig cfg = {0};
    if (!expect_fixture(&cfg, NV_ERR_NOT_SUPPORTED, 0)) return 0;
    cfg.fail_at = EXT_START;
    cfg.fail_status = NV_ERR_NOT_SUPPORTED;
    if (!expect_fixture(&cfg, NV_ERR_NOT_SUPPORTED, 0)) return 0;
    cfg = (struct FixtureConfig){0};
    fixture_put(&cfg, EXT_START, fixture_header(1, 0x180));
    fixture_target(&cfg, 0x180, 0, DVSEC_PDI_BYTES, 0x1234, 0x5678);
    if (!expect_fixture(&cfg, NV_OK, 0x567800001234ull)) return 0;
    fixture_put(&cfg, 0x180 + DVSEC_PDI_LOW, 0);
    fixture_put(&cfg, 0x180 + DVSEC_PDI_HIGH, 0);
    if (!expect_fixture(&cfg, NV_ERR_NOT_SUPPORTED, 0)) return 0;
    fixture_put(&cfg, 0x180 + DVSEC_PDI_LOW, NV_U32_MAX);
    fixture_put(&cfg, 0x180 + DVSEC_PDI_HIGH, NV_U32_MAX);
    if (!expect_fixture(&cfg, NV_ERR_NOT_SUPPORTED, 0)) return 0;
    fixture_target(&cfg, 0x180, 0, DVSEC_PDI_BYTES, 0x1234, 0x5678);
    cfg.unstable_at = 0x180 + DVSEC_PDI_LOW;
    if (!expect_fixture(&cfg, NV_ERR_INVALID_DATA, 0)) return 0;
    cfg.unstable_at = 0;
    cfg.fail_at = 0x180 + DVSEC_PDI_HIGH;
    cfg.fail_status = NV_ERR_INVALID_READ;
    if (!expect_fixture(&cfg, NV_ERR_INVALID_READ, 0)) return 0;
    cfg.fail_at = 0;
    fixture_put(&cfg, 0x180 + DVSEC_H2, 4);
    if (!expect_fixture(&cfg, NV_ERR_NOT_SUPPORTED, 0)) return 0;
    fixture_put(&cfg, 0x180 + DVSEC_H2, DVSEC_PDI_DESIGNATED_ID);
    fixture_put(&cfg, 0x180 + DVSEC_H1, (DVSEC_PDI_BYTES << 20) | 0x1234);
    if (!expect_fixture(&cfg, NV_ERR_NOT_SUPPORTED, 0)) return 0;
    fixture_put(&cfg, 0x180 + DVSEC_H1, (DVSEC_PDI_BYTES << 20) | DVSEC_NV_VENDOR);
    fixture_put(&cfg, 0x180, fixture_header(EXT_DVSEC_ID, EXT_START));
    if (!expect_fixture(&cfg, NV_ERR_CYCLE_DETECTED, 0)) return 0;
    fixture_put(&cfg, 0x180, fixture_header(EXT_DVSEC_ID, 0x18c));
    if (!expect_fixture(&cfg, NV_ERR_INVALID_OFFSET, 0)) return 0;
    fixture_target(&cfg, 0x180, 0, DVSEC_PDI_BYTES - 4, 0x1234, 0x5678);
    if (!expect_fixture(&cfg, NV_ERR_INVALID_DATA, 0)) return 0;
    fixture_put(&cfg, EXT_START, fixture_header(1, 0x102));
    if (!expect_fixture(&cfg, NV_ERR_INVALID_OFFSET, 0)) return 0;
    fixture_put(&cfg, EXT_START, fixture_header(1, 0x80));
    if (!expect_fixture(&cfg, NV_ERR_INVALID_OFFSET, 0)) return 0;
    fixture_put(&cfg, EXT_START, fixture_header(1, 0xffc));
    if (!expect_fixture(&cfg, NV_ERR_INVALID_OFFSET, 0)) return 0;
    fixture_put(&cfg, EXT_START, fixture_header(1, 0x180));
    fixture_target(&cfg, 0x180, 0x200, DVSEC_PDI_BYTES, 1, 2);
    fixture_target(&cfg, 0x200, 0, DVSEC_PDI_BYTES, 3, 4);
    if (!expect_fixture(&cfg, NV_ERR_INVALID_DATA, 0)) return 0;
    // Last legal PDI ends precisely at the 4096-byte boundary.
    cfg = (struct FixtureConfig){0};
    fixture_put(&cfg, EXT_START, fixture_header(1, EXT_END - DVSEC_PDI_BYTES));
    fixture_target(&cfg, EXT_END - DVSEC_PDI_BYTES, 0, DVSEC_PDI_BYTES, 0x1234, 0x5678);
    if (!expect_fixture(&cfg, NV_OK, 0x567800001234ull)) return 0;
    fixture_put(&cfg, EXT_END - DVSEC_PDI_BYTES + DVSEC_H1,
                ((DVSEC_PDI_BYTES + 4u) << 20) | DVSEC_NV_VENDOR);
    if (!expect_fixture(&cfg, NV_ERR_INVALID_OFFSET, 0)) return 0;
    return 1;
}

int neko_nv_device_facts_check(void)
{
    if (!parser_fixture()) return 0;
    // Exact ABI must reject null/foreign state without dereferencing it
    // or overwriting either identifier/private-data output.
    NvU64 pdi = 0x55;
    NvU32 irq_data = 0x55;
    nv_state_t *foreign = (nv_state_t *)(uintptr_t)1;
    if (nv_pci_read_gpu_pdi_from_dvsec(NULL, &pdi) != NV_ERR_INVALID_ARGUMENT ||
        nv_pci_read_gpu_pdi_from_dvsec(foreign, NULL) != NV_ERR_INVALID_ARGUMENT ||
        nv_pci_read_gpu_pdi_from_dvsec(foreign, &pdi) != NV_ERR_INVALID_ARGUMENT ||
        pdi != 0x55 || nv_get_current_irq_type(NULL) != NV_SOC_IRQ_INVALID_TYPE ||
        nv_get_current_irq_type(foreign) != NV_SOC_IRQ_INVALID_TYPE ||
        nv_get_current_irq_priv_data(NULL, &irq_data) != NV_ERR_INVALID_ARGUMENT ||
        nv_get_current_irq_priv_data(foreign, &irq_data) != NV_ERR_NOT_READY || irq_data != 0x55)
        return 0;

    neko_nv_log("[nvidia] private DVSEC3 parser fixture verified; no physical PDI or IRQ fabricated\n");
    return 1;
}

int neko_nv_device_facts_check_adapter(struct NekoNvAdapterState *adapter)
{
    NekoNvAdapterRef ref = {0};
    NekoNvAdapterView view = {0};
    if (!neko_nv_adapter_hold_state(adapter, &ref)) return -1;
    int result = -1;
    if (!neko_nv_adapter_ref_view(&ref, &view) || !view.native ||
        !neko_nv_adapter_ref_soc_irq_idle(&ref)) goto done;
    nv_state_t *native = view.native;
    NvU32 irq_data = 0x55;
    if (nv_get_current_irq_type(native) != NV_SOC_IRQ_INVALID_TYPE ||
        nv_get_current_irq_priv_data(native, &irq_data) != NV_ERR_GENERIC || irq_data != 0x55)
        goto done;
    NvU64 candidate = 0x55;
    NV_STATUS status = nv_pci_read_gpu_pdi_from_dvsec(native, &candidate);
    int untouched = candidate == 0x55;
    // The native diagnostic exposes only availability, not PDI/serial/UUID.
    *(volatile NvU64 *)&candidate = 0;
    if (status == NV_OK) {
        neko_nv_log("[nvidia] checked native PDI present; no SoC IRQ source or device ownership granted\n");
        result = 1;
    } else if (status == NV_ERR_NOT_SUPPORTED && untouched) {
        neko_nv_log("[nvidia] no usable PDI via checked native config; no SoC IRQ source or device ownership granted\n");
        result = 0;
    }
done:
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
    return result;
}
