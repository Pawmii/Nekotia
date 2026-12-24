// RAW AUDIT ONLY: exact pinned ABI for the full vendor RM work dispatcher.
// Do NOT link into the partial release: the real dispatcher requires the
// fully initialized resource server, thread-state, API/GPU locks and lookup
// infrastructure. The outer native loader owns full RM init/shutdown, all
// external readiness gates, and device lifetimes; this file owns only work.
#include <nv.h>
#include <nv-priv.h>
#include <os-interface.h>
#include <osapi.h>
#include <core/locks.h>
#include <core/system.h>
#include "port.h"
#include "rm_work_os.h"
#include "cc_platform.h"
#include "sys_platform.h"
#include "acpi_namespace_os.h"

#ifdef __use_altstack__
#error "Nekotia uses the actual kernel worker stack for RM dispatch"
#endif

static NV_STATUS work_status(int native)
{
    switch (native) {
        case NEKO_NV_RMWORK_OK: return NV_OK;
        case NEKO_NV_RMWORK_NOT_READY: return NV_ERR_NOT_READY;
        case NEKO_NV_RMWORK_NO_MEMORY: return NV_ERR_NO_MEMORY;
        case NEKO_NV_RMWORK_FULL: return NV_ERR_INSUFFICIENT_RESOURCES;
        case NEKO_NV_RMWORK_INVALID_CONTEXT: return NV_ERR_ILLEGAL_ACTION;
        case NEKO_NV_RMWORK_INVALID_ARGUMENT: return NV_ERR_INVALID_ARGUMENT;
        case NEKO_NV_RMWORK_STATE_IN_USE: return NV_ERR_STATE_IN_USE;
        default: return NV_ERR_INVALID_STATE;
    }
}

void neko_nv_rm_execute_deferred(void *data)
{
    // The portable RM object is NOT a naked function pointer. The actual
    // upstream dispatcher creates its real thread-state node, acquires the
    // requested API/GPU locks, resolves the device and unload policy, invokes
    // the callback, and releases the work item and its owned parameters.
    // On Nekotia there is no alternate NVIDIA stack to allocate or switch.
    rm_execute_work_item(NULL, data);
}

NV_STATUS NV_API_CALL os_queue_work_item(struct os_work_queue *queue, void *data)
{
    // Upstream may call from atomic context. Native queue submission is
    // allocation-free; on rejection we neither consume nor free data.
    return work_status(neko_nv_rm_queue_submit(queue, data));
}
NV_STATUS NV_API_CALL os_flush_work_queue(struct os_work_queue *queue, NvBool is_unload)
{
    return work_status(neko_nv_rm_queue_flush(queue, is_unload));
}
NvBool NV_API_CALL os_is_queue_flush_ongoing(struct os_work_queue *queue)
{
    return neko_nv_rm_queue_is_unload(queue) != 0;
}

uint32_t neko_nv_rm_work_activate_after_init(uint32_t rm_init_ok)
{
    if (!neko_nv_can_sleep()) return NV_ERR_ILLEGAL_ACTION;
    // Linux starts nv_kthread_q only after actual rm_init_rm succeeds.
    // The real future full loader must hold its initialization boundary
    // and pass that return value, not a synthesized success or probe state.
    if (rm_init_ok != NV_TRUE || !portIsInitialized() ||
        !neko_nv_cc_platform_ready() || !neko_nv_sys_platform_known() ||
        !neko_nv_acpi_static_config_ready() || !neko_nv_full_rm_work_ready())
        return NV_ERR_NOT_READY;

    OBJSYS *sys = SYS_GET_INSTANCE();
    nv_state_t *ctl = nv_get_ctl_state();
    if (!sys || !sys->pGpuMgr || !sys->pOsRmCaps || !ctl ||
        !NV_IS_CTL_DEVICE(ctl) || !ctl->event_spinlock)
        return NV_ERR_INVALID_STATE;

    // The upstream successful constructor owns the real API and GPU
    // locks. Check the callable lock path itself in an actual RM thread
    // state before permitting any worker to dispatch.
    THREAD_STATE_NODE thread;
    threadStateInit(&thread, THREAD_STATE_FLAGS_NONE);
    NV_STATUS status = rmLocksAcquireAll(RM_LOCK_MODULES_OSAPI);
    if (status == NV_OK)
        rmLocksReleaseAll();
    threadStateFree(&thread, THREAD_STATE_FLAGS_NONE);
    if (status != NV_OK)
        return status;

    status = work_status(neko_nv_rm_domain_begin());
    if (status != NV_OK)
        return status;
    status = work_status(neko_nv_rm_domain_activate());
    if (status != NV_OK)
    {
        // Executor initialization failed; no work or worker remains.
        // Only the full loader (which successfully initialized RM) owns
        // actual rm_shutdown_rm(NULL). Do not tear down a partial RM here.
        if (neko_nv_rm_domain_abort() != NEKO_NV_RMWORK_OK)
            return NV_ERR_INVALID_STATE;
    }
    return status;
}

uint32_t neko_nv_rm_work_drain_before_shutdown(void)
{
    if (!neko_nv_can_sleep()) return NV_ERR_ILLEGAL_ACTION;
    if (!SYS_GET_INSTANCE() || !portIsInitialized()) return NV_ERR_INVALID_STATE;
    // Do not re-test changing policy gates during teardown. Native close
    // refuses still-attached device queues, stops admission, drains accepted
    // work with unload flag intact, and joins before allowing actual RM
    // shutdown. A failed drain must not be reported as completed.
    return work_status(neko_nv_rm_domain_close());
}

uint32_t neko_nv_rm_work_shutdown_complete(void)
{
    if (!neko_nv_can_sleep()) return NV_ERR_ILLEGAL_ACTION;
    if (SYS_GET_INSTANCE()) return NV_ERR_STATE_IN_USE;
    return work_status(neko_nv_rm_domain_finish());
}

uint32_t neko_nv_rm_work_attach(void *state)
{
    nv_state_t *nv = state;
    if (!neko_nv_can_sleep()) return NV_ERR_ILLEGAL_ACTION;
    if (!nv || NV_IS_CTL_DEVICE(nv) || nv->queue || !NV_GET_NV_PRIV(nv))
        return NV_ERR_INVALID_ARGUMENT;
    // Pinned Linux makes the device queue before rm_init_adapter.
    // The native owner must prove real RM-owned private adapter state and
    // an initialized/safe IRQ/DMA ownership policy (not a software probe).
    if (!SYS_GET_INSTANCE() || !neko_nv_full_rm_device_work_ready(nv, 0))
        return NV_ERR_NOT_READY;
    struct os_work_queue *q = NULL;
    NV_STATUS status = work_status(neko_nv_rm_device_queue_create(nv, &q));
    if (status == NV_OK)
        nv->queue = q; // publish only the successfully started native queue
    return status;
}

uint32_t neko_nv_rm_work_detach(void *state)
{
    nv_state_t *nv = state;
    if (!neko_nv_can_sleep()) return NV_ERR_ILLEGAL_ACTION;
    if (!nv || NV_IS_CTL_DEVICE(nv) || !nv->queue)
        return NV_ERR_INVALID_ARGUMENT;
    // The full owner has disabled/quiesced new IRQ/client/device producer
    // paths and still owns this genuine state until queue join completes.
    if (!SYS_GET_INSTANCE() || !neko_nv_full_rm_device_work_ready(nv, 1))
        return NV_ERR_NOT_READY;
    NV_STATUS status = work_status(neko_nv_rm_device_queue_destroy(nv, nv->queue));
    // Keep nv->queue associated while draining so the real dispatcher's
    // bDropOnUnloadQueueFlush policy sees this queue's actual unload flag.
    if (status == NV_OK)
        nv->queue = NULL;
    return status;
}
