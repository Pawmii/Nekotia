#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// RAW AUDIT ONLY. Not part of the staged/signed probe driver. Full startup
// must satisfy every actual external provider, control-device, capability,
// credential and platform policy prerequisite before invoking these.
struct os_work_queue;

enum NekoNvRmWorkResult {
    NEKO_NV_RMWORK_OK = 0,
    NEKO_NV_RMWORK_NOT_READY,
    NEKO_NV_RMWORK_NO_MEMORY,
    NEKO_NV_RMWORK_FULL,
    NEKO_NV_RMWORK_INVALID_CONTEXT,
    NEKO_NV_RMWORK_INVALID_ARGUMENT,
    NEKO_NV_RMWORK_STATE_IN_USE
};

// Native domain functions are private to the real vendor C bridge. Begin
// reserves initialization without workers; activate is called only after
// actual rm_init_rm success. Teardown closes submission and joins before
// rm_shutdown_rm. A failed init leaves the executor empty.
int neko_nv_rm_domain_begin(void);
int neko_nv_rm_domain_activate(void);
int neko_nv_rm_domain_abort(void);
int neko_nv_rm_domain_close(void);
int neko_nv_rm_domain_finish(void);
int neko_nv_rm_device_queue_create(const void *owner, struct os_work_queue **out);
int neko_nv_rm_device_queue_destroy(const void *owner, struct os_work_queue *q);
int neko_nv_rm_queue_submit(struct os_work_queue *q, void *data);
int neko_nv_rm_queue_flush(struct os_work_queue *q, int is_unload);
int neko_nv_rm_queue_is_unload(struct os_work_queue *q);

// This callback directly invokes upstream rm_execute_work_item(NULL,data)
// with its proper ABI and its own thread state, locks and cleanup.
void neko_nv_rm_execute_deferred(void *data);

// Called by the genuine future full loader, never by staged startup.
// Pass the actual return of rm_init_rm(NULL) to the activation hook; the
// loader owns RM rollback/shutdown, not this transport. Drain and join must
// succeed before rm_shutdown_rm(NULL); then call shutdown_complete.
// Native state pointers are kernel-only, never user addresses. The full
// device owner must serialize attach/detach and quiesce all producers/IRQs
// before detach; the adapter never creates/probes/claims a GPU.
uint32_t neko_nv_rm_work_activate_after_init(uint32_t rm_init_ok);
uint32_t neko_nv_rm_work_drain_before_shutdown(void);
uint32_t neko_nv_rm_work_shutdown_complete(void);

// Intentionally unresolved gates in the RAW graph. The full-loader gate
// must check its recorded successful rm_init_rm(NULL), real root/system
// capability ownership and applicable authorization policy, absence of any
// incompatible pre-OBJSYS staged resources, and hold the external lifecycle
// boundary. The device gate (detach=0/1) must check the genuine registered
// adapter's owner/private state and IRQ/DMA ownership on attach, and that
// producers/IRQs have been quiesced on detach. Neither gate may be inferred
// from metadata-only cap files, a probe descriptor, or a user-supplied flag.
// The caller must not hold RM locks needed by the dispatcher during flush
// or drain; pinned adapter-disable and power-management paths flush outside
// their API lock. Future loader must quiesce external callers before unload.
int neko_nv_full_rm_work_ready(void);
int neko_nv_full_rm_device_work_ready(void *nv_state, uint32_t detach);
uint32_t neko_nv_rm_work_attach(void *nv_state);
uint32_t neko_nv_rm_work_detach(void *nv_state);

#ifdef __cplusplus
}
#endif
