#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Real full-native x86 provider (raw audit only for now). A successful
// start means a consistent native platform report, NOT RM/device readiness.
// The independent ready gate MUST succeed before any full RM consumer can
// read the TDISP Boolean data ABI. Active/unknown CC is never admissible.
int neko_nv_tdisp_platform_start(void);
int neko_nv_tdisp_platform_ready(void);
int neko_nv_tdisp_platform_check(void);

// Same C source with private aliases in the signed probe. No actual
// vendor TDISP ABI or full-RM gate in the shipping staged provider.
// Diagnostic result: 1 = actual ordinary non-CC/no-service profile,
// 2 = actual blocked CC/unknown profile, 0 = unavailable/invariant failure.
// No TDI readiness, register mapping or device/driver admission.
int neko_nv_tdisp_fixture_start(void);
int neko_nv_tdisp_fixture_ready(void);
int neko_nv_tdisp_fixture_check(void);

#ifdef __cplusplus
}
#endif
