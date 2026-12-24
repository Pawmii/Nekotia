#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Known-answer standard interoperability checks only; no SPDM session or GPU.
int neko_nv_spdm_check(void);
// Host test helper omitting the deliberately failing authentication operation.
int neko_nv_spdm_check_vectors(void);
#ifdef __cplusplus
}
#endif
