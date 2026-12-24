#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Integration boot only, before the adapter becomes visible to clients.
// Probes the real portable NVLink library with zero registered devices,
// unloads it, and does not enable NVLink support on GA106.
int neko_nv_nvlink_check(void);

#ifdef __cplusplus
}
#endif
