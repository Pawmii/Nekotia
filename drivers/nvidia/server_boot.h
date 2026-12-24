#pragma once
#include <stdint.h>

// Only an actual private empty RsServer is used. No client, class catalog,
// live global resource server or permission grant is created by the fixture.
enum NekoNvServerAllocSite {
    NEKO_NV_SERVER_ALLOCATOR = 1,
    NEKO_NV_SERVER_BUCKETS,
    NEKO_NV_SERVER_CLIENT_LOCK,
    NEKO_NV_SERVER_SHARE_LOCK,
    NEKO_NV_SERVER_POLICY_DEFAULT,
    NEKO_NV_SERVER_POLICY_INTERNAL_FIRST,
    NEKO_NV_SERVER_POLICY_INTERNAL_SECOND,
    NEKO_NV_SERVER_DISABLED_LOCK
};

#ifdef __cplusplus
extern "C" {
#endif
int neko_nv_server_alloc_fault(const void *server, uint32_t site);
// Exact native derivative's private storage observers. No ownership transfer.
int neko_nv_server_storage_cold(const void *server);
int neko_nv_server_storage_empty(const void *server);
// The actual vendor destructor also uses this same empty storage path.
// Admission requires the private fixture's exact unused server.
uint32_t neko_nv_server_fixture_destroy(void *server);
int neko_nv_server_fixture_owns(const void *server);
int neko_nv_server_boot_clean(void);
int neko_nv_server_boot_check(void);
#ifdef __cplusplus
}
#endif
