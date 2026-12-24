// Exact pinned 620.73.04 OS pin/unpin ABI. This CPU-only provider is not a
// native RM registration/client grant. The opaque token must never be used
// as a Linux struct page ** or physical address; foreign import, IO fallback,
// actual RM descriptor registration and all DMA remain unresolved.
#include <nv.h>
#include <os-interface.h>
#include "user_pages_os.h"

_Static_assert(NV_LOCK_USER_PAGES_FLAGS_WRITE_NO == 0 && NV_LOCK_USER_PAGES_FLAGS_WRITE_YES == 1,
               "review pinned user page lock flags");
static NV_STATUS status_of(enum NekoNvUserPinResult result)
{
    switch (result) {
        case NEKO_NV_USER_PIN_OK: return NV_OK;
        case NEKO_NV_USER_PIN_INVALID: return NV_ERR_INVALID_ARGUMENT;
        case NEKO_NV_USER_PIN_DENIED: return NV_ERR_NOT_SUPPORTED;
        case NEKO_NV_USER_PIN_NOT_MAPPED: return NV_ERR_INVALID_ADDRESS;
        case NEKO_NV_USER_PIN_LIMIT: return NV_ERR_INSUFFICIENT_RESOURCES;
        case NEKO_NV_USER_PIN_NO_MEMORY: return NV_ERR_NO_MEMORY;
        case NEKO_NV_USER_PIN_STALE: return NV_ERR_INVALID_OBJECT_HANDLE;
        case NEKO_NV_USER_PIN_CONTEXT: return NV_ERR_NOT_SUPPORTED;
        case NEKO_NV_USER_PIN_BUSY: return NV_ERR_STATE_IN_USE;
    }
    return NV_ERR_INVALID_STATE;
}
NV_STATUS NV_API_CALL os_lock_user_pages(void *address, NvU64 page_count, void **page_array, NvU32 flags)
{
    return status_of(neko_nv_user_pages_lock((NvU64)(NvUPtr)address, page_count, flags, page_array));
}
NV_STATUS NV_API_CALL os_unlock_user_pages(NvU64 page_count, void *page_array, NvU32 flags)
{
    // Native private WB RAM has no file dirty/writeback or device writes to
    // reconcile here. Access mode still must exactly match the actual pin.
    return status_of(neko_nv_user_pages_unlock(page_count, page_array, flags));
}

// Actual pinned ABI fixture only, called from the signed synchronous native
// test gate. It never reads/writes page contents or leaks token/lease values.
static int reject_lock(void *address, NvU64 pages, NvU32 flags, NV_STATUS expected)
{
    NvU64 sentinel = 0;
    void *token = &sentinel;
    NV_STATUS result = os_lock_user_pages(address, pages, &token, flags);
    if (result == NV_OK) {
        os_unlock_user_pages(pages, token, flags); // try exact owner cleanup; never force free
        return 0;
    }
    return result == expected && token == &sentinel;
}
static int reject_address(void *address, NvU32 flags)
{
    NvU64 sentinel = 0;
    void *token = &sentinel;
    NV_STATUS result = os_lock_user_pages(address, 1, &token, flags);
    if (result == NV_OK) {
        os_unlock_user_pages(1, token, flags);
        return 0;
    }
    return (result == NV_ERR_INVALID_ADDRESS || result == NV_ERR_NOT_SUPPORTED) && token == &sentinel;
}
int neko_nv_user_pages_fixture(uint64_t address, uint32_t mode)
{
    void *va = (void*)(NvUPtr)address;
    NvU64 sentinel = 0;
    void *original = &sentinel;
    void *token = original, *again = original;
    const NvU32 flags = mode == 0 ? 1 : 0;
    int ok = 0, live = 0, second_live = 0;
    if (!reject_lock(va, 0, flags, NV_ERR_INVALID_ARGUMENT) ||
        !reject_lock(va, NEKO_NV_USER_PIN_MAX_PAGES + 1, flags, NV_ERR_INVALID_ARGUMENT) ||
        !reject_lock(va, 1, 2, NV_ERR_INVALID_ARGUMENT) ||
        !reject_lock((void*)(NvUPtr)(address + 1), 1, flags, NV_ERR_INVALID_ARGUMENT) ||
        os_lock_user_pages(va, 1, NULL, flags) != NV_ERR_INVALID_ARGUMENT ||
        os_unlock_user_pages(1, original, flags) != NV_ERR_INVALID_OBJECT_HANDLE ||
        os_unlock_user_pages(1, NULL, flags) != NV_ERR_INVALID_OBJECT_HANDLE) return 0;
    if (mode == 2) return reject_address(va, 0) && reject_address(va, 1);
    if (mode > 2) return 0;
    if (os_lock_user_pages(va, 1, &token, flags) != NV_OK) return 0;
    live = 1;
    if (!token || token == original || !neko_nv_user_pages_inspect(token, 1, flags) ||
        os_unlock_user_pages(2, token, flags) != NV_ERR_INVALID_ARGUMENT ||
        os_unlock_user_pages(1, token, flags ^ 1u) != NV_ERR_INVALID_ARGUMENT ||
        !neko_nv_user_pages_inspect(token, 1, flags)) goto done;
    if (os_unlock_user_pages(1, token, flags) != NV_OK) goto done;
    live = 0;
    if (os_unlock_user_pages(1, token, flags) != NV_ERR_INVALID_OBJECT_HANDLE ||
        neko_nv_user_pages_inspect(token, 1, flags)) goto done;
    if (mode == 1 && !reject_lock(va, 1, 1, NV_ERR_NOT_SUPPORTED)) goto done;
    // Same page and registry slot may be reused; the original cookie must
    // never designate the new independent native lease or free its owner.
    if (os_lock_user_pages(va, 1, &again, 0) != NV_OK) goto done;
    second_live = 1;
    if (!again || again == original || again == token || !neko_nv_user_pages_inspect(again, 1, 0) ||
        os_unlock_user_pages(1, token, flags) != NV_ERR_INVALID_OBJECT_HANDLE ||
        !neko_nv_user_pages_inspect(again, 1, 0)) goto done;
    if (os_unlock_user_pages(1, again, 0) != NV_OK) goto done;
    second_live = 0;
    ok = os_unlock_user_pages(1, again, 0) == NV_ERR_INVALID_OBJECT_HANDLE &&
         !neko_nv_user_pages_inspect(again, 1, 0);
done:
    if (second_live) os_unlock_user_pages(1, again, 0);
    if (live) os_unlock_user_pages(1, token, flags);
    return ok;
}
