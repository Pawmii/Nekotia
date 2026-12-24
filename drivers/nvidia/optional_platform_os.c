// Exact optional desktop OS feature-availability profile for pinned 620.73.04.
// Native Nekotia currently has no Linux cgroup controller, DMA-BUF sharing,
// IMEX typed channel namespace, GRID/CSP/VGPU host/Device-VM transport.
// These are build and native-service facts, not claims inferred from a CPU,
// process ID, control fd, or PCI device. Never authorize resources here.
//
// The vendor's kernel-open/nvidia/os-interface.c implements conditional
// absence branches for the corresponding optional features. If a future
// vendor/native build enables them, this source must be revised rather than
// silently hiding them. No fake accounting charge/uncharge, native object
// reference, or successful no-op implementation is supplied.
#include <nv.h>
#include <os-interface.h>
#include <osapi.h>
#include "bridge.h"
#include "optional_platform_os.h"

#if !defined(NVCPU_X86_64) || !defined(NV_LINUX)
#error "Review optional absence profile for the actual vendor target ABI"
#endif
#if defined(NV_GRID_BUILD) || defined(NV_GRID_BUILD_CSP) || defined(NV_VGPU_KVM_BUILD) || \
    defined(NV_VGX_HYPER) || defined(NV_DEVICE_VM_BUILD) || defined(NV_DMEM_CGROUP_PRESENT) || \
    defined(NV_MISC_CGROUP_PRESENT) || defined(CONFIG_DMA_SHARED_BUFFER)
#error "Optional vendor service enabled: implement its native contract instead of using absence profile"
#endif

enum {
    NEKO_NV_CGROUP_CONTROLLER = OS_CGROUP_IMPL_NONE,
    NEKO_NV_GRID_BUILD = NV_FALSE,
    NEKO_NV_GRID_CSP = 0,
    NEKO_NV_NATIVE_DMA_BUF_NAMESPACE = NV_FALSE,
    NEKO_NV_NATIVE_IMEX_NAMESPACE = NV_FALSE,
    NEKO_NV_NATIVE_IMEX_CHANNELS = 0
};

// Upstream os-interface.h data ABI. These describe the native service
// inventory, not completed DMA imports or an enabled authorization channel.
NvBool os_dma_buf_enabled = NEKO_NV_NATIVE_DMA_BUF_NAMESPACE;
NvBool os_imex_channel_is_supported = NEKO_NV_NATIVE_IMEX_NAMESPACE;

NvU32 NV_API_CALL os_cgroup_implementation(void)
{
    // No DMEM or MISC native controller: memacctOneTimeSetup takes the
    // vendor's exact CGROUP_IMPL_NONE path, not a charged-success fallback.
    return NEKO_NV_CGROUP_CONTROLLER;
}

void *NV_API_CALL os_cgroup_for_pid(int pid, void *pidInfo, int impl)
{
    (void)pid;
    (void)pidInfo;
    (void)impl;
    // No native controller means no PID-to-cgroup association/token exists.
    return NULL;
}

void *NV_API_CALL os_cgroup_get_from_fd(NvU32 fd)
{
    (void)fd;
    // Do not inspect, duplicate or grant a foreign native file.
    return NULL;
}

void *NV_API_CALL os_cgroup_parent(void *cgroup)
{
    (void)cgroup;
    return NULL;
}

NvBool NV_API_CALL os_dmem_cgroup_state_evict_valuable(void *limit_pool, void *test_pool,
                                                       NvBool ignore_low, NvBool *ret_hit_low)
{
    (void)limit_pool;
    (void)test_pool;
    (void)ignore_low;
    (void)ret_hit_low;
    // Exact upstream no-DMEM branch. There is no pool or eviction result;
    // the optional out parameter remains untouched.
    return NV_FALSE;
}

NvBool NV_API_CALL os_is_grid_supported(void)
{
    return NEKO_NV_GRID_BUILD;
}

NvU32 NV_API_CALL os_get_grid_csp_support(void)
{
    return NEKO_NV_GRID_CSP;
}

NV_STATUS NV_API_CALL os_call_vgpu_vfio(void *info, NvU32 command)
{
    (void)info;
    (void)command;
    // Exact non-VGPU_KVM build branch. No guest transport or call issued.
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_device_vm_present(void)
{
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_inject_vgx_msi(NvU16 guest, NvU64 address, NvU32 data)
{
    (void)guest;
    (void)address;
    (void)data;
    // Exact non-VGX conditional branch. No interrupt programming/injection.
    return NV_ERR_NOT_SUPPORTED;
}

NvS32 NV_API_CALL os_imex_channel_count(void)
{
    return NEKO_NV_NATIVE_IMEX_CHANNELS;
}

NvS32 NV_API_CALL os_imex_channel_get(NvU64 descriptor)
{
    (void)descriptor;
    // Upstream no-filesystem/invalid-descriptor outcome. A native IMEX
    // typed channel fd cannot exist until that namespace is implemented;
    // never interpret a random descriptor as one.
    return -1;
}

int neko_nv_optional_platform_check(void)
{
    // Invoke the actual pinned RM wrappers after ordinary registry startup:
    // osCgroupImplementation gates memacct before any real GPU is needed.
    // No fake OBJGPU, client, cgroup, pool, privilege or file is created.
    NvBool untouched = NV_TRUE;
    if (os_cgroup_implementation() != OS_CGROUP_IMPL_NONE ||
        osCgroupImplementation() != CGROUP_IMPL_NONE ||
        osClientGroupID(0, NULL) != NULL ||
        os_cgroup_for_pid(-1, NULL, OS_CGROUP_IMPL_DMEM) != NULL ||
        os_cgroup_get_from_fd(0) != NULL ||
        osCgroupGetFromFd(-1) != NULL ||
        osCgroupParent(NULL) != NULL ||
        osCgroupCanEvict(NULL, NULL) != NV_FALSE ||
        os_dmem_cgroup_state_evict_valuable(NULL, NULL, NV_TRUE, &untouched) != NV_FALSE ||
        untouched != NV_TRUE)
        return 0;
    // GRID/CSP are directly consumed by GPU feature checks and the GSP
    // initialization key-value builder; this verifies absence, not GSP init.
    if (os_is_grid_supported() != NV_FALSE || os_get_grid_csp_support() != 0 ||
        os_call_vgpu_vfio(NULL, 0) != NV_ERR_NOT_SUPPORTED ||
        os_device_vm_present() != NV_ERR_NOT_SUPPORTED ||
        os_inject_vgx_msi(0, 0, 0) != NV_ERR_NOT_SUPPORTED)
        return 0;
    if (os_dma_buf_enabled != NV_FALSE || osDmabufIsSupported() != NV_FALSE ||
        os_imex_channel_is_supported != NV_FALSE || osImexChannelIsSupported() != NV_FALSE ||
        os_imex_channel_count() != 0 || osImexChannelCount() != 0 ||
        os_imex_channel_get(~(NvU64)0) != -1 || osImexChannelGet(0) != -1)
        return 0;
    neko_nv_log("[nvidia] optional native services absent: cgroup, GRID/CSP/vGPU/Device-VM, DMA-BUF, IMEX; no resource/accounting grant\n");
    return 1;
}
