#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// The real vendor system capability metadata tree. No capability FD or
// administrator authorization service exists yet.
// Native loader owns the canonical root alone. Root-only state precedes
// real vendor sysConstruct; only its actual OBJOS creates system children.
int neko_nv_caps_root_start(void);
int neko_nv_caps_root_check(void);
int neko_nv_caps_root_stop(void);
// Existing probe profile owns a temporary (not OBJSYS) system metadata tree.
int neko_nv_caps_start(void);
int neko_nv_caps_stop(void);
int neko_nv_caps_check(void);
// Before device attachment, actual initialized OBJSYS owns its system
// metadata; no temporary system_caps may coexist. Does not grant authority.
int neko_nv_caps_full_system_check(void);
// Prepublication integration only; unregister and re-register the genuine
// temporary vendor tree while the root itself stays live and empty between.
int neko_nv_caps_handoff_check(void);
// Read-only report after publication; never unregisters live metadata.
int neko_nv_caps_handoff_status(void);

// Narrow C/C++ bridge. VFS IDs identify exact owned metadata nodes; neither
// owner cookies nor object pointers are returned to userspace.
int neko_nv_caps_vfs_begin(void);
int neko_nv_caps_vfs_end(void);
int neko_nv_caps_vfs_root_check(uint32_t generation, int populated);
int neko_nv_caps_vfs_integration(void);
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
