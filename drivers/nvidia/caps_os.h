#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// The real vendor system capability metadata tree. No capability FD or
// administrator authorization service exists yet.
int neko_nv_caps_start(void);
int neko_nv_caps_stop(void);
int neko_nv_caps_check(void);

// Narrow C/C++ bridge. VFS IDs identify exact owned metadata nodes; neither
// owner cookies nor object pointers are returned to userspace.
int neko_nv_caps_vfs_begin(void);
int neko_nv_caps_vfs_end(void);
int neko_nv_caps_vfs_dir(const char *path, uint32_t *id);
int neko_nv_caps_vfs_file(const char *path, uint32_t minor, uint32_t mode, uint32_t *id);
int neko_nv_caps_vfs_remove(const char *path, uint32_t id);
int neko_nv_caps_vfs_verify(const char *path, uint32_t id, int directory,
                            uint32_t minor, uint32_t mode);
// Returns 0 for an actual readable metadata file; never grants a capability.
int64_t neko_nv_caps_metadata_fd(uint64_t fd);

#ifdef __cplusplus
}
#endif
