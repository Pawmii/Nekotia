#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Ordinary scheduler-clock producer lifetime, private CPU-only integration
// checks. No vendor RC/nano timer callback, GPU event, IRQ or device owner.
int neko_nv_timer_fixture(void);
int neko_nv_timer_idle(void);
int neko_nv_timer_fixture_status(void);
#ifdef __cplusplus
}
#endif
