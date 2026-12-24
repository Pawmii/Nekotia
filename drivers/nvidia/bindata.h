#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Host-only staging of the pinned GA10x ucodes file, intended for the
// external bindata region consumed by GSP. The host RM treats this as one
// opaque byte sequence. No individual microcodes are parsed or executed.
typedef struct NekoNvBindataHostStage NekoNvBindataHostStage;
// 1: staged; 0: verified ucodes unavailable; -1: error. The independent
// stage owns all backing pages until release, even after the file is closed.
int neko_nv_bindata_stage(NekoNvBindataHostStage **out);
void neko_nv_bindata_stage_release(NekoNvBindataHostStage *stage);
// Exact byte count, NOT the rounded radix allocation size.
uint32_t neko_nv_bindata_stage_size(const NekoNvBindataHostStage *stage);
// Borrowed read-only CPU payload valid until release. Not a GPU/DMA address.
const void *neko_nv_bindata_stage_data(const NekoNvBindataHostStage *stage);
int neko_nv_bindata_stage_check(void);

#ifdef __cplusplus
}
#endif
