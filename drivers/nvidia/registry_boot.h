#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Global RM registry lifetime before OBJSYS exists. Serial startup/teardown;
// the staged driver publishes no settings writable by users.
int neko_nv_registry_start(void);
int neko_nv_registry_check(void);
int neko_nv_registry_stop(void);

// Actual private prepublication ownership/failure test. Never exposes the
// registry or an owner receipt to userspace or grants a capability.
int neko_nv_registry_boot_check(void);
int neko_nv_registry_boot_clean(void);

// Exact pinned derivative's actual singleton state/generation observers.
// Internal native loader only; these do not adopt or mutate an existing list.
int neko_nv_registry_native_idle(void);
int neko_nv_registry_native_seed_allowed(void);
uint64_t neko_nv_registry_native_generation(void);
int neko_nv_registry_native_count_is(uint32_t expected);

enum NekoNvRegistryAllocSite {
    NEKO_NV_REGISTRY_ALLOC_NODE = 1,
    NEKO_NV_REGISTRY_ALLOC_NAME
};
int neko_nv_registry_alloc_fault(uint32_t site);

#ifdef __cplusplus
}
#endif
