#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Public DER parsing/metadata tests only, NOT certificate trust validation.
int neko_nv_spdm_x509_check(void);
int neko_nv_spdm_x509_check_vectors(void);
// Existing public mathematical signature vectors; no certificate trust.
int neko_nv_spdm_public_verify_check(void);
int neko_nv_spdm_public_verify_check_vectors(void);
// Standard ephemeral P384 lifecycle only: 1 actual source unavailable
// and denial verified; 2 ephemeral pair success using the actual source
// linked to this test; 0 invariant/error. No SPDM session or trust result.
int neko_nv_spdm_ecdh_check(void);
#ifdef __cplusplus
}
#endif
