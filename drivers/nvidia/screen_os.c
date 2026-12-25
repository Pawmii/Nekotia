// NVIDIA expects only the firmware console attributable to this same GPU.
// Preserve the zero-on-unavailable ABI; do not infer display ownership from
// a BAR, GPU presence, a PCI ID, or a nonzero CPU-side framebuffer.
#include <nv.h>
#include "adapter_state.h"
#include "screen_os.h"
#include "port.h"
#include "bridge.h"

#define PHYSICAL_END ((NvU64)1 << 52)
#define IMEM_CONSOLE_OFFSET 0x1000000ull

// This is the original firmware-console geometry, not the page-rounded
// userspace fb mapping. The current registry provider supports XRGB8888.
static int geometry(const struct NekoNvScreenSnapshot *s)
{
    return s && (s->state == NEKO_NV_SCREEN_BOOTFB || s->state == NEKO_NV_SCREEN_REPLACED) &&
           s->width && s->height && s->depth == 32 &&
           s->pitch >= (NvU64)s->width * 4 &&
           s->bytes == (NvU64)s->pitch * s->height &&
           s->physical && s->physical < PHYSICAL_END &&
           s->bytes && s->bytes <= PHYSICAL_END - s->physical;
}

static int in_aperture(NvU64 physical, NvU64 bytes, const nv_aperture_t *bar, NvU64 offset)
{
    if (!physical || !bytes || !bar || !bar->cpu_address || !bar->size ||
        bar->cpu_address >= PHYSICAL_END || bar->size > PHYSICAL_END - bar->cpu_address ||
        offset >= bar->size)
        return 0;
    // Upstream NV_IS_CONSOLE_MAPPED is exact: EFI GOP at FB BAR base,
    // VBIOS at IMEM BAR +16 MiB. Require full pixel span inside that aperture.
    return physical == bar->cpu_address + offset && bytes <= bar->size - offset;
}

static int belongs(const nv_state_t *nv, const struct NekoNvScreenSnapshot *s)
{
    return geometry(s) && s->state == NEKO_NV_SCREEN_BOOTFB &&
           (in_aperture(s->physical, s->bytes, &nv->bars[NV_GPU_BAR_INDEX_FB], 0) ||
            in_aperture(s->physical, s->bytes, &nv->bars[NV_GPU_BAR_INDEX_IMEM], IMEM_CONSOLE_OFFSET));
}

static int same_screen(const struct NekoNvScreenSnapshot *a, const struct NekoNvScreenSnapshot *b)
{
    return a->state == b->state && a->width == b->width && a->height == b->height &&
           a->pitch == b->pitch && a->depth == b->depth &&
           a->physical == b->physical && a->bytes == b->bytes;
}

static int attributable(const NekoNvAdapterRef *ref, const struct NekoNvScreenSnapshot *s)
{
    NekoNvAdapterView view = {0};
    // Only an already held real adapter view supplies a native pointer.
    // Fresh PCI/BAR provenance precedes every screen attribution, while
    // the held ticket spans the complete checks and copy.
    if (!neko_nv_adapter_ref_view(ref, &view) || !view.native ||
        !neko_nv_adapter_ref_state_check(ref)) return 0;
    const nv_state_t *nv = view.native;
    if (!belongs(nv, s) ||
        !neko_nv_screen_unique(nv->pci_info.domain, nv->pci_info.bus, nv->pci_info.slot,
                               nv->pci_info.function, s->physical, s->bytes)) return 0;
    // Reject an observed display replacement or geometry change while
    // checking the PCI inventory. This is still only point-in-time
    // framebuffer metadata, not a live scanout or display-owner lease.
    struct NekoNvScreenSnapshot current;
    neko_nv_screen_snapshot(&current);
    return same_screen(s, &current) && neko_nv_adapter_ref_current(ref);
}

void NV_API_CALL nv_get_screen_info(nv_state_t *nv, NvU64 *physical, NvU32 *width, NvU32 *height,
                                   NvU32 *depth, NvU32 *pitch, NvU64 *size)
{
    // All supplied outputs are reset together on invalid, absent, mismatched
    // or replaced firmware display. No partial geometry after rejection.
    if (physical) *physical = 0;
    if (width) *width = 0;
    if (height) *height = 0;
    if (depth) *depth = 0;
    if (pitch) *pitch = 0;
    if (size) *size = 0;
    if (!physical || !width || !height || !depth || !pitch || !size) return;
    NekoNvAdapterRef ref = {0};
    // Do not even inspect a raw nv->os_state or BAR before real membership.
    if (!neko_nv_adapter_hold_native(nv, &ref)) return;
    struct NekoNvScreenSnapshot s;
    neko_nv_screen_snapshot(&s);
    if (attributable(&ref, &s)) {
        *physical = s.physical;
        *width = s.width;
        *height = s.height;
        *depth = s.depth;
        *pitch = s.pitch;
        *size = s.bytes;
    }
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
}

static int outputs_equal(nv_state_t *nv, const struct NekoNvScreenSnapshot *expected)
{
    NvU64 physical = ~(NvU64)0, bytes = ~(NvU64)0;
    NvU32 width = ~0u, height = ~0u, depth = ~0u, pitch = ~0u;
    nv_get_screen_info(nv, &physical, &width, &height, &depth, &pitch, &bytes);
    if (!expected) return !physical && !bytes && !width && !height && !depth && !pitch;
    return physical == expected->physical && bytes == expected->bytes &&
           width == expected->width && height == expected->height &&
           depth == expected->depth && pitch == expected->pitch;
}

static int check_ranges(void)
{
    // Synthetic numeric boundaries only. Never register these as an adapter,
    // touch hardware or report a synthetic framebuffer to RM.
    nv_aperture_t bar = { .cpu_address = 0x100000000ull, .size = 0x2000000ull };
    if (!in_aperture(bar.cpu_address, bar.size, &bar, 0) ||
        !in_aperture(bar.cpu_address + IMEM_CONSOLE_OFFSET, 0x1000000, &bar, IMEM_CONSOLE_OFFSET) ||
        in_aperture(bar.cpu_address + 1, 4096, &bar, 0) ||
        in_aperture(bar.cpu_address, bar.size + 1, &bar, 0) ||
        in_aperture(bar.cpu_address + IMEM_CONSOLE_OFFSET, 0x1000001, &bar, IMEM_CONSOLE_OFFSET) ||
        in_aperture(bar.cpu_address + bar.size, 1, &bar, bar.size) ||
        in_aperture(bar.cpu_address, 0, &bar, 0))
        return 0;
    bar.cpu_address = PHYSICAL_END - 4096;
    bar.size = 8192;
    if (in_aperture(bar.cpu_address, 4096, &bar, 0)) return 0;
    bar.size = 4096;
    if (!in_aperture(bar.cpu_address, 4096, &bar, 0)) return 0;
    struct NekoNvScreenSnapshot s = {
        .state = NEKO_NV_SCREEN_BOOTFB, .width = 100, .height = 200, .pitch = 512,
        .depth = 32, .physical = 0x100000, .bytes = 102400
    };
    if (!geometry(&s)) return 0;
    s.pitch = 399;
    if (geometry(&s)) return 0;
    s.pitch = 512; s.bytes++;
    if (geometry(&s)) return 0;
    s.bytes--; s.physical = PHYSICAL_END - 1;
    return !geometry(&s);
}

int neko_nv_screen_check(void)
{
    struct NekoNvScreenSnapshot s;
    neko_nv_screen_snapshot(&s);
    if (!check_ranges() || !outputs_equal(NULL, NULL)) return 0;
    // Exercise the void ABI's defensive partial-output initialization.
    NvU64 physical = 1, size = 1;
    NvU32 width = 1, height = 1, depth = 1;
    nv_get_screen_info(NULL, &physical, &width, &height, &depth, NULL, &size);
    if (physical || size || width || height || depth) return 0;
    if (s.state != NEKO_NV_SCREEN_NONE && !geometry(&s)) return 0;
    if (s.state == NEKO_NV_SCREEN_BOOTFB)
        neko_nv_log("[nvidia] checked current firmware framebuffer geometry and physical span\n");
    else if (s.state == NEKO_NV_SCREEN_REPLACED)
        neko_nv_log("[nvidia] checked original firmware framebuffer; primary display was replaced\n");
    else
        neko_nv_log("[nvidia] no firmware framebuffer was provided\n");
    // Explicitly unbound descriptor with coincident physical metadata must
    // still be rejected. This object never enters the actual adapter table.
    nv_state_t *wrong = neko_nv_alloc(sizeof(*wrong));
    if (!wrong) return 0;
    __builtin_memset(wrong, 0, sizeof(*wrong));
    wrong->pci_info.vendor_id = 0x10de;
    wrong->pci_info.device_id = 0x2504;
    wrong->bars[NV_GPU_BAR_INDEX_FB].cpu_address = s.physical;
    wrong->bars[NV_GPU_BAR_INDEX_FB].size = s.bytes;
    int ok = outputs_equal(wrong, NULL);
    // A nonmember pointer also must not acquire adapter identity by having
    // coincident values in its handle/BAR fields.
    wrong->os_state = wrong;
    wrong->handle = wrong;
    ok = ok && outputs_equal(wrong, NULL);
    neko_nv_free(wrong);
    return ok;
}

int neko_nv_screen_check_adapter(struct NekoNvAdapterState *adapter)
{
    NekoNvAdapterRef ref = {0};
    NekoNvAdapterView view = {0};
    if (!neko_nv_adapter_hold_state(adapter, &ref)) return 0;
    int ok = 0;
    if (neko_nv_adapter_ref_view(&ref, &view) && view.native &&
        neko_nv_adapter_ref_state_check(&ref)) {
        struct NekoNvScreenSnapshot s;
        neko_nv_screen_snapshot(&s);
        ok = outputs_equal(view.native, attributable(&ref, &s) ? &s : NULL) &&
             neko_nv_adapter_ref_current(&ref);
    }
    if (!neko_nv_adapter_ref_release(&ref)) neko_nv_adapter_lifetime_fault();
    return ok;
}
