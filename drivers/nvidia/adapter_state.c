// Persistent *software* state for the upstream nv_state_t ABI. Populate only
// fields known from real read-only PCI/BOOT42 provenance. No RM private state,
// GpuMgr registration, IRQ routing, BAR mappings, ownership, or DMA grant.
#include <nv.h>
#include <os-interface.h>
#include <mem_mgr/io_vaspace.h>
#include "bridge.h"
#include "port.h"
#include "pci.h"
#include "adapter_state.h"
#include "dma_domain.h"
#include "dma_topology.h"

#define NEKO_NV_ADAPTER_MAX 64u
#define NEKO_NV_GA106_CHIP 0x176u

struct NekoNvAdapterState {
    nv_state_t native;
    struct NekoNvPciSnapshot pci;
    struct NekoNvDmaTopologyReport topology;
    uint64_t reservation_token;
    enum NekoNvPciReservationStatus reservation_status;
    NvU32 boot42;
    NvU32 chip_id;
};

// The actual separate pending CPU metadata owner is prepared and detached
// only through private exact construction/closing tickets. W5's native
// implementation binds the allocated descriptor before assigning dma_dev;
// detach clears metadata but the stored backing is freed here only at
// actual private rollback or terminal all-owner retirement.
extern int neko_nv_adapter_boot_owner_context(void);
extern NV_STATUS neko_nv_dma_prepare_pending(const NekoNvAdapterBuild *, NvU32);
extern int neko_nv_dma_prepared_request(const NekoNvAdapterBuild *, uint32_t *, uint64_t *);
extern int neko_nv_dma_detach_build(const NekoNvAdapterBuild *);
extern int neko_nv_dma_detach_close(const NekoNvAdapterClose *);

static int valid_bar(const struct NekoNvPciSnapshot *p, NvU32 n)
{
    const struct NekoNvPciBarSnapshot *bar = &p->bars[n];
    if (bar->slot >= 6 || !bar->address || bar->address >= (1ull << 52) ||
        bar->size < NV_RM_PAGE_SIZE || bar->size > (1ull << 52) - bar->address ||
        (bar->size & (bar->size - 1)) || (bar->address & (bar->size - 1)) ||
        (bar->flags & ~(NEKO_NV_PCI_BAR_64 | NEKO_NV_PCI_BAR_PREFETCH)))
        return 0;
    NvU32 raw = p->config[4 + bar->slot];
    NvU64 base = raw & NVRM_PCICFG_BAR_ADDR_MASK;
    if ((raw & NVRM_PCICFG_BAR_REQTYPE_MASK) != NVRM_PCICFG_BAR_REQTYPE_MEMORY ||
        !!(raw & 8) != !!(bar->flags & NEKO_NV_PCI_BAR_PREFETCH))
        return 0;
    if (bar->flags & NEKO_NV_PCI_BAR_64)
    {
        if (bar->slot >= 5 ||
            (raw & NVRM_PCICFG_BAR_MEMTYPE_MASK) != NVRM_PCICFG_BAR_MEMTYPE_64BIT)
            return 0;
        base |= (NvU64)p->config[5 + bar->slot] << 32;
    }
    else if ((raw & NVRM_PCICFG_BAR_MEMTYPE_MASK) != 0 || bar->address >= (1ull << 32) ||
             bar->size > (1ull << 32) - bar->address)
        return 0;
    if (base != bar->address) return 0;
    if (!n) return bar->slot == 0; // actual BAR0 BOOT42 probe
    // Ascending resource slot order, skipping the second half of a 64-bit BAR.
    const struct NekoNvPciBarSnapshot *prev = &p->bars[n - 1];
    if (bar->slot <= prev->slot + !!(prev->flags & NEKO_NV_PCI_BAR_64)) return 0;
    for (NvU32 j = 0; j < n; ++j)
    {
        const struct NekoNvPciBarSnapshot *other = &p->bars[j];
        if (bar->address < other->address + other->size && other->address < bar->address + bar->size)
            return 0;
    }
    return 1;
}

// Pure metadata conversion. Linux's nv-pci.c places the actual first valid
// memory aperture in REG and the following two valid memory apertures in FB and
// IMEM. Raw slots, sizes, flags and addresses must match the checked snapshot.
// Do not copy the pre-ownership config snapshot into nv->pci_cfg_space (that is
// a saved configuration used by error recovery after full probe).
static int convert(const struct NekoNvPciSnapshot *p, nv_state_t *nv)
{
    if (!p || !nv || p->index >= NEKO_NV_ADAPTER_MAX ||
        p->domain > 0xFFFFu || p->slot >= 32 || p->function >= 8 ||
        p->vendor != 0x10DE || p->device != 0x2504 ||
        !neko_nv_match(p->class_code, p->subclass, p->vendor, p->device,
                       p->subsystem_vendor, p->subsystem_device) ||
        p->config[0] != ((NvU32)p->device << 16 | p->vendor) ||
        !(p->config[1] & 2) || // the actual read-only probe needed memory decoding
        p->config[2] != ((NvU32)p->class_code << 24 | (NvU32)p->subclass << 16 |
                         (NvU32)p->prog_if << 8 | p->revision) ||
        ((p->config[3] >> 16) & 0x7F) != 0 ||
        p->config[11] != ((NvU32)p->subsystem_device << 16 | p->subsystem_vendor) ||
        (NvU16)p->config[15] != ((NvU16)p->irq_pin << 8 | p->irq_line))
        return 0;
    for (NvU32 n = 0; n < NV_GPU_NUM_BARS; ++n)
        if (!valid_bar(p, n)) return 0;
    __builtin_memset(nv, 0, sizeof(*nv));
    nv->pci_info.domain = p->domain;
    nv->pci_info.bus = p->bus;
    nv->pci_info.slot = p->slot;
    nv->pci_info.function = p->function;
    nv->pci_info.vendor_id = p->vendor;
    nv->pci_info.device_id = p->device;
    nv->subsystem_vendor = p->subsystem_vendor;
    nv->subsystem_id = p->subsystem_device;
    for (NvU32 n = 0; n < NV_GPU_NUM_BARS; ++n)
    {
        nv->bars[n].offset = NVRM_PCICFG_BAR_OFFSET(p->bars[n].slot);
        nv->bars[n].cpu_address = p->bars[n].address;
        nv->bars[n].size = p->bars[n].size;
    }
    nv->regs = &nv->bars[NV_GPU_BAR_INDEX_REGS];
    nv->fb = &nv->bars[NV_GPU_BAR_INDEX_FB];
    nv->cpu_numa_node_id = -1; // no host NUMA association established
    // Zero is a possible RM domain ID, not the no-domain sentinel. Only
    // the full RM GPU-registration/remap lifecycle may assign a domain ID.
    nv->iovaspace_id = NV_IOVA_DOMAIN_NONE;
    // Pinned nv-platform.c uses -1 for no SoC interrupt in progress.
    // The PCI GA106 adapter has no registered SoC interrupt sources.
    nv->current_soc_irq = -1;
    __builtin_memcpy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??", 15);
    // handle, os_state and DMA pending descriptor are bound only to a real
    // live enumerated function by create(). Interrupt_line, gpu_id, flags,
    // priv, queue, all maps and grant mask remain uninitialized; IOVA has
    // the explicit vendor no-domain sentinel.
    return 1;
}

static int metadata_matches(const nv_state_t *nv, const struct NekoNvPciSnapshot *p)
{
    if (nv->pci_info.domain != p->domain || nv->pci_info.bus != p->bus ||
        nv->pci_info.slot != p->slot || nv->pci_info.function != p->function ||
        nv->pci_info.vendor_id != p->vendor || nv->pci_info.device_id != p->device ||
        nv->subsystem_vendor != p->subsystem_vendor || nv->subsystem_id != p->subsystem_device ||
        nv->regs != &nv->bars[NV_GPU_BAR_INDEX_REGS] ||
        nv->fb != &nv->bars[NV_GPU_BAR_INDEX_FB] ||
        nv->flags != 0 || nv->priv || nv->queue || nv->event_spinlock || nv->event_list ||
        nv->gpu_id || nv->interrupt_line || nv->dma_mask || nv->niso_dma_dev ||
        nv->iovaspace_id != NV_IOVA_DOMAIN_NONE || nv->num_soc_irqs || nv->current_soc_irq != -1)
        return 0;
    for (NvU32 n = 0; n < NV_GPU_NUM_BARS; ++n)
    {
        const nv_aperture_t *bar = &nv->bars[n];
        if (bar->offset != NVRM_PCICFG_BAR_OFFSET(p->bars[n].slot) ||
            bar->cpu_address != p->bars[n].address || bar->size != p->bars[n].size ||
            bar->map || bar->map_u) return 0;
    }
    for (NvU32 n = 0; n < NVRM_PCICFG_NUM_DWORDS; ++n)
        if (nv->pci_cfg_space[n] != 0) return 0;
    return 1;
}

static void abort_build(NekoNvAdapterBuild *build, struct NekoNvAdapterState *state)
{
    NekoNvAdapterView view = {0}, reclaim_view = {0};
    NekoNvAdapterReclaim reclaim = {0};
    if (!neko_nv_adapter_construct_view(build, &view) || view.owner != state ||
        view.native != &state->native || state->reservation_token ||
        (view.pending && (!neko_nv_dma_detach_build(build) || state->native.dma_dev)) ||
        state->native.dma_dev)
        neko_nv_adapter_lifetime_fault();
    // The actual never-Live private owner has no ticket or external raw
    // pointer. Return storage only after registry confirms the exact owner.
    if (!neko_nv_adapter_lifetime_abort(build, &reclaim, &reclaim_view) ||
        reclaim_view.owner != view.owner || reclaim_view.native != view.native ||
        reclaim_view.pending != view.pending || reclaim_view.index != view.index)
        neko_nv_adapter_lifetime_fault();
    if (reclaim_view.pending) portMemFree(reclaim_view.pending);
    neko_nv_free(reclaim_view.owner);
    if (!neko_nv_adapter_lifetime_finish_reclaim(&reclaim)) neko_nv_adapter_lifetime_fault();
}

struct NekoNvAdapterState *neko_nv_adapter_create(uint32_t index, uint32_t boot42)
{
    if (!neko_nv_adapter_boot_owner_context() || !neko_nv_can_sleep() || index >= NEKO_NV_ADAPTER_MAX) return NULL;
    struct NvChip chip = {0};
    struct NekoNvPciSnapshot p = {0};
    if (!neko_nv_chip(boot42, &chip) || chip.id != NEKO_NV_GA106_CHIP ||
        neko_nv_pci_snapshot(index, &p) != NEKO_NV_PCI_OK || !p.handle)
        return NULL;
    struct NekoNvAdapterState *state = neko_nv_alloc(sizeof(*state));
    if (!state) return NULL;
    __builtin_memset(state, 0, sizeof(*state));
    NekoNvAdapterBuild build = {0};
    // Track the actual allocated owner before any fallible conversion,
    // topology, pending descriptor or cooperative PCI reservation action.
    if (!neko_nv_adapter_lifetime_begin(index, state, &state->native, &build))
    {
        neko_nv_free(state); // never admitted or exposed
        return NULL;
    }
    if (!convert(&p, &state->native))
    {
        abort_build(&build, state);
        return NULL;
    }
    state->pci = p;
    state->boot42 = boot42;
    state->chip_id = chip.id;
    state->native.handle = p.handle;
    state->native.os_state = state;
    if (!neko_nv_dma_topology_for_adapter(index, p.handle, &state->topology) ||
        neko_nv_dma_prepare_pending(&build, chip.id) != NV_OK || state->native.dma_mask)
    {
        abort_build(&build, state);
        return NULL;
    }
    uint32_t bits;
    uint64_t ceiling;
    NekoNvAdapterView prepared = {0};
    if (!neko_nv_adapter_construct_view(&build, &prepared) || prepared.owner != state ||
        prepared.native != &state->native || !prepared.pending || prepared.pending != state->native.dma_dev)
        neko_nv_adapter_lifetime_fault();
    if (!metadata_matches(&state->native, &p) ||
        !neko_nv_dma_prepared_request(&build, &bits, &ceiling) ||
        bits != 47 || ceiling != ((1ull << 47) - 1))
    {
        abort_build(&build, state);
        return NULL;
    }
    // Try a cooperative software reservation after the actual read-only probe
    // and pending (ungranted) DMA negotiation. Primary/unknown display or
    // active firmware sources block it; retain the truthful read-only adapter.
    state->reservation_status = neko_nv_pci_reserve_preattach(index, p.handle, state, &state->reservation_token);
    switch (state->reservation_status)
    {
        case NEKO_NV_RES_RESERVED:
            neko_nv_log("[nvidia] software PCI preattach reservation held; DMA/IRQ/device ownership not granted\n"); break;
        case NEKO_NV_RES_ACTIVE_DISPLAY:
        case NEKO_NV_RES_UNKNOWN_DISPLAY:
            neko_nv_log("[nvidia] PCI preattach blocked: active or unknown display provenance\n"); break;
        case NEKO_NV_RES_ACTIVE_DMA:
            neko_nv_log("[nvidia] PCI preattach blocked: firmware bus mastering enabled\n"); break;
        case NEKO_NV_RES_ACTIVE_INTERRUPT:
            neko_nv_log("[nvidia] PCI preattach blocked: existing interrupt source not disabled\n"); break;
        case NEKO_NV_RES_BUSY:
            neko_nv_log("[nvidia] PCI preattach blocked: another software reservation\n"); break;
        default:
            neko_nv_log("[nvidia] PCI preattach unavailable: device/ resource validation failed\n"); break;
    }
    if ((state->reservation_status == NEKO_NV_RES_RESERVED) != !!state->reservation_token ||
        !neko_nv_adapter_lifetime_publish(&build))
        neko_nv_adapter_lifetime_fault();
    return state;
}

static struct NekoNvAdapterState *held_state(const NekoNvAdapterRef *ref)
{
    NekoNvAdapterView view = {0};
    if (!neko_nv_adapter_ref_view(ref, &view) || !view.owner || !view.native || !view.pending)
        return NULL;
    // These pointers come only from an exact retained actual Live registry
    // entry. The reference keeps the storage alive, even if terminal close
    // begins during a slow operation. No pointer from the raw caller is read.
    struct NekoNvAdapterState *state = view.owner;
    if (view.native != &state->native || view.index != state->pci.index ||
        view.pending != state->native.dma_dev || state->native.os_state != state)
        return NULL;
    return state;
}

enum NekoNvPciResult neko_nv_adapter_ref_pci(const NekoNvAdapterRef *ref, void **handle)
{
    if (!handle) return NEKO_NV_PCI_INVALID_ARGUMENT;
    struct NekoNvAdapterState *state = held_state(ref);
    if (!state) return NEKO_NV_PCI_INVALID_DEVICE;
    const nv_state_t *native = &state->native;
    const struct NekoNvPciSnapshot *saved = &state->pci;
    // Identity only; neither matching PCI nor a software reference grants
    // a hardware owner or a new private RM/DMA/IRQ state.
    if (!saved->handle || native->handle != saved->handle ||
        native->pci_info.domain != saved->domain || native->pci_info.bus != saved->bus ||
        native->pci_info.slot != saved->slot || native->pci_info.function != saved->function ||
        native->pci_info.vendor_id != saved->vendor || native->pci_info.device_id != saved->device ||
        native->subsystem_vendor != saved->subsystem_vendor ||
        native->subsystem_id != saved->subsystem_device)
        return NEKO_NV_PCI_INVALID_DEVICE;
    struct NekoNvPciSnapshot live = {0};
    enum NekoNvPciResult result = neko_nv_pci_snapshot(saved->index, &live);
    if (result != NEKO_NV_PCI_OK) return result;
    if (live.handle != saved->handle || live.index != saved->index ||
        live.domain != saved->domain || live.bus != saved->bus || live.slot != saved->slot ||
        live.function != saved->function || live.vendor != saved->vendor || live.device != saved->device ||
        live.subsystem_vendor != saved->subsystem_vendor || live.subsystem_device != saved->subsystem_device ||
        live.class_code != saved->class_code || live.subclass != saved->subclass ||
        live.prog_if != saved->prog_if || live.revision != saved->revision)
        return NEKO_NV_PCI_GONE;
    if (!neko_nv_adapter_ref_current(ref)) return NEKO_NV_PCI_NOT_READY;
    *handle = saved->handle;
    return NEKO_NV_PCI_OK;
}

int neko_nv_adapter_ref_soc_irq_idle(const NekoNvAdapterRef *ref)
{
    struct NekoNvAdapterState *state = held_state(ref);
    // Read only the actual native preattach sentinel/count, not a PCI/MSI
    // assertion or a hardware interrupt owner. Recheck terminal admission.
    return state && state->native.handle == state->pci.handle &&
           state->native.num_soc_irqs == 0 && state->native.current_soc_irq == -1 &&
           !NV_IS_SOC_DISPLAY_DEVICE(&state->native) && neko_nv_adapter_ref_current(ref);
}

int neko_nv_adapter_soc_irq_idle(const nv_state_t *native)
{
    NekoNvAdapterRef ref = {0};
    if (!neko_nv_adapter_hold_native(native, &ref)) return 0;
    int ok = neko_nv_adapter_ref_soc_irq_idle(&ref);
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
    return ok;
}

int neko_nv_adapter_seal(uint32_t expected_live)
{
    return neko_nv_adapter_boot_owner_context() && neko_nv_can_sleep() && neko_nv_adapter_lifetime_seal(expected_live);
}

int neko_nv_adapter_unpublished_retire_all(void)
{
    // Only the module's verified unpublished failure path calls this. Close
    // new admission before checking the actual outstanding owner references.
    // No waiting/forcing/draining: a live ticket is a real retained owner.
    if (!neko_nv_adapter_boot_owner_context() || !neko_nv_can_sleep()) return 0;
    if (!neko_nv_adapter_lifetime_close_all() || !neko_nv_firmware_snapshot_idle()) return 0;
    for (;;)
    {
        NekoNvAdapterClose close = {0}; NekoNvAdapterView view = {0};
        int next = neko_nv_adapter_lifetime_next_close(&close, &view);
        if (next < 0) return 0;
        if (!next) break;
        struct NekoNvAdapterState *state = view.owner;
        if (!state || view.native != &state->native || view.index != state->pci.index ||
            !view.pending || view.pending != state->native.dma_dev ||
            !metadata_matches(&state->native, &state->pci) || state->native.os_state != state ||
            state->native.handle != state->pci.handle ||
            (state->reservation_status == NEKO_NV_RES_RESERVED) != !!state->reservation_token)
            return 0;
        if (state->reservation_token &&
            !neko_nv_pci_release_preattach(state->pci.index, state, state->reservation_token))
            return 0; // Detaching remains retained; do not guess a release.
        state->reservation_token = 0;
        state->reservation_status = NEKO_NV_RES_NONE;
        if (!neko_nv_dma_detach_close(&close) || state->native.dma_dev)
            return 0;
        state->native.handle = NULL;
        state->native.os_state = NULL;
        // Store exact original raw addresses in Retired tombstones. Do not
        // recycle any actual backing before the entire registry is retired.
        if (!neko_nv_adapter_lifetime_closed(&close)) return 0;
    }
    for (;;)
    {
        NekoNvAdapterReclaim reclaim = {0}; NekoNvAdapterView view = {0};
        int next = neko_nv_adapter_lifetime_next_reclaim(&reclaim, &view);
        if (next < 0) return 0;
        if (!next) break;
        struct NekoNvAdapterState *state = view.owner;
        if (!state || view.native != &state->native || view.index != state->pci.index ||
            !view.pending || state->native.dma_dev || state->native.handle || state->native.os_state ||
            state->reservation_token || state->reservation_status != NEKO_NV_RES_NONE)
            return 0;
        // All actual records lost admission, all tickets absent, every
        // cooperative reservation and pending descriptor detached. This is
        // the final unpublished teardown, never a published/hotplug reclaim.
        portMemFree(view.pending);
        neko_nv_free(view.owner);
        if (!neko_nv_adapter_lifetime_finish_reclaim(&reclaim)) neko_nv_adapter_lifetime_fault();
    }
    return neko_nv_adapter_boot_clean();
}

int neko_nv_adapter_boot_clean(void)
{
    return neko_nv_adapter_lifetime_cold() && neko_nv_firmware_snapshot_idle();
}

static uint32_t reservation_status_held(const NekoNvAdapterRef *ref)
{
    struct NekoNvAdapterState *state = held_state(ref);
    if (!state) return NEKO_NV_RES_INVALID;
    if (state->reservation_status == NEKO_NV_RES_RESERVED &&
        !neko_nv_pci_reservation_current(state->pci.index, state, state->reservation_token))
        return NEKO_NV_RES_STALE;
    return neko_nv_adapter_ref_current(ref) ? state->reservation_status : NEKO_NV_RES_STALE;
}

uint32_t neko_nv_adapter_reservation_status(const struct NekoNvAdapterState *state)
{
    NekoNvAdapterRef ref = {0};
    if (!neko_nv_adapter_hold_state(state, &ref)) return NEKO_NV_RES_INVALID;
    uint32_t status = reservation_status_held(&ref);
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
    return status;
}

int neko_nv_adapter_ref_state_check(const NekoNvAdapterRef *ref)
{
    struct NekoNvAdapterState *state = held_state(ref);
    if (!state || state->chip_id != NEKO_NV_GA106_CHIP ||
        state->native.handle != state->pci.handle || !state->native.handle)
        return 0;
    struct NekoNvPciSnapshot live = {0};
    if (neko_nv_pci_snapshot(state->pci.index, &live) != NEKO_NV_PCI_OK ||
        live.handle != state->pci.handle || !(live.config[1] & 2) ||
        live.class_code != state->pci.class_code || live.subclass != state->pci.subclass ||
        live.prog_if != state->pci.prog_if || live.revision != state->pci.revision ||
        !metadata_matches(&state->native, &live))
        return 0;
    struct NekoNvDmaTopologyReport current = {0};
    if (!neko_nv_dma_topology_for_adapter(state->pci.index, live.handle, &current) ||
        current.source != state->topology.source || current.firmware_state != state->topology.firmware_state ||
        current.match != state->topology.match || current.scope != state->topology.scope ||
        current.host_address_bits != state->topology.host_address_bits || current.unit_count != state->topology.unit_count ||
        current.segment != state->topology.segment || current.requester != state->topology.requester ||
        current.matching_units != state->topology.matching_units ||
        current.incomplete != state->topology.incomplete ||
        current.reserved_constraints != state->topology.reserved_constraints ||
        current.constraints_unknown != state->topology.constraints_unknown)
        return 0;
    if ((state->reservation_status == NEKO_NV_RES_RESERVED) != !!state->reservation_token ||
        (state->reservation_token && reservation_status_held(ref) != NEKO_NV_RES_RESERVED))
        return 0;
    uint32_t bits;
    uint64_t ceiling;
    return neko_nv_dma_pending_request(&state->native, &bits, &ceiling) &&
           bits == 47 && ceiling == ((1ull << 47) - 1) && neko_nv_adapter_ref_current(ref);
}

int neko_nv_adapter_state_check(const struct NekoNvAdapterState *state)
{
    NekoNvAdapterRef ref = {0};
    if (!neko_nv_adapter_hold_state(state, &ref)) return 0;
    int ok = neko_nv_adapter_ref_state_check(&ref);
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
    return ok;
}

int neko_nv_adapter_conversion_check(void)
{
    // Explicitly synthetic descriptor exercising high BAR address handling and
    // upper-half slot omission. No live PCI handle, DMA attachment or publication.
    struct NekoNvPciSnapshot p = {0};
    nv_state_t nv;
    p.domain = 3;
    p.bus = 0xAB;
    p.slot = 28;
    p.function = 1;
    p.vendor = 0x10DE;
    p.device = 0x2504;
    p.subsystem_vendor = 0x1043;
    p.subsystem_device = 0x1234;
    p.class_code = 3;
    p.irq_line = 11;
    p.irq_pin = 1;
    p.config[0] = (NvU32)p.device << 16 | p.vendor;
    p.config[1] = 2;
    p.config[2] = (NvU32)p.class_code << 24;
    p.config[11] = (NvU32)p.subsystem_device << 16 | p.subsystem_vendor;
    p.config[15] = (NvU32)p.irq_pin << 8 | p.irq_line;
    p.bars[0] = (struct NekoNvPciBarSnapshot){ 0xC0000000ull, 0x1000000ull, 0, 0 };
    p.bars[1] = (struct NekoNvPciBarSnapshot){ 0x10000000000ull, 0x200000000ull, 1,
                                            NEKO_NV_PCI_BAR_64 | NEKO_NV_PCI_BAR_PREFETCH };
    p.bars[2] = (struct NekoNvPciBarSnapshot){ 0x20000000000ull, 0x2000000ull, 3,
                                            NEKO_NV_PCI_BAR_64 | NEKO_NV_PCI_BAR_PREFETCH };
    p.config[4] = 0xC0000000;
    p.config[5] = 0xC;
    p.config[6] = 0x100;
    p.config[7] = 0xC;
    p.config[8] = 0x200;
    if (!convert(&p, &nv) || !metadata_matches(&nv, &p) || nv.handle || nv.os_state || nv.dma_dev ||
        nv.bars[0].offset != 0x10 || nv.bars[1].offset != 0x14 || nv.bars[2].offset != 0x1C ||
        nv.iovaspace_id != NV_IOVA_DOMAIN_NONE || nv.dma_mask ||
        nv.current_soc_irq != -1 || nv.num_soc_irqs)
        return 0;
    // A zero or another numeric IOVA domain is NOT an unbound adapter, and
    // a nonzero operative DMA mask is never allowed in our preattach state.
    nv.iovaspace_id = 0;
    if (metadata_matches(&nv, &p)) return 0;
    nv.iovaspace_id = NV_IOVA_DOMAIN_NONE;
    nv.dma_mask = 1;
    if (metadata_matches(&nv, &p)) return 0;
    nv.dma_mask = 0;
    nv.current_soc_irq = 0;
    if (metadata_matches(&nv, &p)) return 0;
    nv.current_soc_irq = -1;
    nv.num_soc_irqs = 1;
    if (metadata_matches(&nv, &p)) return 0;
    nv.num_soc_irqs = 0;
    if (!metadata_matches(&nv, &p) || neko_nv_adapter_soc_irq_idle(&nv)) return 0;
    p.slot = 32;
    if (convert(&p, &nv)) return 0;
    p.slot = 28;
    p.config[6] ^= 1;
    if (convert(&p, &nv)) return 0;
    p.config[6] ^= 1;
    p.bars[2].slot = 2; // invalid high half of BAR1
    if (convert(&p, &nv)) return 0;
    p.bars[2].slot = 3;
    p.bars[2].size -= 1; // not a power-of-two hardware aperture
    if (convert(&p, &nv)) return 0;
    p.bars[2].size += 1;
    p.bars[2].address = p.bars[1].address;
    p.config[8] = p.config[6];
    if (convert(&p, &nv)) return 0;
    p.bars[2].address = 0x20000000000ull;
    p.config[8] = 0x200;
    return convert(&p, &nv) && metadata_matches(&nv, &p) && !nv.handle && !nv.os_state && !nv.dma_dev;
}
