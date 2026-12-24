// Optional Linux/glibc Vulkan 1.2 guest client. Use the real Khronos header, never a hand-written ABI.
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 8, HEIGHT = 8, BYTES = WIDTH * HEIGHT * 4 };
static const uint64_t timeout_ns = UINT64_C(5000000000);
#define VK_OK(expr) do { VkResult r_ = (expr); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "vkprobe: %s: VkResult %d\n", #expr, (int)r_); goto cleanup; } } while (0)

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *p, uint32_t mask,
                            VkMemoryPropertyFlags required) {
    for (uint32_t i = 0; i < p->memoryTypeCount; ++i)
        if ((mask & (1u << i)) && (p->memoryTypes[i].propertyFlags & required) == required) return i;
    return UINT32_MAX;
}

static int transfer(VkPhysicalDevice pd, uint32_t family) {
    int ok = 0;
    VkDevice dev = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory local = VK_NULL_HANDLE, host = VK_NULL_HANDLE;
    void *mapped = NULL;
    VkPhysicalDeviceMemoryProperties mem;
    VkFormatProperties fmt;
    vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8B8A8_UNORM, &fmt);
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((fmt.optimalTilingFeatures & required) != required) {
        fputs("vkprobe: optimal RGBA8 transfer src/dst unsupported\n", stderr); return 0;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mem);
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex=family, .queueCount=1, .pQueuePriorities=&priority};
    VkDeviceCreateInfo di = {.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount=1, .pQueueCreateInfos=&qi};
    VK_OK(vkCreateDevice(pd, &di, NULL, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, family, 0, &queue);
    printf("vkprobe: graphics queue created, family %u\n", family);

    VkImageCreateInfo ii = {.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType=VK_IMAGE_TYPE_2D,
        .format=VK_FORMAT_R8G8B8A8_UNORM, .extent={WIDTH, HEIGHT, 1}, .mipLevels=1, .arrayLayers=1,
        .samples=VK_SAMPLE_COUNT_1_BIT, .tiling=VK_IMAGE_TILING_OPTIMAL, .sharingMode=VK_SHARING_MODE_EXCLUSIVE,
        .usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout=VK_IMAGE_LAYOUT_UNDEFINED};
    VK_OK(vkCreateImage(dev, &ii, NULL, &image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    uint32_t t = memory_type(&mem, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) { fputs("vkprobe: no DEVICE_LOCAL image memory\n", stderr); goto cleanup; }
    VkMemoryDedicatedAllocateInfo dedicated = {.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image=image};
    VkMemoryAllocateInfo alloc = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext=&dedicated,
        .allocationSize=req.size, .memoryTypeIndex=t};
    VK_OK(vkAllocateMemory(dev, &alloc, NULL, &local));
    VK_OK(vkBindImageMemory(dev, image, local, 0));
    printf("vkprobe: device-local RGBA8 image bound (memory type %u)\n", t);

    VkBufferCreateInfo bi = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size=BYTES,
        .usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    VK_OK(vkCreateBuffer(dev, &bi, NULL, &buf));
    vkGetBufferMemoryRequirements(dev, buf, &req);
    t = memory_type(&mem, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t == UINT32_MAX) t = memory_type(&mem, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t == UINT32_MAX) { fputs("vkprobe: no host-visible readback memory\n", stderr); goto cleanup; }
    dedicated.image = VK_NULL_HANDLE; dedicated.buffer = buf;
    alloc.allocationSize = req.size; alloc.memoryTypeIndex = t;
    VK_OK(vkAllocateMemory(dev, &alloc, NULL, &host));
    VK_OK(vkBindBufferMemory(dev, buf, host, 0));
    VK_OK(vkMapMemory(dev, host, 0, VK_WHOLE_SIZE, 0, &mapped));
    memset(mapped, 0x5a, BYTES); // an untouched buffer must not be able to pass accidentally
    VkMappedMemoryRange mr = {.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory=host, .offset=0, .size=VK_WHOLE_SIZE};
    if (!(mem.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        VK_OK(vkFlushMappedMemoryRanges(dev, 1, &mr));

    VkCommandPoolCreateInfo pi = {.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex=family};
    VK_OK(vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo ai = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=pool, .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount=1};
    VK_OK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo begin = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_OK(vkBeginCommandBuffer(cb, &begin));
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier ib = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout=VK_IMAGE_LAYOUT_UNDEFINED, .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .image=image, .subresourceRange=range};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &ib);
    VkClearColorValue red = {.float32={1.0f, 0.0f, 0.0f, 1.0f}};
    vkCmdClearColorImage(cb, image, ib.newLayout, &red, 1, &range);
    ib.oldLayout = ib.newLayout; ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &ib);
    VkBufferImageCopy region = {.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .imageExtent={WIDTH,HEIGHT,1}};
    vkCmdCopyImageToBuffer(cb, image, ib.newLayout, buf, 1, &region);
    VkMemoryBarrier mb = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &mb, 0, NULL, 0, NULL);
    VK_OK(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fi = {.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_OK(vkCreateFence(dev, &fi, NULL, &fence));
    VkSubmitInfo submit = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount=1, .pCommandBuffers=&cb};
    VK_OK(vkQueueSubmit(queue, 1, &submit, fence));
    VkResult waited = vkWaitForFences(dev, 1, &fence, VK_TRUE, timeout_ns);
    if (waited != VK_SUCCESS) {
        fprintf(stderr, "vkprobe: vkWaitForFences returned %d after submission; stopping without freeing pending command buffers\n",
                (int)waited);
        fflush(NULL); _Exit(4); // A stuck queue is not success; don't hang in vkDeviceWaitIdle on teardown.
    }
    if (!(mem.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        VK_OK(vkInvalidateMappedMemoryRanges(dev, 1, &mr));
    const uint8_t *bytes = mapped;
    const uint8_t expected[4] = {255,0,0,255};
    for (unsigned i = 0; i < WIDTH*HEIGHT; ++i) {
        const uint8_t *pixel = bytes + 4*i;
        if (memcmp(pixel, expected, 4)) {
            fprintf(stderr, "vkprobe: pixel %u,%u: %u %u %u %u (wanted 255 0 0 255)\n",
                    i%WIDTH, i/WIDTH, pixel[0],pixel[1],pixel[2],pixel[3]); goto cleanup;
        }
    }
    puts("vkprobe: GPU clear/copy/fence/readback verified (64 red RGBA8 pixels); not rasterization or display");
    ok = 1;
cleanup:
    if (mapped) vkUnmapMemory(dev, host);
    if (fence) vkDestroyFence(dev, fence, NULL);
    if (pool) vkDestroyCommandPool(dev, pool, NULL);
    if (buf) vkDestroyBuffer(dev, buf, NULL);
    if (image) vkDestroyImage(dev, image, NULL);
    if (host) vkFreeMemory(dev, host, NULL);
    if (local) vkFreeMemory(dev, local, NULL);
    if (dev) vkDestroyDevice(dev, NULL);
    return ok;
}

int main(int argc, char **argv) {
    int loader_only = argc == 2 && !strcmp(argv[1], "--loader-only");
    if (argc != 1 && !loader_only) { fputs("usage: vkprobe [--loader-only]\n", stderr); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("vkprobe: reached main");
    int ok = 0;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice *devices = NULL;
    PFN_vkEnumerateInstanceVersion get_version =
        (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    uint32_t version = VK_API_VERSION_1_0;
    if (get_version) VK_OK(get_version(&version));
    printf("vkprobe: loader API %u.%u.%u\n", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
           VK_VERSION_PATCH(version));
    if (version < VK_API_VERSION_1_2) { fprintf(stderr, "vkprobe: loader below Vulkan 1.2 (%#x)\n",version); goto cleanup; }
    VkApplicationInfo app = {.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName="Nekotia vkprobe",
        .apiVersion=VK_API_VERSION_1_2};
    VkInstanceCreateInfo ci = {.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo=&app};
    VkResult created = vkCreateInstance(&ci,NULL,&inst);
    if (loader_only && created == VK_ERROR_INCOMPATIBLE_DRIVER) {
        puts("vkprobe: OSS loader-only passed: no ICD (vkCreateInstance=-9)");
        return 0;
    }
    if (created != VK_SUCCESS) {
        fprintf(stderr, "vkprobe: vkCreateInstance: VkResult %d\n", (int)created); goto cleanup;
    }
    uint32_t count = 0;
    VK_OK(vkEnumeratePhysicalDevices(inst,&count,NULL));
    if (loader_only) {
        if (!count) { ok = 1; puts("vkprobe: OSS loader-only passed: physical device count 0"); }
        else fprintf(stderr, "vkprobe: expected no device on OSS-only image, found %u\n", count);
        goto cleanup;
    }
    printf("vkprobe: %u physical device(s)\n",count);
    if (!count || count > 256) { fputs("vkprobe: no device or invalid inventory\n",stderr); goto cleanup; }
    devices = calloc(count,sizeof(*devices));
    if (!devices) { fputs("vkprobe: no memory for inventory\n",stderr); goto cleanup; }
    VK_OK(vkEnumeratePhysicalDevices(inst,&count,devices)); // VK_INCOMPLETE is not a passing inventory
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties basic;
        vkGetPhysicalDeviceProperties(devices[i],&basic);
        printf("vkprobe: %s %04x:%04x type=%d api=%#x driver=%#x\n", basic.deviceName,
               basic.vendorID, basic.deviceID, (int)basic.deviceType, basic.apiVersion, basic.driverVersion);
        if (basic.vendorID != 0x10de || basic.deviceID != 0x2504 ||
            basic.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU || basic.apiVersion < VK_API_VERSION_1_2) continue;
        VkPhysicalDeviceDriverProperties driver = {.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 props = {.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext=&driver};
        vkGetPhysicalDeviceProperties2(devices[i],&props);
        printf("vkprobe: driver %s (id %d)\n",driver.driverName,(int)driver.driverID);
        if (driver.driverID != VK_DRIVER_ID_NVIDIA_PROPRIETARY) continue;
        uint32_t nf = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i],&nf,NULL);
        if (!nf || nf > 256) { fputs("vkprobe: invalid queue inventory\n",stderr); goto cleanup; }
        VkQueueFamilyProperties *families = calloc(nf,sizeof(*families));
        if (!families) { fputs("vkprobe: no memory for queue inventory\n",stderr); goto cleanup; }
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i],&nf,families);
        uint32_t q = 0;
        while (q < nf && (!families[q].queueCount || !(families[q].queueFlags & VK_QUEUE_GRAPHICS_BIT))) ++q;
        free(families);
        if (q == nf) { fputs("vkprobe: GA106 recognized, no graphics queue\n",stderr); goto cleanup; }
        ok = transfer(devices[i],q); goto cleanup;
    }
    fputs("vkprobe: no matching discrete GA106 with proprietary NVIDIA userspace driver\n",stderr);
cleanup:
    free(devices);
    if (inst) vkDestroyInstance(inst,NULL);
    return ok ? 0 : 1;
}
