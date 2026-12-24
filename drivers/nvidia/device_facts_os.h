#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Private in-memory parser fixture, never a real NVIDIA PCI function/PDI.
int neko_nv_device_facts_check(void);

struct NekoNvAdapterState;
// Genuine registered preattach nv_state_t only. Returns:
//   1 = checked usable PDI capability (no identifier returned/logged)
//   0 = no usable PDI via checked config / no extended config
//  -1 = provenance, malformed config, read, or IRQ-idle check failure.
// Never claims a GPU, IRQ route, DMA grant, or completed RM initialization.
int neko_nv_device_facts_check_adapter(struct NekoNvAdapterState *adapter);

#ifdef __cplusplus
}
#endif
