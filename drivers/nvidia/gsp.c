// Keep the NVIDIA firmware reader in its own translation unit. Only the two
// stateless container helpers are reachable, after the signed digest check.
#include "src/kernel/gpu/gsp/kernel_gsp.c"
#include "port.h"
#include "bridge.h"

static int section(const void *data, NvU32 size, const char *name, NvU64 *length)
{
    const void *start = NULL;
    if (_kgspFwContainerGetSection(NULL, NULL, data, size, name, &start, length) != NV_OK)
        return 0;
    NvU64 offset = (NvUPtr)start - (NvUPtr)data;
    return offset < size && *length && *length <= size - offset;
}

uint32_t neko_nv_gsp_image_size(const void *data, uint32_t size)
{
    NvU64 imageSize, signatureSize, buildIdSize;
    if (_kgspFwContainerVerifyVersion(NULL, NULL, data, size, "GA10x GSP") != NV_OK ||
        !section(data, size, GSP_IMAGE_SECTION_NAME, &imageSize) ||
        !section(data, size, GSP_SIGNATURE_SECTION_NAME_PREFIX "ga10x", &signatureSize) ||
        !section(data, size, GSP_BUILD_ID_SECTION_NAME, &buildIdSize))
        return 0;
    return (uint32_t)imageSize;
}

// Before the complete RM logger exists, emit the originating function and line
// for NV_CHECK diagnostics, without interpreting untrusted formatting arguments.
void nvDbg_Printf(const char *file, int line, const char *function, int level, const char *fmt, ...)
{
    neko_nv_log("[nvidia] ");
    neko_nv_log(function);
    neko_nv_log(" at ");
    neko_nv_log(file);
    neko_nv_log(":");
    neko_nv_log_number(line);
    neko_nv_log("\n");
}
