// Genuine offscreen window-content composition on the exact NVIDIA GPU.
// Normal CPU presentation is unchanged. IPC-only performs no Vulkan API calls.
#define _POSIX_C_SOURCE 200809L
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
#include "vkcompose-protocol.h"
#include "vkcompose-shader.inc"

#define VK_OK(expr) do { VkResult r_=(expr); if(r_!=VK_SUCCESS) { \
    fprintf(stderr,"vkcompose: %s: VkResult %d\n",#expr,(int)r_);goto cleanup; } } while(0)
typedef struct { VkBuffer buffer; VkDeviceMemory mem; VkMemoryPropertyFlags properties; void *map; } Buffer;

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *p,uint32_t bits,VkMemoryPropertyFlags wanted) {
    for (uint32_t i=0;i<p->memoryTypeCount;++i)
        if ((bits&(1u<<i)) && (p->memoryTypes[i].propertyFlags&wanted)==wanted) return i;
    return UINT32_MAX;
}
static int create_buffer(VkDevice dev,const VkPhysicalDeviceMemoryProperties *p,VkDeviceSize bytes,
                         VkBufferUsageFlags usage,VkMemoryPropertyFlags wanted,Buffer *b) {
    VkBufferCreateInfo info={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=bytes,.usage=usage,.sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    VK_OK(vkCreateBuffer(dev,&info,NULL,&b->buffer));
    VkMemoryRequirements req;vkGetBufferMemoryRequirements(dev,b->buffer,&req);
    uint32_t type=memory_type(p,req.memoryTypeBits,wanted | ((wanted&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)?VK_MEMORY_PROPERTY_HOST_COHERENT_BIT:0));
    if (type==UINT32_MAX) type=memory_type(p,req.memoryTypeBits,wanted);
    if (type==UINT32_MAX) { fputs("vkcompose: required memory type unavailable\n",stderr);goto cleanup; }
    b->properties=p->memoryTypes[type].propertyFlags;
    VkMemoryDedicatedAllocateInfo dedicated={.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,.buffer=b->buffer};
    VkMemoryAllocateInfo alloc={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.pNext=&dedicated,.allocationSize=req.size,.memoryTypeIndex=type};
    VK_OK(vkAllocateMemory(dev,&alloc,NULL,&b->mem));
    VK_OK(vkBindBufferMemory(dev,b->buffer,b->mem,0));
    if (wanted&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) VK_OK(vkMapMemory(dev,b->mem,0,VK_WHOLE_SIZE,0,&b->map));
    return 1;
cleanup:
    return 0;
}
static void destroy_buffer(VkDevice dev,const Buffer *b) {
    if (b->map) vkUnmapMemory(dev,b->mem);
    if (b->buffer) vkDestroyBuffer(dev,b->buffer,NULL);
    if (b->mem) vkFreeMemory(dev,b->mem,NULL);
}

static int compose(VkPhysicalDevice pd,uint32_t family,const struct vc_snapshot *f,const uint8_t *expected) {
    int ok=0;
    VkDevice dev=VK_NULL_HANDLE;
    Buffer upload={0},input={0},readback={0};
    VkImage image=VK_NULL_HANDLE;
    VkDeviceMemory image_mem=VK_NULL_HANDLE;
    VkImageView view=VK_NULL_HANDLE;
    VkDescriptorSetLayout sets=VK_NULL_HANDLE;
    VkDescriptorPool dpool=VK_NULL_HANDLE;
    VkPipelineLayout pl=VK_NULL_HANDLE;
    VkShaderModule shader=VK_NULL_HANDLE;
    VkPipeline pipeline=VK_NULL_HANDLE;
    VkCommandPool pool=VK_NULL_HANDLE;
    VkFence fence=VK_NULL_HANDLE;
    VkDeviceSize inbytes=(VkDeviceSize)f->total*4,outbytes=(VkDeviceSize)f->width*f->height*4;
    VkPhysicalDeviceMemoryProperties mp;vkGetPhysicalDeviceMemoryProperties(pd,&mp);
    VkFormatProperties fmt;vkGetPhysicalDeviceFormatProperties(pd,VK_FORMAT_R8G8B8A8_UNORM,&fmt);
    if ((fmt.optimalTilingFeatures&(VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT|VK_FORMAT_FEATURE_TRANSFER_SRC_BIT))!=
        (VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT|VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) {
        fputs("vkcompose: RGBA8 storage/transfer image unsupported\n",stderr);return 0;
    }
    float priority=1;
    VkDeviceQueueCreateInfo qi={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=family,.queueCount=1,.pQueuePriorities=&priority};
    VkDeviceCreateInfo di={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&qi};
    VK_OK(vkCreateDevice(pd,&di,NULL,&dev));
    VkQueue queue;vkGetDeviceQueue(dev,family,0,&queue);
    if (!create_buffer(dev,&mp,inbytes,VK_BUFFER_USAGE_TRANSFER_SRC_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,&upload) ||
        !create_buffer(dev,&mp,inbytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,&input) ||
        !create_buffer(dev,&mp,outbytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,&readback)) goto cleanup;
    memcpy(upload.map,f->words,(size_t)inbytes);
    memset(readback.map,0x5a,(size_t)outbytes);
    VkMappedMemoryRange up={.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,.memory=upload.mem,.offset=0,.size=VK_WHOLE_SIZE};
    VkMappedMemoryRange down={.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,.memory=readback.mem,.offset=0,.size=VK_WHOLE_SIZE};
    if (!(upload.properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) VK_OK(vkFlushMappedMemoryRanges(dev,1,&up));
    if (!(readback.properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) VK_OK(vkFlushMappedMemoryRanges(dev,1,&down));
    VkImageCreateInfo ii={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,.format=VK_FORMAT_R8G8B8A8_UNORM,
        .extent={f->width,f->height,1},.mipLevels=1,.arrayLayers=1,.samples=VK_SAMPLE_COUNT_1_BIT,.tiling=VK_IMAGE_TILING_OPTIMAL,
        .usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,.sharingMode=VK_SHARING_MODE_EXCLUSIVE,.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED};
    VK_OK(vkCreateImage(dev,&ii,NULL,&image));
    VkMemoryRequirements req;vkGetImageMemoryRequirements(dev,image,&req);
    uint32_t type=memory_type(&mp,req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type==UINT32_MAX) { fputs("vkcompose: storage image has no device-local memory\n",stderr);goto cleanup; }
    VkMemoryDedicatedAllocateInfo dedicated={.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,.image=image};
    VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.pNext=&dedicated,.allocationSize=req.size,.memoryTypeIndex=type};
    VK_OK(vkAllocateMemory(dev,&ai,NULL,&image_mem));VK_OK(vkBindImageMemory(dev,image,image_mem,0));
    VkImageViewCreateInfo vi={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=image,.viewType=VK_IMAGE_VIEW_TYPE_2D,
        .format=VK_FORMAT_R8G8B8A8_UNORM,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    VK_OK(vkCreateImageView(dev,&vi,NULL,&view));
    VkDescriptorSetLayoutBinding bindings[]={{0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL},
        {1,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL}};
    VkDescriptorSetLayoutCreateInfo dli={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=2,.pBindings=bindings};
    VK_OK(vkCreateDescriptorSetLayout(dev,&dli,NULL,&sets));
    VkPipelineLayoutCreateInfo pli={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&sets};
    VK_OK(vkCreatePipelineLayout(dev,&pli,NULL,&pl));
    VkDescriptorPoolSize pcs[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1}};
    VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=2,.pPoolSizes=pcs};
    VK_OK(vkCreateDescriptorPool(dev,&dpi,NULL,&dpool));
    VkDescriptorSet ds;
    VkDescriptorSetAllocateInfo dai={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=dpool,.descriptorSetCount=1,.pSetLayouts=&sets};
    VK_OK(vkAllocateDescriptorSets(dev,&dai,&ds));
    VkDescriptorBufferInfo db={.buffer=input.buffer,.offset=0,.range=inbytes};
    VkDescriptorImageInfo dimg={.imageView=view,.imageLayout=VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[]={
        {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.dstBinding=0,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&db},
        {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.dstBinding=1,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,.pImageInfo=&dimg}};
    vkUpdateDescriptorSets(dev,2,writes,0,NULL);
    VkShaderModuleCreateInfo si={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=sizeof(compose_spv),.pCode=compose_spv};
    VK_OK(vkCreateShaderModule(dev,&si,NULL,&shader));
    VkComputePipelineCreateInfo ci={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=shader,.pName="main"},.layout=pl,.basePipelineIndex=-1};
    VK_OK(vkCreateComputePipelines(dev,VK_NULL_HANDLE,1,&ci,NULL,&pipeline));
    VkCommandPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=family};
    VK_OK(vkCreateCommandPool(dev,&pi,NULL,&pool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo ca={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
    VK_OK(vkAllocateCommandBuffers(dev,&ca,&cb));
    VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_OK(vkBeginCommandBuffer(cb,&begin));
    VkBufferCopy upload_copy={.size=inbytes};
    vkCmdCopyBuffer(cb,upload.buffer,input.buffer,1,&upload_copy);
    VkBufferMemoryBarrier bb={.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_SHADER_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.buffer=input.buffer,.offset=0,.size=inbytes};
    VkImageMemoryBarrier ib={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED,.newLayout=VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT,
        .image=image,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,NULL,1,&bb,0,NULL);
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,NULL,0,NULL,1,&ib);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&ds,0,NULL);
    vkCmdDispatch(cb,(f->width+7)/8,(f->height+7)/8,1);
    ib.oldLayout=VK_IMAGE_LAYOUT_GENERAL;ib.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;ib.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&ib);
    VkBufferImageCopy copy={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={f->width,f->height,1}};
    vkCmdCopyImageToBuffer(cb,image,ib.newLayout,readback.buffer,1,&copy);
    VkMemoryBarrier mb={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&mb,0,NULL,0,NULL);
    VK_OK(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fi={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VK_OK(vkCreateFence(dev,&fi,NULL,&fence));
    VkSubmitInfo submit={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cb};
    VK_OK(vkQueueSubmit(queue,1,&submit,fence));
    VkResult waited=vkWaitForFences(dev,1,&fence,VK_TRUE,UINT64_C(5000000000));
    if (waited!=VK_SUCCESS) { fprintf(stderr,"vkcompose: fence wait failed (%d); abandoning pending work\n",(int)waited);fflush(NULL);_Exit(4); }
    if (!(readback.properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) VK_OK(vkInvalidateMappedMemoryRanges(dev,1,&down));
    if (memcmp(expected,readback.map,(size_t)outbytes)) { fputs("vkcompose: real GPU composite differs from reference (content not logged)\n",stderr);goto cleanup; }
    puts("vkcompose: real GPU window-content compute/copy/fence/readback verified");
    ok=1;
cleanup:
    if (fence) vkDestroyFence(dev,fence,NULL);
    if (pool) vkDestroyCommandPool(dev,pool,NULL);
    if (pipeline) vkDestroyPipeline(dev,pipeline,NULL);
    if (shader) vkDestroyShaderModule(dev,shader,NULL);
    if (dpool) vkDestroyDescriptorPool(dev,dpool,NULL);
    if (pl) vkDestroyPipelineLayout(dev,pl,NULL);
    if (sets) vkDestroyDescriptorSetLayout(dev,sets,NULL);
    if (view) vkDestroyImageView(dev,view,NULL);
    if (image) vkDestroyImage(dev,image,NULL);
    if (image_mem) vkFreeMemory(dev,image_mem,NULL);
    destroy_buffer(dev,&readback);destroy_buffer(dev,&input);destroy_buffer(dev,&upload);
    if (dev) vkDestroyDevice(dev,NULL);
    return ok;
}

static int gpu(const struct vc_snapshot *f,const uint8_t *expected) {
    int ok=0;
    VkInstance inst=VK_NULL_HANDLE;VkPhysicalDevice *devices=NULL, selected=VK_NULL_HANDLE;
    PFN_vkEnumerateInstanceVersion getver=(PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(VK_NULL_HANDLE,"vkEnumerateInstanceVersion");
    uint32_t version=0;
    if (!getver) { fputs("vkcompose: Vulkan loader missing version query\n",stderr);goto cleanup; }
    VK_OK(getver(&version));if (version<VK_API_VERSION_1_2) goto cleanup;
    VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="Nekotia window compositor test",.apiVersion=VK_API_VERSION_1_2};
    VkInstanceCreateInfo init={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
    VK_OK(vkCreateInstance(&init,NULL,&inst));
    uint32_t count=0;VK_OK(vkEnumeratePhysicalDevices(inst,&count,NULL));
    if (!count||count>256) { fputs("vkcompose: no valid physical GPU list\n",stderr);goto cleanup; }
    devices=calloc(count,sizeof(*devices));if(!devices) goto cleanup;
    VK_OK(vkEnumeratePhysicalDevices(inst,&count,devices));
    for (uint32_t i=0;i<count;++i) {
        VkPhysicalDeviceProperties props;vkGetPhysicalDeviceProperties(devices[i],&props);
        if(props.vendorID!=0x10de||props.deviceID!=0x2504||props.deviceType!=VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU||props.apiVersion<VK_API_VERSION_1_2) continue;
        VkPhysicalDeviceDriverProperties driver={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,.pNext=&driver};
        vkGetPhysicalDeviceProperties2(devices[i],&p);
        if(driver.driverID!=VK_DRIVER_ID_NVIDIA_PROPRIETARY) continue;
        if(selected) { fputs("vkcompose: ambiguous matching NVIDIA devices\n",stderr);goto cleanup; }
        selected=devices[i];
    }
    if(!selected) { fputs("vkcompose: no actual 10de:2504 proprietary NVIDIA GPU; no fallback\n",stderr);goto cleanup; }
    uint32_t n=0;vkGetPhysicalDeviceQueueFamilyProperties(selected,&n,NULL);
    if (!n||n>256) goto cleanup;
    VkQueueFamilyProperties *q=calloc(n,sizeof(*q));if(!q) goto cleanup;
    vkGetPhysicalDeviceQueueFamilyProperties(selected,&n,q);
    uint32_t idx=0;while(idx<n && (!(q[idx].queueFlags&VK_QUEUE_COMPUTE_BIT)||!q[idx].queueCount))++idx;
    free(q);if(idx==n) { fputs("vkcompose: no compute queue\n",stderr);goto cleanup; }
    puts("vkcompose: genuine NVIDIA 10de:2504 compute queue selected");
    ok=compose(selected,idx,f,expected);
cleanup:
    free(devices);if(inst)vkDestroyInstance(inst,NULL);return ok;
}

int main(int argc,char **argv) {
    int ipc=argc==2&&!strcmp(argv[1],"--ipc-only");
    if(argc!=1&&!ipc) return 2;
    setvbuf(stdout,NULL,_IONBF,0);
    struct stat st;
    if(fstat(STDIN_FILENO,&st)<0||!S_ISCHR(st.st_mode)||st.st_size<4096||st.st_size>VC_MAX_BYTES||(st.st_size&4095)) {
        fputs("vkcompose: expected bounded native shared Device fd0\n",stderr);return 1;
    }
    size_t size=(size_t)st.st_size;
    void *map=mmap(NULL,size,PROT_READ,MAP_SHARED,STDIN_FILENO,0);
    if(map==MAP_FAILED) { perror("vkcompose: native shared-memory mmap");return 1; }
    struct vc_snapshot frame;struct vc_stats stats;
    uint8_t expected[VC_MAX_EXTENT*VC_MAX_EXTENT*4];
    int ok=vc_parse(map,size,&frame)&&vc_reference(&frame,expected,&stats);
    if(ok&&ipc)ok=vc_fixture_contents(&frame);
    if(!ok)fputs("vkcompose: invalid snapshot or insufficient distinct visible overlap\n",stderr);
    else {
        printf("vkcompose: %s native surfaces layers=%u overlap=%u pixels=%u\n",ipc?"IPC-only verified":"snapshot validated",stats.visible_layers,stats.overlap,stats.pixels);
        if(!ipc)ok=gpu(&frame,expected);
    }
    munmap(map,size);return ok?0:1;
}
