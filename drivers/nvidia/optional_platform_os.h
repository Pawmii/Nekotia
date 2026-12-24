#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// The native desktop build's optional service-absence contract. One means
// actual ABI availability queries (including pinned RM wrappers) agree with
// the build profile; never means an absent service performed work.
int neko_nv_optional_platform_check(void);

#ifdef __cplusplus
}
#endif
