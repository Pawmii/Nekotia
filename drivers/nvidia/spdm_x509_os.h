#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Public DER parsing/metadata tests only, NOT certificate trust validation.
int neko_nv_spdm_x509_check(void);
int neko_nv_spdm_x509_check_vectors(void);
#ifdef __cplusplus
}
#endif
