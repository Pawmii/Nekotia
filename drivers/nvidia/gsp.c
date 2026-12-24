// The pinned NVIDIA GSP translation unit is compiled exactly once. Keep the
// adapter separate: the generated vendor object exposes only the two original
// container helper symbols used below (no changes to parser or verification).
#include "resserv/rs_server.h"
#include "gpu/gsp/kernel_gsp.h"
#include "gpu/gpu.h"
#include <nv.h>
#include "port.h"
#include "bridge.h"
#include "pages.h"
#include "gsp_stage.h"
#include "bindata.h"
#include <os/nv_memory_type.h>

// Match the declarations in the pinned 620.73.04 kernel_gsp.c. Build tooling
// retains and globalizes these two original functions from its vendor object.
// They receive only the private snapshot after the signed digest check.
extern NV_STATUS _kgspFwContainerVerifyVersion(OBJGPU *, KernelGsp *, const void *,
                                                NvU64, const char *);
extern NV_STATUS _kgspFwContainerGetSection(OBJGPU *, KernelGsp *, const void *,
                                             NvU64, const char *, const void **, NvU64 *);

static int section(const void *data, NvU32 size, const char *name,
                   const void **out, NvU64 *length)
{
    const void *start = NULL;
    if (_kgspFwContainerGetSection(NULL, NULL, data, size, name, &start, length) != NV_OK)
        return 0;
    NvU64 offset = (NvUPtr)start - (NvUPtr)data;
    if (offset >= size || !*length || *length > size - offset) return 0;
    if (out) *out = start;
    return 1;
}

uint32_t neko_nv_gsp_image_size(const void *data, uint32_t size)
{
    NvU64 imageSize, signatureSize, buildIdSize;
    if (_kgspFwContainerVerifyVersion(NULL, NULL, data, size, "GA10x GSP") != NV_OK ||
        !section(data, size, GSP_IMAGE_SECTION_NAME, NULL, &imageSize) ||
        !section(data, size, GSP_SIGNATURE_SECTION_NAME_PREFIX "ga10x", NULL, &signatureSize) ||
        !section(data, size, GSP_BUILD_ID_SECTION_NAME, NULL, &buildIdSize))
        return 0;
    return (uint32_t)imageSize;
}

// Native counterpart of the regular-page layout in kgspCreateRadix3_IMPL.
// Each level is a region of 4 KiB pages and each table entry is a full 64-bit
// address. The upstream implementation uses AT_GPU addresses; at this stage
// only owned CPU-physical pages exist. Treat them as host layout input, never
// as a DMA root. A device-domain mapper must supply its own translated list.
enum { radix_entries = LIBOS_MEMORY_REGION_RADIX_PAGE_SIZE / sizeof(RmPhysAddr) };
_Static_assert(LIBOS_MEMORY_REGION_RADIX_PAGE_SIZE == NEKO_NV_PAGE_SIZE, "page granularity");
_Static_assert(sizeof(RmPhysAddr) == 8 && radix_entries == 512, "radix entry format");

typedef struct {
    NvU32 count[4], first[4], total;
} HostRadix;

typedef struct {
    NvU32 count;
    NvBool contiguous;
    NvU64 *physical;
    void *owner, *mapping;
    NvU8 *cpu;
} HostAllocation;

struct NekoNvGspHostStage {
    HostRadix layout;
    HostAllocation image, signature;
    NvU64 imageSize, signatureSize;
};

static int radix_layout(HostRadix *out, NvU64 bytes)
{
    if (!bytes) return 0;
    NvU64 pages[4], first = 0;
    pages[3] = (bytes - 1) / NEKO_NV_PAGE_SIZE + 1;
    for (int i = 3; i > 0; --i)
        pages[i - 1] = (pages[i] - 1) / radix_entries + 1;
    if (pages[0] != 1) return 0; // root is exactly one page
    for (unsigned i = 0; i < 4; ++i) {
        if (pages[i] > ~(NvU32)0 - first) return 0;
        out->first[i] = (NvU32)first;
        out->count[i] = (NvU32)pages[i];
        first += pages[i];
    }
    out->total = (NvU32)first;
    return 1;
}

static NvU64 bytes_for(NvU32 pages)
{
    return (NvU64)pages * NEKO_NV_PAGE_SIZE;
}

static void release_host(HostAllocation *a)
{
    if (a->mapping)
        nv_free_kernel_mapping(NULL, a->owner, a->cpu, a->mapping);
    if (a->owner)
        nv_free_pages(NULL, a->count, a->contiguous, NV_MEMORY_CACHED, a->owner);
    if (a->physical) portMemFree(a->physical);
    portMemSet(a, 0, sizeof(*a));
}

static int alloc_host(HostAllocation *a, NvU32 count, NvBool contiguous)
{
    a->count = count;
    a->contiguous = contiguous;
    if (!count) return 0;
    a->physical = portMemAllocNonPaged((NvU64)count * sizeof(a->physical[0]));
    if (!a->physical) return 0;
    if (nv_alloc_pages(NULL, count, NEKO_NV_PAGE_SIZE, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, a->physical, &a->owner) != NV_OK)
        return 0;
    a->cpu = nv_alloc_kernel_mapping(NULL, a->owner, 0, 0, bytes_for(count), &a->mapping);
    if (!a->cpu) return 0;
    // nv_alloc_pages writes only the base PTE in the contiguous case.
    if (contiguous) {
        if (a->physical[0] > ~(NvU64)0 - bytes_for(count)) return 0;
        for (NvU32 i = 1; i < count; ++i)
            a->physical[i] = a->physical[0] + bytes_for(i);
    }
    for (NvU32 i = 0; i < count; ++i) {
        NvU64 addr = a->physical[i];
        uint64_t actual = 0;
        if ((addr & (NEKO_NV_PAGE_SIZE - 1)) ||
            !neko_nv_mapping_cpu_frame(a->owner, a->cpu, a->mapping, i, &actual) || addr != actual)
            return 0;
    }
    return 1;
}

void neko_nv_gsp_stage_release(NekoNvGspHostStage *s)
{
    if (!s) return;
    release_host(&s->signature);
    release_host(&s->image);
    portMemFree(s);
}

static NvU64 *table_page(const HostAllocation *a, NvU32 i)
{
    return (NvU64 *)(a->cpu + bytes_for(i));
}

// The input list must already be validated for the intended address domain.
// Today the caller supplies CPU-physical addresses from alloc_host, while
// keeping the device detached. The same builder can later consume the list
// produced by an actual GPU DMA mapping. It never chooses/assumes the domain.
static int fill_radix(const HostRadix *r, const HostAllocation *a,
                      const NvU64 *addresses, NvU32 count)
{
    if (!addresses || count != r->total || a->count != count) return 0;
    for (NvU32 i = 0; i < count; ++i)
        if (addresses[i] & (NEKO_NV_PAGE_SIZE - 1)) return 0;
    portMemSet(a->cpu, 0, bytes_for(r->first[3]));
    for (unsigned i = 0; i < 3; ++i) {
        NvU64 *table = table_page(a, r->first[i]);
        for (NvU32 j = 0; j < r->count[i + 1]; ++j)
            table[j] = addresses[r->first[i + 1] + j];
    }
    return 1;
}

static int zero_bytes(const NvU8 *p, NvU64 n)
{
    for (NvU64 i = 0; i < n; ++i)
        if (p[i]) return 0;
    return 1;
}

static int check_radix(const HostRadix *r, const HostAllocation *a,
                       const NvU64 *addresses)
{
    // Walk each data page through three levels, including every leaf boundary.
    // Check each link against a known owned frame before following its mapping.
    const NvU64 *root = table_page(a, 0);
    for (NvU32 i = 0; i < r->count[3]; ++i) {
        NvU32 rootIndex = i / (radix_entries * radix_entries);
        NvU32 midIndex = (i / radix_entries) % radix_entries;
        NvU32 leafIndex = i % radix_entries;
        NvU32 midPage = r->first[1] + rootIndex;
        NvU32 leafPage = r->first[2] + i / radix_entries;
        if (root[rootIndex] != addresses[midPage] ||
            table_page(a, midPage)[midIndex] != addresses[leafPage] ||
            table_page(a, leafPage)[leafIndex] != addresses[r->first[3] + i])
            return 0;
    }
    for (unsigned i = 0; i < 3; ++i) {
        NvU64 used = (NvU64)r->count[i + 1] * sizeof(RmPhysAddr);
        NvU64 capacity = bytes_for(r->count[i]);
        if (used > capacity ||
            !zero_bytes((NvU8 *)table_page(a, r->first[i]) + used, capacity - used))
            return 0;
    }
    return 1;
}

// Both the GSP image and the external bindata are passed to the same
// kgspCreateRadix3(..., NULL, data, size) path upstream. Share the host
// implementation, including page ownership, copy, padding and table checks.
static int stage_radix(HostRadix *layout, HostAllocation *a,
                       const void *data, NvU64 size)
{
    if (!data || !radix_layout(layout, size) ||
        !alloc_host(a, layout->total, NV_FALSE))
        return 0;
    NvU8 *payload = a->cpu + bytes_for(layout->first[3]);
    NvU64 capacity = bytes_for(layout->count[3]);
    if (payload == data || size > capacity || !portMemCopy(payload, capacity, data, size))
        return 0;
    portMemSet(payload + size, 0, capacity - size);
    // Reject incomplete tables before a caller can mistake them for a stage.
    if (fill_radix(layout, a, NULL, a->count) ||
        fill_radix(layout, a, a->physical, a->count - 1) ||
        !fill_radix(layout, a, a->physical, a->count))
        return 0;
    return check_radix(layout, a, a->physical) &&
           !portMemCmp(payload, data, size) &&
           zero_bytes(payload + size, capacity - size);
}

int neko_nv_gsp_stage_sizes(const NekoNvGspHostStage *s, uint32_t *image, uint32_t *signature)
{
    if (!s || !image || !signature) return 0;
    // Constructor section checks bound both sizes by the 32-bit verified file size.
    *image = (uint32_t)s->imageSize;
    *signature = (uint32_t)s->signatureSize;
    return 1;
}

int neko_nv_gsp_stage(NekoNvGspHostStage **out)
{
    if (!out) return -1;
    *out = NULL;
    NvU32 size = 0;
    const void *data = NULL;
    const void *fw = neko_nv_firmware_preflight_get(NV_FIRMWARE_TYPE_GSP,
                                    NV_FIRMWARE_CHIP_FAMILY_GA10X, &data, &size);
    if (!fw) return 0;
    if (!neko_nv_firmware_preflight_matches(fw, NV_FIRMWARE_TYPE_GSP,
                                           NV_FIRMWARE_CHIP_FAMILY_GA10X, data, size)) {
        (void)neko_nv_firmware_preflight_put(fw);
        return -1;
    }
    NekoNvGspHostStage *s = portMemAllocNonPaged(sizeof(*s));
    if (!s) {
        (void)neko_nv_firmware_preflight_put(fw);
        return -1;
    }
    portMemSet(s, 0, sizeof(*s));
    const void *image = NULL, *signature = NULL;
    int ok = 0;

    // The bridge verifies the exact whole-file digest BEFORE any ELF parsing.
    // Repeat section bounds checks now that we need their contents and lengths.
    if (!data || !neko_nv_gsp_image_size(data, size) ||
        !section(data, size, GSP_IMAGE_SECTION_NAME, &image, &s->imageSize) ||
        !section(data, size, GSP_SIGNATURE_SECTION_NAME_PREFIX "ga10x", &signature,
                 &s->signatureSize))
        goto done;
    NvU64 signaturePages = (s->signatureSize - 1) / NEKO_NV_PAGE_SIZE + 1;
    if (signaturePages > ~(NvU32)0 ||
        !stage_radix(&s->layout, &s->image, image, s->imageSize) ||
        !alloc_host(&s->signature, (NvU32)signaturePages, NV_TRUE))
        goto done;

    // Upstream _kgspCreateSignatureMemdesc requires contiguous, 256-byte
    // aligned storage. Our 4 KiB contiguous frames satisfy this. Copying
    // these signature bytes is NOT verification of NVIDIA's GPU signature.
    if (s->signature.physical[0] & 255u) goto done;
    NvU64 signatureCapacity = bytes_for(s->signature.count);
    if (s->signatureSize > signatureCapacity ||
        !portMemCopy(s->signature.cpu, signatureCapacity, signature, s->signatureSize))
        goto done;
    portMemSet(s->signature.cpu + s->signatureSize, 0, signatureCapacity - s->signatureSize);
    ok = !portMemCmp(s->signature.cpu, signature, s->signatureSize) &&
         zero_bytes(s->signature.cpu + s->signatureSize, signatureCapacity - s->signatureSize);
done:
    ok &= neko_nv_firmware_preflight_put(fw);
    if (!ok) {
        neko_nv_gsp_stage_release(s);
        return -1;
    }
    *out = s;
    return 1;
}

static int check_radix_boundaries(void)
{
    HostRadix r;
    // Check edge arithmetic without allocating hundreds of GiB.
    const NvU64 leafBytes = bytes_for(radix_entries);
    const NvU64 maxBytes = leafBytes * radix_entries * radix_entries;
    return !radix_layout(&r, 0) && !radix_layout(&r, ~(NvU64)0) &&
           radix_layout(&r, 1) && r.total == 4 &&
           radix_layout(&r, leafBytes) && r.count[2] == 1 &&
           r.count[3] == radix_entries &&
           radix_layout(&r, leafBytes + 1) && r.count[2] == 2 &&
           r.count[3] == radix_entries + 1 &&
           radix_layout(&r, maxBytes) && r.count[0] == 1 &&
           r.count[1] == radix_entries &&
           !radix_layout(&r, maxBytes + 1);
}

int neko_nv_gsp_stage_check(void)
{
    if (!check_radix_boundaries()) return -1;
    NekoNvGspHostStage *s = NULL;
    int status = neko_nv_gsp_stage(&s);
    uint32_t image = 0, signature = 0;
    if (status == 1 &&
        (!neko_nv_gsp_stage_sizes(s, &image, &signature) ||
         !image || !signature || image != s->imageSize || signature != s->signatureSize))
        status = -1;
    neko_nv_gsp_stage_release(s);
    return status;
}

// RmFetchGspRmImages obtains the separate ucodes file using the same family
// selector. _kgspPrepareGspRmBinaryImage puts the ENTIRE pUcodesBin into a
// radix3 region and records ucodesBinSize, without host-side interpretation.
struct NekoNvBindataHostStage {
    HostRadix layout;
    HostAllocation data;
    NvU32 size;
};

void neko_nv_bindata_stage_release(NekoNvBindataHostStage *s)
{
    if (!s) return;
    release_host(&s->data);
    portMemFree(s);
}

uint32_t neko_nv_bindata_stage_size(const NekoNvBindataHostStage *s)
{
    return s ? s->size : 0;
}

const void *neko_nv_bindata_stage_data(const NekoNvBindataHostStage *s)
{
    return s ? s->data.cpu + bytes_for(s->layout.first[3]) : NULL;
}

int neko_nv_bindata_stage(NekoNvBindataHostStage **out)
{
    if (!out) return -1;
    *out = NULL;
    const void *data = NULL;
    NvU32 size = 0;
    const void *fw = neko_nv_firmware_preflight_get(NV_FIRMWARE_TYPE_UCODES,
                                    NV_FIRMWARE_CHIP_FAMILY_GA10X, &data, &size);
    if (!fw) return 0;
    if (!neko_nv_firmware_preflight_matches(fw, NV_FIRMWARE_TYPE_UCODES,
                                           NV_FIRMWARE_CHIP_FAMILY_GA10X, data, size)) {
        (void)neko_nv_firmware_preflight_put(fw);
        return -1;
    }
    NekoNvBindataHostStage *s = portMemAllocNonPaged(sizeof(*s));
    if (!s) {
        (void)neko_nv_firmware_preflight_put(fw);
        return -1;
    }
    portMemSet(s, 0, sizeof(*s));
    s->size = size;
    // The existing bridge already verified the signed module's pinned size
    // and digest before returning this snapshot. Do not inspect individual
    // firmware entries, interpret their authentication material or execute them.
    int ok = stage_radix(&s->layout, &s->data, data, size);
    // The byte-for-byte comparison in stage_radix was done while both
    // resources were live. Also check their boundary bytes after releasing
    // the independent loader snapshot, while the stage still owns its RAM.
    NvU8 first = 0, last = 0;
    if (ok) {
        first = ((const NvU8 *)data)[0];
        last = ((const NvU8 *)data)[size - 1];
    }
    ok &= neko_nv_firmware_preflight_put(fw);
    if (ok) {
        const NvU8 *payload = neko_nv_bindata_stage_data(s);
        ok = payload && payload[0] == first && payload[size - 1] == last;
    }
    if (!ok) {
        neko_nv_bindata_stage_release(s);
        return -1;
    }
    *out = s;
    return 1;
}

int neko_nv_bindata_stage_check(void)
{
    if (!check_radix_boundaries() || neko_nv_bindata_stage_size(NULL) ||
        neko_nv_bindata_stage_data(NULL))
        return -1;
    NekoNvBindataHostStage *s = NULL;
    int status = neko_nv_bindata_stage(&s);
    if (status == 1 && !s) return -1;
    if (status == 1) {
        // Original loader snapshot has been freed. The separate host page
        // references still hold the full staged resource and its table pages.
        NvU32 size = neko_nv_bindata_stage_size(s);
        const NvU8 *payload = neko_nv_bindata_stage_data(s);
        NvU64 capacity = bytes_for(s->layout.count[3]);
        NvU32 ownedPages = 0;
        if (!size || !payload || size > capacity || capacity - size >= NEKO_NV_PAGE_SIZE ||
            !s->data.mapping ||
            nv_get_num_phys_pages(s->data.owner, &ownedPages) != NV_OK ||
            ownedPages != s->layout.total ||
            !check_radix(&s->layout, &s->data, s->data.physical) ||
            !zero_bytes(payload + size, capacity - size))
            status = -1;
    }
    neko_nv_bindata_stage_release(s);
    return status;
}
