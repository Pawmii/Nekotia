// Optional Linux/glibc Vulkan 1.2 guest client. Use the real Khronos header, never a hand-written ABI.
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vkprobe-shaders.inc"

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

typedef struct {
    VkImageView view;
    VkRenderPass pass;
    VkFramebuffer framebuffer;
    VkShaderModule vert, frag;
    VkPipelineLayout layout;
    VkPipeline pipeline;
} Triangle;

static void destroy_triangle(VkDevice dev, const Triangle *t) {
    if (t->pipeline) vkDestroyPipeline(dev,t->pipeline,NULL);
    if (t->layout) vkDestroyPipelineLayout(dev,t->layout,NULL);
    if (t->frag) vkDestroyShaderModule(dev,t->frag,NULL);
    if (t->vert) vkDestroyShaderModule(dev,t->vert,NULL);
    if (t->framebuffer) vkDestroyFramebuffer(dev,t->framebuffer,NULL);
    if (t->pass) vkDestroyRenderPass(dev,t->pass,NULL);
    if (t->view) vkDestroyImageView(dev,t->view,NULL);
}

// Only called after the independent transfer/readback test passes; caller owns all handles.
static int prepare_triangle(VkDevice dev, VkImage image, Triangle *t) {
    VkImageViewCreateInfo vi = {.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image=image, .viewType=VK_IMAGE_VIEW_TYPE_2D, .format=VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    VK_OK(vkCreateImageView(dev,&vi,NULL,&t->view));
    VkAttachmentDescription color = {.format=VK_FORMAT_R8G8B8A8_UNORM,
        .samples=VK_SAMPLE_COUNT_1_BIT, .loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp=VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .finalLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference attachment = {0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount=1, .pColorAttachments=&attachment};
    VkRenderPassCreateInfo ri = {.sType=VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount=1, .pAttachments=&color, .subpassCount=1, .pSubpasses=&subpass};
    VK_OK(vkCreateRenderPass(dev,&ri,NULL,&t->pass));
    VkFramebufferCreateInfo fi = {.sType=VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass=t->pass, .attachmentCount=1, .pAttachments=&t->view,
        .width=WIDTH, .height=HEIGHT, .layers=1};
    VK_OK(vkCreateFramebuffer(dev,&fi,NULL,&t->framebuffer));
    VkShaderModuleCreateInfo shader = {.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize=sizeof(vert_spv), .pCode=vert_spv};
    VK_OK(vkCreateShaderModule(dev,&shader,NULL,&t->vert));
    shader.codeSize=sizeof(frag_spv); shader.pCode=frag_spv;
    VK_OK(vkCreateShaderModule(dev,&shader,NULL,&t->frag));
    VkPipelineShaderStageCreateInfo stages[] = {
        {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_VERTEX_BIT,
            .module=t->vert,.pName="main"},
        {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_FRAGMENT_BIT,
            .module=t->frag,.pName="main"},
    };
    VkPipelineVertexInputStateCreateInfo vertex = {.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {0,0,WIDTH,HEIGHT,0,1};
    VkRect2D scissor = {{0,0},{WIDTH,HEIGHT}};
    VkPipelineViewportStateCreateInfo vp = {.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount=1,.pViewports=&viewport,.scissorCount=1,.pScissors=&scissor};
    VkPipelineRasterizationStateCreateInfo raster = {.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode=VK_POLYGON_MODE_FILL,.cullMode=VK_CULL_MODE_NONE,.frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE,.lineWidth=1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples=VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ca = {.colorWriteMask=VK_COLOR_COMPONENT_R_BIT|VK_COLOR_COMPONENT_G_BIT|
        VK_COLOR_COMPONENT_B_BIT|VK_COLOR_COMPONENT_A_BIT};
    VkPipelineColorBlendStateCreateInfo blend = {.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount=1,.pAttachments=&ca};
    VkPipelineLayoutCreateInfo li = {.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VK_OK(vkCreatePipelineLayout(dev,&li,NULL,&t->layout));
    VkGraphicsPipelineCreateInfo gi = {.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount=2,.pStages=stages,.pVertexInputState=&vertex,.pInputAssemblyState=&assembly,
        .pViewportState=&vp,.pRasterizationState=&raster,.pMultisampleState=&ms,.pColorBlendState=&blend,
        .layout=t->layout,.renderPass=t->pass,.subpass=0,.basePipelineIndex=-1};
    VK_OK(vkCreateGraphicsPipelines(dev,VK_NULL_HANDLE,1,&gi,NULL,&t->pipeline));
    return 1;
cleanup:
    return 0;
}

static void wait_complete(VkDevice dev, VkFence fence) {
    VkResult waited = vkWaitForFences(dev, 1, &fence, VK_TRUE, timeout_ns);
    if (waited != VK_SUCCESS) {
        fprintf(stderr, "vkprobe: vkWaitForFences returned %d after submission; stopping without freeing pending command buffers\n",
                (int)waited);
        fflush(NULL); _Exit(4); // Never treat a stuck queue as success or block indefinitely in vkDeviceWaitIdle.
    }
}

static int triangle_interior(unsigned x, unsigned y) {
    // Vertex positions (1,1), (7,1), (4,7) in our 8x8 positive-height viewport.
    // Pixel centres use doubled coordinates; no centre falls on a triangle edge.
    const unsigned X=2*x+1, Y=2*y+1;
    return Y>2 && Y<14 && 2*X>Y+2 && 2*X<30-Y;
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
    Triangle triangle = {0};
    VkPhysicalDeviceMemoryProperties mem;
    VkPhysicalDeviceProperties device_props;
    vkGetPhysicalDeviceProperties(pd,&device_props);
    if (!device_props.limits.standardSampleLocations) {
        fputs("vkprobe: standard sample locations required for exact pixel reference\n",stderr); return 0;
    }
    VkFormatProperties fmt;
    vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8B8A8_UNORM, &fmt);
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if ((fmt.optimalTilingFeatures & required) != required) {
        fputs("vkprobe: optimal RGBA8 transfer src/dst or color attachment unsupported\n", stderr); return 0;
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
        .usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .initialLayout=VK_IMAGE_LAYOUT_UNDEFINED};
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
    wait_complete(dev,fence);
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
    puts("vkprobe: GPU clear/copy/fence/readback verified (64 red RGBA8 pixels)");
    if (!prepare_triangle(dev,image,&triangle)) goto cleanup;
    puts("vkprobe: graphics pipeline created (validated SPIR-V vertex and fragment modules)");
    // The previous transfer is complete. Re-record the same buffer; change the host
    // sentinel so a stale or missing second transfer cannot satisfy any pixel check.
    VK_OK(vkResetFences(dev,1,&fence));
    VK_OK(vkResetCommandPool(dev,pool,0));
    memset(mapped,0xa5,BYTES);
    if (!(mem.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        VK_OK(vkFlushMappedMemoryRanges(dev,1,&mr));
    VK_OK(vkBeginCommandBuffer(cb,&begin));
    ib.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; ib.newLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ib.srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT; ib.dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0,0,NULL,0,NULL,1,&ib);
    VkClearValue background = {.color.float32={0.0f,0.0f,1.0f,1.0f}};
    VkRenderPassBeginInfo render = {.sType=VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass=triangle.pass,.framebuffer=triangle.framebuffer,.renderArea={{0,0},{WIDTH,HEIGHT}},
        .clearValueCount=1,.pClearValues=&background};
    vkCmdBeginRenderPass(cb,&render,VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,triangle.pipeline);
    vkCmdDraw(cb,3,1,0,0);
    vkCmdEndRenderPass(cb);
    ib.oldLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; ib.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; ib.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0,0,NULL,0,NULL,1,&ib);
    vkCmdCopyImageToBuffer(cb,image,ib.newLayout,buf,1,&region);
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,
                         1,&mb,0,NULL,0,NULL);
    VK_OK(vkEndCommandBuffer(cb));
    VK_OK(vkQueueSubmit(queue,1,&submit,fence));
    wait_complete(dev,fence);
    if (!(mem.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        VK_OK(vkInvalidateMappedMemoryRanges(dev,1,&mr));
    const uint8_t green[4]={0,255,0,255}, blue[4]={0,0,255,255};
    unsigned inside=0,outside=0;
    for (unsigned y=0; y<HEIGHT; ++y) for (unsigned x=0; x<WIDTH; ++x) {
        int covered=triangle_interior(x,y);
        const uint8_t *want=covered ? green : blue;
        const uint8_t *pixel=bytes+4*(y*WIDTH+x);
        if (memcmp(pixel,want,4)) {
            fprintf(stderr,"vkprobe: triangle pixel %u,%u: %u %u %u %u (wanted %s RGBA8)\n",
                    x,y,pixel[0],pixel[1],pixel[2],pixel[3],covered ? "green" : "blue"); goto cleanup;
        }
        if (covered) ++inside; else ++outside;
    }
    if (inside != 18 || outside != 46) {
        fputs("vkprobe: invalid triangle reference coverage\n",stderr); goto cleanup;
    }
    printf("vkprobe: GPU triangle rasterization/copy/fence/readback verified (%u green interior, %u blue background RGBA8 pixels)\n",
           inside,outside);
    ok = 1;
cleanup:
    if (mapped) vkUnmapMemory(dev, host);
    if (fence) vkDestroyFence(dev, fence, NULL);
    if (pool) vkDestroyCommandPool(dev, pool, NULL);
    destroy_triangle(dev,&triangle);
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
