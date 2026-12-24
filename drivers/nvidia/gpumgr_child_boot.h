#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
// Actual private generated OBJGPUMGR object only. No GPU, architecture
// child, registration, cache entry, SYS or grant. The vendor constructor
// and destructor remain original, including allocation assertions.
int neko_nv_gpumgr_child_alloc_fault(const void *parent);
int neko_nv_gpumgr_child_boot_check(void);
int neko_nv_gpumgr_child_boot_clean(void);
#ifdef __cplusplus
}
#endif
