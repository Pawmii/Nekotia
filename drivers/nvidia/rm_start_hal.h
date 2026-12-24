#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Private module-owned read-only chip catalog. Neither SYS_GET_INSTANCE nor
// engine interfaces are registered by this stage.
int neko_nv_hal_start(void);
int neko_nv_hal_stop(void);
int neko_nv_hal_match_ga106(uint32_t boot42);
int neko_nv_hal_check(void);
#ifdef __cplusplus
}
#endif
