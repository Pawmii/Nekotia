#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Module-owned anonymous RAM files only. Never a path, VFS fd, user mapping,
// DMA address or raw backing pointer. Non-recycled opaque handle IDs are
// matched against the live native table, never dereferenced. Full RM must
// release every file before stopping; this stage does not enable GPU PM.
#define NEKO_NV_TEMP_MAX_FILES 16u
#define NEKO_NV_TEMP_MAX_BYTES (1ull << 30)
enum NekoNvTempStatus {
    NEKO_NV_TEMP_OK = 0, NEKO_NV_TEMP_INVALID, NEKO_NV_TEMP_HANDLE,
    NEKO_NV_TEMP_CONTEXT, NEKO_NV_TEMP_NOT_READY, NEKO_NV_TEMP_LIMIT,
    NEKO_NV_TEMP_NO_MEMORY, NEKO_NV_TEMP_EOF
};
int neko_nv_temp_files_start(void);
// First closes admission. A live owner must close its files; no destructor
// silently consumes them. A retry succeeds when all handles are drained.
int neko_nv_temp_files_stop(void);
int neko_nv_temp_files_check(void);
// Prepublication integration fixture only; actually closes and restarts admission.
int neko_nv_temp_files_restart_check(void);

// Private C/vendor ABI -> native C++ bridge. Not user ioctls.
int neko_nv_temp_allocate(void **out, uint64_t size);
int neko_nv_temp_read(void *handle, void *buffer, uint64_t size, uint64_t offset);
int neko_nv_temp_write(void *handle, const void *buffer, uint64_t size, uint64_t offset);
int neko_nv_temp_close(void *handle);
uint64_t neko_nv_temp_max_user_va(void);
int neko_nv_temp_abi_check(void);

#ifdef __cplusplus
}
#endif
