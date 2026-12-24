#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define NEKO_NV_PAGE_SIZE 4096u
void *neko_nv_pages(uint32_t count, int contiguous);
void neko_nv_release_pages(void *base, uint32_t count, int contiguous);
uint64_t neko_nv_physical(void *base, uint32_t index, int contiguous);
int neko_nv_pages_check(void);

#ifdef __cplusplus
}
#endif
