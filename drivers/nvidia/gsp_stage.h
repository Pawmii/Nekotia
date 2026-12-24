#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Host-only staging of the pinned GA10x image and its signature bytes.
// This is not a DMA mapping or an authentication/boot result. In particular,
// no GPU address is available until the actual device's DMA domain is set up.
typedef struct NekoNvGspHostStage NekoNvGspHostStage;
// 1: staged and verified in host memory; 0: verified firmware unavailable;
// -1: allocation, layout or copy failed. A successful stage owns its frames.
int neko_nv_gsp_stage(NekoNvGspHostStage **out);
void neko_nv_gsp_stage_release(NekoNvGspHostStage *stage);
// Exact container section lengths, excluding any page padding.
int neko_nv_gsp_stage_sizes(const NekoNvGspHostStage *stage, uint32_t *image, uint32_t *signature);
// Same result convention, but release the staged data before returning.
int neko_nv_gsp_stage_check(void);

#ifdef __cplusplus
}
#endif
