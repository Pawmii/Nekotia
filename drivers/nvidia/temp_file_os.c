// Exact pinned 620.73.04 Linux temporary-file and TASK_SIZE ABI.
// RM FBSR preflight uses actual reserve-before-suspend and positioned I/O.
// Native implementation is kernel-owned RAM only; no configured /tmp path.
#include <nv.h>
#include <os-interface.h>
#include <osapi.h>
#include "bridge.h"
#include "port.h"
#include "temp_file_os.h"

static NV_STATUS status_of(int status)
{
    switch (status) {
        case NEKO_NV_TEMP_OK: return NV_OK;
        case NEKO_NV_TEMP_INVALID: return NV_ERR_INVALID_ARGUMENT;
        case NEKO_NV_TEMP_HANDLE: return NV_ERR_INVALID_OBJECT_HANDLE;
        case NEKO_NV_TEMP_CONTEXT: return NV_ERR_ILLEGAL_ACTION;
        case NEKO_NV_TEMP_NOT_READY: return NV_ERR_NOT_READY;
        case NEKO_NV_TEMP_LIMIT: return NV_ERR_INSUFFICIENT_RESOURCES;
        case NEKO_NV_TEMP_NO_MEMORY: return NV_ERR_NO_MEMORY;
        case NEKO_NV_TEMP_EOF: return NV_ERR_OPERATING_SYSTEM; // exact-count ABI; no short success
        default: return NV_ERR_INVALID_STATE;
    }
}
NV_STATUS NV_API_CALL os_allocate_temporary_file(void **file, NvU64 size)
{
    const int result = neko_nv_temp_allocate(file, size);
    // Pinned Linux fallocate preflight reports insufficient resources on
    // inability to reserve backing; keep a distinct honest metadata/OOM status
    // for an empty open, and never publish a partial reserved file.
    if (size && result == NEKO_NV_TEMP_NO_MEMORY) return NV_ERR_INSUFFICIENT_RESOURCES;
    return status_of(result);
}
void NV_API_CALL os_close_file(void *file)
{
    const int result = neko_nv_temp_close(file);
    // Void vendor ABI cannot return an error; invalid/duplicate tokens and
    // illegal contexts never free another object. No pointer in the log.
    if (result != NEKO_NV_TEMP_OK && neko_nv_can_sleep())
        neko_nv_log("[nvidia] rejected invalid anonymous temporary-file close\n");
}
NV_STATUS NV_API_CALL os_write_file(void *file, NvU8 *buffer, NvU64 size, NvU64 offset)
{
    return status_of(neko_nv_temp_write(file, buffer, size, offset));
}
NV_STATUS NV_API_CALL os_read_file(void *file, NvU8 *buffer, NvU64 size, NvU64 offset)
{
    return status_of(neko_nv_temp_read(file, buffer, size, offset));
}
NvU64 NV_API_CALL os_get_max_user_va(void)
{
    return neko_nv_temp_max_user_va();
}

// Actual portable os.c entry points and os_init.c CPU VA-width consumer;
// no test handles, read bytes or backing data ever go to user space.
int neko_nv_temp_abi_check(void)
{
    enum { PAGE = 4096, N = 31 };
    NvU8 data[N], readback[N], hole[N];
    void *a = NULL, *b = NULL, *stale = NULL, *extra = NULL;
    void *many[NEKO_NV_TEMP_MAX_FILES] = {0};
    int ok = 0;
#define CHECK(expr) do { if (!(expr)) goto out; } while (0)
    CHECK(os_get_max_user_va() == 0x0000800000000000ULL && osGetMaxUserVa() == os_get_max_user_va() &&
          osGetCpuVaAddrShift() == 48);
    CHECK(osAllocateTemporaryFile(NULL, 0) == NV_ERR_INVALID_ARGUMENT);
    CHECK(osAllocateTemporaryFile((void **)(uintptr_t)1, 0) == NV_ERR_INVALID_ARGUMENT);
    CHECK(osAllocateTemporaryFile(&extra, NEKO_NV_TEMP_MAX_BYTES + 1) == NV_ERR_INSUFFICIENT_RESOURCES && !extra);
    // Real preallocated extent with a non-page-aligned exact EOF.
    const NvU64 initial = 2 * PAGE + 7;
    CHECK(osAllocateTemporaryFile(&a, initial) == NV_OK && a);
    for (unsigned i = 0; i < N; ++i) { data[i] = (NvU8)(0x30 + i); readback[i] = 0xff; }
    CHECK(osReadFromFile(a, readback, 7, initial - 7) == NV_OK);
    for (unsigned i = 0; i < 7; ++i) CHECK(readback[i] == 0);
    for (unsigned i = 0; i < N; ++i) readback[i] = 0xff;
    CHECK(osReadFromFile(a, readback, N, initial - 7) == NV_ERR_OPERATING_SYSTEM);
    for (unsigned i = 0; i < N; ++i) CHECK(readback[i] == 0xff);
    CHECK(osWriteToFile(a, data, N, PAGE - 9) == NV_OK);
    CHECK(osReadFromFile(a, readback, N, PAGE - 9) == NV_OK);
    for (unsigned i = 0; i < N; ++i) CHECK(readback[i] == data[i]);
    // Positioned overwrite does not advance a hidden descriptor offset.
    CHECK(osWriteToFile(a, data + 3, 4, PAGE + 3) == NV_OK);
    CHECK(osReadFromFile(a, readback, 4, PAGE + 3) == NV_OK);
    for (unsigned i = 0; i < 4; ++i) CHECK(readback[i] == data[i + 3]);
    // Unwritten sparse gaps read zero, including a new page-group boundary.
    const NvU64 distant = 1024ULL * PAGE + 5;
    CHECK(osWriteToFile(a, data, N, distant) == NV_OK);
    CHECK(osReadFromFile(a, hole, N, distant - N) == NV_OK);
    for (unsigned i = 0; i < N; ++i) CHECK(hole[i] == 0);
    CHECK(osReadFromFile(a, readback, N, distant) == NV_OK);
    for (unsigned i = 0; i < N; ++i) CHECK(readback[i] == data[i]);
    CHECK(osReadFromFile(a, NULL, 0, distant + N) == NV_OK &&
          osWriteToFile(a, NULL, 0, NEKO_NV_TEMP_MAX_BYTES) == NV_OK);
    CHECK(osReadFromFile(a, readback, 1, distant + N) == NV_ERR_OPERATING_SYSTEM);
    CHECK(osWriteToFile(a, data, N, NEKO_NV_TEMP_MAX_BYTES - 1) == NV_ERR_INVALID_ARGUMENT &&
          osReadFromFile(a, readback, N, ~(NvU64)0) == NV_ERR_INVALID_ARGUMENT &&
          osWriteToFile(a, (NvU8 *)(uintptr_t)1, 1, 0) == NV_ERR_INVALID_ARGUMENT);
    // Independent zero-size fallback file, sparse growth and isolation.
    CHECK(osAllocateTemporaryFile(&b, 0) == NV_OK && b && b != a);
    CHECK(osReadFromFile(b, readback, 1, 0) == NV_ERR_OPERATING_SYSTEM);
    CHECK(osWriteToFile(b, data, N, PAGE + 2) == NV_OK);
    CHECK(osReadFromFile(b, hole, N, 0) == NV_OK);
    for (unsigned i = 0; i < N; ++i) CHECK(hole[i] == 0);
    CHECK(osReadFromFile(b, readback, N, PAGE + 2) == NV_OK);
    for (unsigned i = 0; i < N; ++i) CHECK(readback[i] == data[i]);
    stale = a; osCloseFile(a); a = NULL;
    CHECK(osAllocateTemporaryFile(&a, 1) == NV_OK && a && a != stale);
    CHECK(osReadFromFile(stale, readback, 1, 0) == NV_ERR_INVALID_OBJECT_HANDLE &&
          osWriteToFile(stale, data, 1, 0) == NV_ERR_INVALID_OBJECT_HANDLE &&
          osReadFromFile((void *)(uintptr_t)1, readback, 1, 0) == NV_ERR_INVALID_OBJECT_HANDLE &&
          neko_nv_temp_close(stale) == NEKO_NV_TEMP_HANDLE);
    osCloseFile(stale); // void ABI must not close the replacement object
    CHECK(osReadFromFile(a, readback, 1, 0) == NV_OK && readback[0] == 0);
    osCloseFile(a); a = NULL; osCloseFile(b); b = NULL;
    for (unsigned i = 0; i < NEKO_NV_TEMP_MAX_FILES; ++i)
        CHECK(osAllocateTemporaryFile(&many[i], 0) == NV_OK && many[i]);
    CHECK(osAllocateTemporaryFile(&extra, 0) == NV_ERR_INSUFFICIENT_RESOURCES && !extra);
    ok = 1;
out:
    if (a) osCloseFile(a);
    if (b) osCloseFile(b);
    if (extra) osCloseFile(extra);
    for (unsigned i = 0; i < NEKO_NV_TEMP_MAX_FILES; ++i) if (many[i]) osCloseFile(many[i]);
    return ok;
#undef CHECK
}
