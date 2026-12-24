#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum NekoNvScreenState {
    NEKO_NV_SCREEN_NONE,
    NEKO_NV_SCREEN_INVALID,
    NEKO_NV_SCREEN_BOOTFB,
    NEKO_NV_SCREEN_REPLACED
};

struct NekoNvScreenSnapshot {
    enum NekoNvScreenState state;
    uint32_t width, height, pitch, depth;
    uint64_t physical, bytes;
};
// Read-only snapshot, even when bootfb was replaced; no pixel access.
void neko_nv_screen_snapshot(struct NekoNvScreenSnapshot *out);
// Reject attribution if another PCI function has a conflicting BAR.
int neko_nv_screen_unique(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                           uint64_t physical, uint64_t bytes);

struct NekoNvAdapterState;
int neko_nv_screen_check(void);
int neko_nv_screen_check_adapter(struct NekoNvAdapterState *adapter);

#ifdef __cplusplus
}
#endif
