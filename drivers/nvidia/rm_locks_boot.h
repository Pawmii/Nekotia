#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
// Actual native wrapper's receipt, not a GPU lock ownership/grant.
// Serialized private loader observation only.
int neko_nv_rm_locks_native_owned(void);
int neko_nv_rm_locks_boot_check(void);
#ifdef __cplusplus
}
#endif
