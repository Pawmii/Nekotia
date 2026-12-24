#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Global RM registry lifetime before OBJSYS exists. Serial startup/teardown;
// the staged driver publishes no settings writable by users.
int neko_nv_registry_start(void);
int neko_nv_registry_check(void);
int neko_nv_registry_stop(void);

#ifdef __cplusplus
}
#endif
