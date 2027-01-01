/* glide_vk.c - headless Vulkan 1.0 render backend for the Glide shim.
 *
 * Keeps two RGBA8 images as front/back targets, records draws into a
 * persistent host-visible vertex buffer, flushes at LFB lock/unlock/swap, and
 * copies images to/from host staging memory.  libvulkan is loaded at run time
 * (libvulkan.so.1), so machines without a Vulkan driver fall back cleanly.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glide_backend.h"

#if !defined(_WIN32) && defined(__has_include)
#if __has_include(<vulkan/vulkan.h>) && __has_include(<dlfcn.h>)
#define GLIDE_HAVE_VULKAN 1
#endif
#endif

#ifndef GLIDE_HAVE_VULKAN

int glide_backend_vk_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    (void)b; (void)w; (void)h;
    if (err) snprintf(err, errlen, "Vulkan not available in this build");
    return -1;
}

#else

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include "glide_vk_spv.h"

/* ---- dynamic entry points ------------------------------------------------- */
#define VK_GLOBAL(X) X(vkCreateInstance)
#define VK_INSTANCE(X) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkQueueWaitIdle) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkFreeCommandBuffers) X(vkResetCommandBuffer) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) \
    X(vkWaitForFences) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) \
    X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) \
    X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) \
    X(vkDestroySampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateRenderPass) \
    X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCmdPipelineBarrier) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdBindVertexBuffers) \
    X(vkCmdDraw) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
    X(vkCmdClearColorImage) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) \
    X(vkUnmapMemory)
#define DECL(f) static PFN_##f f;
VK_GLOBAL(DECL) VK_INSTANCE(DECL)
static PFN_vkGetInstanceProcAddr gipa;

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    int w, h;
} vkimg_t;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    VkDeviceSize size;
} vkbuf_t;

typedef struct {
    uint32_t id;
    int used, w, h, has_alpha;
    vkimg_t img;
    VkDescriptorSet sets[8];
} vktex_t;

typedef struct {
    int valid;
    int srgb, drgb, sa, da;
    VkPipeline pipe;
} vkpipe_t;

#define VK_TEX_HASH 32768
typedef struct {
    int w, h;
    void *lib;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue q;
    uint32_t qfam;
    VkPhysicalDeviceMemoryProperties memp;
    VkCommandPool cpool;
    VkCommandBuffer cmd;
    VkFence fence;
    int recording, pass_active, pass_target;
    VkImage target_img[2];
    VkDeviceMemory target_mem[2];
    VkImageView target_view[2];
    VkFramebuffer fb[2];
    VkRenderPass rpass;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkDescriptorPool dpool;
    VkShaderModule vs, fs;
    VkSampler samplers[8];
    VkFormat fmt;
    vkpipe_t pipes[64];
    int npipes;
    vkbuf_t vbo;
    uint32_t vbo_cap, vbo_off;
    vkbuf_t xfer;
    vkimg_t white;
    VkDescriptorSet white_sets[8];
    vktex_t *tex;
    int ntex, captex;
    int texmap[VK_TEX_HASH];
    uint8_t *conv;
    size_t conv_cap;
} vk_priv_t;

typedef struct {
    float x, y, r, g, b, a, sow, tow, oow;
} vkvert_t;

typedef struct {
    float const_c[4];
    float chroma[4];
    float uvscale[2];
    float view[2];
    int32_t has_tex, chroma_on, tex_alpha;
    int32_t cfn, cfac, cloc, coth, cinv;
    int32_t afn, afac, aloc, aoth, ainv;
} vk_pc_t;

#define VK_CHECK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
    fprintf(stderr, "[glide/vk] %s failed (%d) at line %d\n", #x, (int)_r, __LINE__); return -1; } } while (0)

static uint32_t vk_tex_hash(uint32_t id) {
    id ^= id >> 16; id *= 0x7feb352du; id ^= id >> 15; id *= 0x846ca68bu; id ^= id >> 16;
    return id & (VK_TEX_HASH - 1);
}
static int vktex_find(vk_priv_t *p, uint32_t id) {
    uint32_t h = vk_tex_hash(id);
    for (int i = 0; i < VK_TEX_HASH; i++) {
        int v = p->texmap[(h + (uint32_t)i) & (VK_TEX_HASH - 1)];
        if (!v) return -1;
        if (p->tex[v - 1].id == id && p->tex[v - 1].used) return v - 1;
    }
    return -1;
}
static int vktex_slot(vk_priv_t *p, uint32_t id) {
    uint32_t h = vk_tex_hash(id);
    for (int i = 0; i < VK_TEX_HASH; i++) {
        int slot = (int)((h + (uint32_t)i) & (VK_TEX_HASH - 1));
        int v = p->texmap[slot];
        if (!v || !p->tex[v - 1].used || p->tex[v - 1].id == id) return slot;
    }
    return -1;
}

static uint32_t mem_type(vk_priv_t *p, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < p->memp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (p->memp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static int create_buffer(vk_priv_t *p, VkDeviceSize size, VkBufferUsageFlags usage,
                         VkMemoryPropertyFlags flags, vkbuf_t *out) {
    memset(out, 0, sizeof *out);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = size, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(vkCreateBuffer(p->dev, &bi, NULL, &out->buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(p->dev, out->buf, &mr);
    uint32_t mt = UINT32_MAX;
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        mt = mem_type(p, mr.memoryTypeBits, flags | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (mt == UINT32_MAX) mt = mem_type(p, mr.memoryTypeBits, flags);
    if (mt == UINT32_MAX) { fprintf(stderr, "[glide/vk] no memory type for buffer\n"); return -1; }
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = mt };
    VK_CHECK(vkAllocateMemory(p->dev, &ai, NULL, &out->mem));
    VK_CHECK(vkBindBufferMemory(p->dev, out->buf, out->mem, 0));
    out->size = size;
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        VK_CHECK(vkMapMemory(p->dev, out->mem, 0, size, 0, &out->map));
    }
    return 0;
}

static void destroy_buffer(vk_priv_t *p, vkbuf_t *b) {
    if (b->map && b->mem) vkUnmapMemory(p->dev, b->mem);
    if (b->buf) vkDestroyBuffer(p->dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(p->dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int vk_oneshot_begin(vk_priv_t *p) {
    vkResetCommandBuffer(p->cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(vkBeginCommandBuffer(p->cmd, &bi));
    return 0;
}
static int vk_oneshot_end(vk_priv_t *p) {
    VK_CHECK(vkEndCommandBuffer(p->cmd));
    VkFence f = p->fence;
    VK_CHECK(vkResetFences(p->dev, 1, &f));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                        .pCommandBuffers = &p->cmd };
    VK_CHECK(vkQueueSubmit(p->q, 1, &si, f));
    VK_CHECK(vkWaitForFences(p->dev, 1, &f, VK_TRUE, UINT64_MAX));
    return 0;
}

static int create_image(vk_priv_t *p, int w, int h, VkImageUsageFlags usage, vkimg_t *out) {
    memset(out, 0, sizeof *out);
    out->w = w; out->h = h;
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                             .imageType = VK_IMAGE_TYPE_2D, .format = p->fmt,
                             .extent = { (uint32_t)w, (uint32_t)h, 1 },
                             .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VK_CHECK(vkCreateImage(p->dev, &ii, NULL, &out->img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(p->dev, out->img, &mr);
    uint32_t mt = mem_type(p, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) mt = mem_type(p, mr.memoryTypeBits, 0);
    if (mt == UINT32_MAX) { fprintf(stderr, "[glide/vk] no memory type for image\n"); return -1; }
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = mr.size, .memoryTypeIndex = mt };
    VK_CHECK(vkAllocateMemory(p->dev, &ai, NULL, &out->mem));
    VK_CHECK(vkBindImageMemory(p->dev, out->img, out->mem, 0));
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                 .image = out->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = p->fmt,
                                 .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VK_CHECK(vkCreateImageView(p->dev, &vi, NULL, &out->view));
    /* Transition UNDEFINED -> GENERAL once. */
    if (vk_oneshot_begin(p) != 0) return -1;
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = out->img,
                               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(p->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
    return vk_oneshot_end(p);
}
static void destroy_image(vk_priv_t *p, vkimg_t *i) {
    if (i->view) vkDestroyImageView(p->dev, i->view, NULL);
    if (i->img) vkDestroyImage(p->dev, i->img, NULL);
    if (i->mem) vkFreeMemory(p->dev, i->mem, NULL);
    memset(i, 0, sizeof *i);
}

static void img_barrier(vk_priv_t *p, VkImage img, VkImageLayout oldl, VkImageLayout newl,
                        VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                        VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .srcAccessMask = srcAccess, .dstAccessMask = dstAccess,
                               .oldLayout = oldl, .newLayout = newl,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img,
                               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(p->cmd, srcStage, dstStage, 0, 0, NULL, 0, NULL, 1, &b);
}

static int copy_to_image(vk_priv_t *p, vkimg_t *dst, const uint8_t *rgba, int w, int h) {
    if (p->recording) {
        /* caller already flushed; leave this as a hard guard */
    }
    vkbuf_t stg;
    if (create_buffer(p, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &stg) != 0)
        return -1;
    memcpy(stg.map, rgba, (size_t)w * h * 4);
    if (vk_oneshot_begin(p) != 0) { destroy_buffer(p, &stg); return -1; }
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
    vkCmdPipelineBarrier(p->cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    img_barrier(p, dst->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy r = { .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
                            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                            .imageOffset = { 0, 0, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyBufferToImage(p->cmd, stg.buf, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    img_barrier(p, dst->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    int rc = vk_oneshot_end(p);
    destroy_buffer(p, &stg);
    return rc;
}

static int create_sampler(vk_priv_t *p, int linear, int clamp_s, int clamp_t, VkSampler *out) {
    VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                               .magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                               .minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                               .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                               .addressModeU = clamp_s ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT,
                               .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                               .addressModeV = clamp_t ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT,
                               .anisotropyEnable = VK_FALSE, .compareEnable = VK_FALSE,
                               .borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK,
                               .unnormalizedCoordinates = VK_FALSE };
    VK_CHECK(vkCreateSampler(p->dev, &si, NULL, out));
    return 0;
}

static int update_desc(vk_priv_t *p, VkDescriptorSet set, VkImageView view, VkSampler smp) {
    VkDescriptorImageInfo ii = { .sampler = smp, .imageView = view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = set, .dstBinding = 0, .dstArrayElement = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    vkUpdateDescriptorSets(p->dev, 1, &w, 0, NULL);
    return 0;
}
static VkDescriptorSet alloc_desc(vk_priv_t *p) {
    VkDescriptorSetLayout layouts[1] = { p->dsl };
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                       .descriptorPool = p->dpool, .descriptorSetCount = 1,
                                       .pSetLayouts = layouts };
    VkDescriptorSet s = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(p->dev, &ai, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    return s;
}
static VkDescriptorSet tex_set(vk_priv_t *p, vktex_t *t, int combo) {
    if (!t || !t->used) return VK_NULL_HANDLE;
    if (!t->sets[combo]) {
        t->sets[combo] = alloc_desc(p);
        if (t->sets[combo]) update_desc(p, t->sets[combo], t->img.view, p->samplers[combo]);
    }
    return t->sets[combo];
}
static VkDescriptorSet white_set(vk_priv_t *p, int combo) {
    if (!p->white_sets[combo]) {
        p->white_sets[combo] = alloc_desc(p);
        if (p->white_sets[combo]) update_desc(p, p->white_sets[combo], p->white.view, p->samplers[combo]);
    }
    return p->white_sets[combo];
}

static VkBlendFactor vk_blend_factor(int f, int is_src) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 2: return is_src ? VK_BLEND_FACTOR_DST_COLOR : VK_BLEND_FACTOR_SRC_COLOR;
    case 3: return VK_BLEND_FACTOR_DST_ALPHA;
    case 4: return VK_BLEND_FACTOR_ONE;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 6: return is_src ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0f: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return VK_BLEND_FACTOR_ZERO;
    }
}

static VkPipeline get_pipeline(vk_priv_t *p, const glide_batch_state_t *st) {
    for (int i = 0; i < p->npipes; i++) {
        vkpipe_t *q = &p->pipes[i];
        if (q->valid && q->srgb == st->blend_src_rgb && q->drgb == st->blend_dst_rgb &&
            q->sa == st->blend_src_a && q->da == st->blend_dst_a) return q->pipe;
    }
    if (p->npipes >= 64) return p->pipes[0].pipe;
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = p->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = p->fs, .pName = "main" }
    };
    VkVertexInputBindingDescription vb = { .binding = 0, .stride = sizeof(vkvert_t),
                                           .inputRate = VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { .location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0 },
        { .location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 8 },
        { .location = 2, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 24 }
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, (float)p->w, (float)p->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { (uint32_t)p->w, (uint32_t)p->h } };
    VkPipelineViewportStateCreateInfo vs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cb = { 0 };
    cb.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cb.blendEnable = !(st->blend_src_rgb == 4 && st->blend_dst_rgb == 0);
    cb.srcColorBlendFactor = vk_blend_factor(st->blend_src_rgb, 1);
    cb.dstColorBlendFactor = vk_blend_factor(st->blend_dst_rgb, 0);
    cb.colorBlendOp = VK_BLEND_OP_ADD;
    cb.srcAlphaBlendFactor = vk_blend_factor(st->blend_src_a, 1);
    cb.dstAlphaBlendFactor = vk_blend_factor(st->blend_dst_a, 0);
    cb.alphaBlendOp = VK_BLEND_OP_ADD;
    VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cb };
    VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vs, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = p->pl,
        .renderPass = p->rpass, .subpass = 0 };
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(p->dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    int idx = p->npipes++;
    p->pipes[idx].valid = 1;
    p->pipes[idx].srgb = st->blend_src_rgb; p->pipes[idx].drgb = st->blend_dst_rgb;
    p->pipes[idx].sa = st->blend_src_a; p->pipes[idx].da = st->blend_dst_a;
    p->pipes[idx].pipe = pipe;
    return pipe;
}

static int vk_begin_recording(vk_priv_t *p) {
    vkResetCommandBuffer(p->cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(vkBeginCommandBuffer(p->cmd, &bi));
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT };
    vkCmdPipelineBarrier(p->cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    p->recording = 1;
    p->pass_active = 0;
    p->vbo_off = 0;
    return 0;
}

static int vk_flush(vk_priv_t *p) {
    if (!p->recording) return 0;
    if (p->pass_active) { vkCmdEndRenderPass(p->cmd); p->pass_active = 0; }
    VK_CHECK(vkEndCommandBuffer(p->cmd));
    VkFence f = p->fence;
    VK_CHECK(vkResetFences(p->dev, 1, &f));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                        .pCommandBuffers = &p->cmd };
    VK_CHECK(vkQueueSubmit(p->q, 1, &si, f));
    VK_CHECK(vkWaitForFences(p->dev, 1, &f, VK_TRUE, UINT64_MAX));
    p->recording = 0;
    p->vbo_off = 0;
    return 0;
}

static int vk_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    vk_priv_t *p = (vk_priv_t *)calloc(1, sizeof *p);
    if (!p) { if (err) snprintf(err, errlen, "Vulkan: out of memory"); return -1; }
    b->priv = p;
    p->w = w; p->h = h; p->fmt = VK_FORMAT_R8G8B8A8_UNORM;
    void *lib = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) { if (err) snprintf(err, errlen, "cannot open libvulkan"); return -1; }
    p->lib = lib;
#define LOAD_G(x) do { *(void **)&x = dlsym(lib, #x); if (!x) { if (err) snprintf(err, errlen, "missing %s", #x); return -1; } } while (0)
    LOAD_G(vkCreateInstance);
    *(void **)&gipa = dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) { if (err) snprintf(err, errlen, "missing vkGetInstanceProcAddr"); return -1; }
#undef LOAD_G
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "i76-recomp", .applicationVersion = 1,
                              .pEngineName = "glide-host", .engineVersion = 1,
                              .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &app };
    if (vkCreateInstance(&ici, NULL, &p->inst) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkCreateInstance failed"); return -1; }
#define LOAD_I(x) do { *(void **)&x = gipa(p->inst, #x); if (!x) { if (err) snprintf(err, errlen, "missing %s", #x); return -1; } } while (0)
    LOAD_I(vkDestroyInstance); LOAD_I(vkEnumeratePhysicalDevices); LOAD_I(vkGetPhysicalDeviceProperties);
    LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties); LOAD_I(vkGetPhysicalDeviceMemoryProperties);
    LOAD_I(vkCreateDevice); LOAD_I(vkGetDeviceProcAddr);
#undef LOAD_I
    uint32_t npd = 0;
    if (vkEnumeratePhysicalDevices(p->inst, &npd, NULL) != VK_SUCCESS || !npd) {
        if (err) snprintf(err, errlen, "no Vulkan physical devices");
        return -1;
    }
    VkPhysicalDevice *pds = (VkPhysicalDevice *)calloc(npd, sizeof *pds);
    vkEnumeratePhysicalDevices(p->inst, &npd, pds);
    int chosen = -1; uint32_t chosen_fam = UINT32_MAX;
    for (uint32_t i = 0; i < npd; i++) {
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, NULL);
        VkQueueFamilyProperties *qfp = (VkQueueFamilyProperties *)calloc(nq, sizeof *qfp);
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qfp);
        for (uint32_t j = 0; j < nq; j++) if (qfp[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) { chosen = (int)i; chosen_fam = j; break; }
        free(qfp);
        if (chosen >= 0) break;
    }
    if (chosen < 0) { free(pds); if (err) snprintf(err, errlen, "no Vulkan graphics queue"); return -1; }
    p->pd = pds[chosen];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(p->pd, &props);
    p->qfam = chosen_fam;
    free(pds);
    vkGetPhysicalDeviceMemoryProperties(p->pd, &p->memp);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = p->qfam, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
    if (vkCreateDevice(p->pd, &dci, NULL, &p->dev) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkCreateDevice failed"); return -1; }
#define LOAD_D(x) do { *(void **)&x = vkGetDeviceProcAddr(p->dev, #x); if (!x) { if (err) snprintf(err, errlen, "missing device %s", #x); return -1; } } while (0)
    LOAD_D(vkDestroyDevice); LOAD_D(vkGetDeviceQueue); LOAD_D(vkQueueSubmit); LOAD_D(vkQueueWaitIdle);
    LOAD_D(vkCreateCommandPool); LOAD_D(vkDestroyCommandPool); LOAD_D(vkAllocateCommandBuffers);
    LOAD_D(vkFreeCommandBuffers); LOAD_D(vkResetCommandBuffer); LOAD_D(vkBeginCommandBuffer);
    LOAD_D(vkEndCommandBuffer); LOAD_D(vkCreateFence); LOAD_D(vkDestroyFence); LOAD_D(vkResetFences);
    LOAD_D(vkWaitForFences); LOAD_D(vkCreateBuffer); LOAD_D(vkDestroyBuffer); LOAD_D(vkGetBufferMemoryRequirements);
    LOAD_D(vkBindBufferMemory); LOAD_D(vkCreateImage); LOAD_D(vkDestroyImage); LOAD_D(vkGetImageMemoryRequirements);
    LOAD_D(vkBindImageMemory); LOAD_D(vkCreateImageView); LOAD_D(vkDestroyImageView); LOAD_D(vkCreateSampler);
    LOAD_D(vkDestroySampler); LOAD_D(vkCreateShaderModule); LOAD_D(vkDestroyShaderModule);
    LOAD_D(vkCreateDescriptorSetLayout); LOAD_D(vkDestroyDescriptorSetLayout); LOAD_D(vkCreatePipelineLayout);
    LOAD_D(vkDestroyPipelineLayout); LOAD_D(vkCreateDescriptorPool); LOAD_D(vkDestroyDescriptorPool);
    LOAD_D(vkAllocateDescriptorSets); LOAD_D(vkUpdateDescriptorSets); LOAD_D(vkCreateRenderPass);
    LOAD_D(vkDestroyRenderPass); LOAD_D(vkCreateFramebuffer); LOAD_D(vkDestroyFramebuffer);
    LOAD_D(vkCreateGraphicsPipelines); LOAD_D(vkDestroyPipeline); LOAD_D(vkCmdPipelineBarrier);
    LOAD_D(vkCmdBeginRenderPass); LOAD_D(vkCmdEndRenderPass); LOAD_D(vkCmdBindPipeline);
    LOAD_D(vkCmdBindDescriptorSets); LOAD_D(vkCmdPushConstants); LOAD_D(vkCmdBindVertexBuffers);
    LOAD_D(vkCmdDraw); LOAD_D(vkCmdCopyBufferToImage); LOAD_D(vkCmdCopyImageToBuffer);
    LOAD_D(vkCmdClearColorImage); LOAD_D(vkAllocateMemory); LOAD_D(vkFreeMemory);
    LOAD_D(vkMapMemory); LOAD_D(vkUnmapMemory);
#undef LOAD_D
    vkGetDeviceQueue(p->dev, p->qfam, 0, &p->q);
    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                     .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                     .queueFamilyIndex = p->qfam };
    if (vkCreateCommandPool(p->dev, &cpci, NULL, &p->cpool) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkCreateCommandPool failed"); return -1; }
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                         .commandPool = p->cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                         .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(p->dev, &cbai, &p->cmd) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkAllocateCommandBuffers failed"); return -1; }
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkCreateFence(p->dev, &fci, NULL, &p->fence) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkCreateFence failed"); return -1; }

    p->vbo_cap = 1u << 18;
    if (create_buffer(p, (VkDeviceSize)p->vbo_cap * sizeof(vkvert_t),
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &p->vbo) != 0) {
        if (err) snprintf(err, errlen, "Vulkan vertex buffer allocation failed");
        return -1;
    }

    /* Render pass (single colour attachment, GENERAL -> GENERAL). */
    VkAttachmentDescription att = { .format = p->fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference aref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &aref };
    VkSubpassDependency dep = { .srcSubpass = 0, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
    VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sd,
        .dependencyCount = 1, .pDependencies = &dep };
    if (vkCreateRenderPass(p->dev, &rpci, NULL, &p->rpass) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkCreateRenderPass failed"); return -1; }

    for (int i = 0; i < 2; i++) {
        vkimg_t t;
        if (create_image(p, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT, &t) != 0) {
            if (err) snprintf(err, errlen, "Vulkan target image failed");
            return -1;
        }
        p->target_img[i] = t.img; p->target_mem[i] = t.mem; p->target_view[i] = t.view;
        VkFramebufferCreateInfo fbci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = p->rpass, .attachmentCount = 1, .pAttachments = &p->target_view[i],
            .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1 };
        if (vkCreateFramebuffer(p->dev, &fbci, NULL, &p->fb[i]) != VK_SUCCESS) { if (err) snprintf(err, errlen, "vkCreateFramebuffer failed"); return -1; }
    }

    VkDescriptorSetLayoutBinding db = { .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &db };
    if (vkCreateDescriptorSetLayout(p->dev, &dslci, NULL, &p->dsl) != VK_SUCCESS) { if (err) snprintf(err, errlen, "Vulkan descriptor layout failed"); return -1; }
    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                .offset = 0, .size = sizeof(vk_pc_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &p->dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (vkCreatePipelineLayout(p->dev, &plci, NULL, &p->pl) != VK_SUCCESS) { if (err) snprintf(err, errlen, "Vulkan pipeline layout failed"); return -1; }
    VkDescriptorPoolSize ps = { .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 8192 };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 8192, .poolSizeCount = 1, .pPoolSizes = &ps };
    if (vkCreateDescriptorPool(p->dev, &dpci, NULL, &p->dpool) != VK_SUCCESS) { if (err) snprintf(err, errlen, "Vulkan descriptor pool failed"); return -1; }

    VkShaderModuleCreateInfo smvs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(glide_vs_spv), .pCode = glide_vs_spv };
    VkShaderModuleCreateInfo smfs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(glide_fs_spv), .pCode = glide_fs_spv };
    if (vkCreateShaderModule(p->dev, &smvs, NULL, &p->vs) != VK_SUCCESS ||
        vkCreateShaderModule(p->dev, &smfs, NULL, &p->fs) != VK_SUCCESS) {
        if (err) snprintf(err, errlen, "Vulkan shader module failed");
        return -1;
    }
    for (int i = 0; i < 8; i++) {
        int linear = i & 1, cs = (i >> 1) & 1, ct = (i >> 2) & 1;
        if (create_sampler(p, linear, cs, ct, &p->samplers[i]) != 0) { if (err) snprintf(err, errlen, "Vulkan sampler failed"); return -1; }
    }
    uint8_t white[4] = { 255, 255, 255, 255 };
    if (create_image(p, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &p->white) != 0 ||
        copy_to_image(p, &p->white, white, 1, 1) != 0) { if (err) snprintf(err, errlen, "Vulkan white texture failed"); return -1; }

    /* Clear targets to black. */
    for (int i = 0; i < 2; i++) {
        if (vk_oneshot_begin(p) != 0) return -1;
        VkClearColorValue cc = { .float32 = { 0, 0, 0, 1 } };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(p->cmd, p->target_img[i], VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &r);
        if (vk_oneshot_end(p) != 0) return -1;
    }
    fprintf(stderr, "[glide/vk] %s (%s)\n", props.deviceName,
            props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? "discrete" :
            props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated" : "other");
    return 0;
}

static void vk_shutdown(glide_backend_t *b) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    if (!p) return;
    if (p->dev) vkQueueWaitIdle(p->q);
    for (int i = 0; i < p->ntex; i++) {
        if (p->tex[i].used) destroy_image(p, &p->tex[i].img);
    }
    free(p->tex); free(p->conv);
    destroy_image(p, &p->white);
    destroy_buffer(p, &p->vbo); destroy_buffer(p, &p->xfer);
    if (p->dev) {
        for (int i = 0; i < p->npipes; i++) if (p->pipes[i].valid && p->pipes[i].pipe) vkDestroyPipeline(p->dev, p->pipes[i].pipe, NULL);
        for (int i = 0; i < 8; i++) if (p->samplers[i]) vkDestroySampler(p->dev, p->samplers[i], NULL);
        if (p->vs) vkDestroyShaderModule(p->dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(p->dev, p->fs, NULL);
        if (p->dpool) vkDestroyDescriptorPool(p->dev, p->dpool, NULL);
        if (p->pl) vkDestroyPipelineLayout(p->dev, p->pl, NULL);
        if (p->dsl) vkDestroyDescriptorSetLayout(p->dev, p->dsl, NULL);
        if (p->rpass) vkDestroyRenderPass(p->dev, p->rpass, NULL);
        for (int i = 0; i < 2; i++) {
            if (p->fb[i]) vkDestroyFramebuffer(p->dev, p->fb[i], NULL);
            if (p->target_view[i]) vkDestroyImageView(p->dev, p->target_view[i], NULL);
            if (p->target_img[i]) vkDestroyImage(p->dev, p->target_img[i], NULL);
            if (p->target_mem[i]) vkFreeMemory(p->dev, p->target_mem[i], NULL);
        }
        if (p->fence) vkDestroyFence(p->dev, p->fence, NULL);
        if (p->cpool) vkDestroyCommandPool(p->dev, p->cpool, NULL);
        vkDestroyDevice(p->dev, NULL);
    }
    if (p->inst) vkDestroyInstance(p->inst, NULL);
    if (p->lib) dlclose(p->lib);
    free(p);
    b->priv = NULL;
}

static int vk_upload_texture(glide_backend_t *b, uint32_t id, int w, int h, int has_alpha,
                             const uint8_t *rgba) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    if (vk_flush(p) != 0) return 0;
    int idx = vktex_find(p, id), slot = -1;
    if (idx < 0) {
        slot = vktex_slot(p, id);
        if (slot < 0) return 0;
        if (p->ntex >= p->captex) {
            int nc = p->captex ? p->captex * 2 : 64;
            vktex_t *nt = (vktex_t *)realloc(p->tex, (size_t)nc * sizeof *nt);
            if (!nt) return 0;
            p->tex = nt; p->captex = nc;
        }
        idx = p->ntex++;
        memset(&p->tex[idx], 0, sizeof p->tex[idx]);
        p->tex[idx].id = id;
        p->texmap[slot] = idx + 1;
    }
    vktex_t *t = &p->tex[idx];
    if (!t->used || t->w != w || t->h != h) {
        if (t->used) destroy_image(p, &t->img);
        if (create_image(p, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &t->img) != 0)
            return 0;
        for (int i = 0; i < 8; i++)
            if (t->sets[i]) update_desc(p, t->sets[i], t->img.view, p->samplers[i]);
        t->w = w; t->h = h; t->has_alpha = has_alpha;
    }
    t->used = 1;
    t->has_alpha = has_alpha;
    return copy_to_image(p, &t->img, rgba, w, h) == 0;
}

static void vk_draw_triangles(glide_backend_t *b, const glide_batch_state_t *st,
                              const glide_vertex_t *v, int ntris) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    if (ntris <= 0) return;
    int nverts = ntris * 3;
    if (!p->recording || p->vbo_off + (uint32_t)nverts > p->vbo_cap) {
        if (p->recording) vk_flush(p);
        if (p->vbo_off + (uint32_t)nverts > p->vbo_cap) {
            /* grow once */
            vkbuf_t nb;
            uint32_t want = p->vbo_cap;
            while (want < (uint32_t)nverts) want *= 2;
            if (create_buffer(p, (VkDeviceSize)want * sizeof(vkvert_t), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &nb) != 0) return;
            destroy_buffer(p, &p->vbo);
            p->vbo = nb; p->vbo_cap = want;
        }
        if (vk_begin_recording(p) != 0) return;
    }
    int target = st->target == 0 ? 0 : 1;
    if (!p->pass_active || p->pass_target != target) {
        if (p->pass_active) { vkCmdEndRenderPass(p->cmd); p->pass_active = 0; }
        VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = p->rpass, .framebuffer = p->fb[target],
            .renderArea = { { 0, 0 }, { (uint32_t)p->w, (uint32_t)p->h } } };
        vkCmdBeginRenderPass(p->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        p->pass_active = 1; p->pass_target = target;
    }
    VkPipeline pipe = get_pipeline(p, st);
    if (!pipe) return;
    int combo = (st->filter_linear ? 1 : 0) | (st->clamp_s ? 2 : 0) | (st->clamp_t ? 4 : 0);
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (st->has_texture) {
        int idx = vktex_find(p, st->tex_id);
        if (idx >= 0 && p->tex[idx].used) ds = tex_set(p, &p->tex[idx], combo);
    }
    if (!ds) ds = white_set(p, combo);
    if (!ds) return;
    vk_pc_t pc;
    memset(&pc, 0, sizeof pc);
    pc.const_c[0] = st->const_r; pc.const_c[1] = st->const_g; pc.const_c[2] = st->const_b; pc.const_c[3] = st->const_a;
    pc.chroma[0] = st->chroma_r; pc.chroma[1] = st->chroma_g; pc.chroma[2] = st->chroma_b; pc.chroma[3] = 1.0f;
    pc.uvscale[0] = st->u_scale; pc.uvscale[1] = st->v_scale;
    pc.view[0] = 2.0f / (float)p->w; pc.view[1] = 2.0f / (float)p->h;
    pc.has_tex = 0;
    if (st->has_texture) {
        int idx = vktex_find(p, st->tex_id);
        pc.has_tex = (idx >= 0 && p->tex[idx].used) ? 1 : 0;
    }
    pc.chroma_on = st->chroma_enable;
    pc.tex_alpha = st->tex_has_alpha;
    pc.cfn = st->combine_rgb_fn; pc.cfac = st->combine_rgb_fac; pc.cloc = st->combine_rgb_local;
    pc.coth = st->combine_rgb_other; pc.cinv = st->combine_rgb_invert;
    pc.afn = st->combine_a_fn; pc.afac = st->combine_a_fac; pc.aloc = st->combine_a_local;
    pc.aoth = st->combine_a_other; pc.ainv = st->combine_a_invert;
    uint32_t off = p->vbo_off;
    memcpy((uint8_t *)p->vbo.map + (size_t)off * sizeof(vkvert_t), v, (size_t)nverts * sizeof(vkvert_t));
    p->vbo_off += (uint32_t)nverts;
    vkCmdBindPipeline(p->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(p->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pl, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(p->cmd, p->pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof pc, &pc);
    VkDeviceSize voff = (VkDeviceSize)off * sizeof(vkvert_t);
    vkCmdBindVertexBuffers(p->cmd, 0, 1, &p->vbo.buf, &voff);
    vkCmdDraw(p->cmd, (uint32_t)nverts, 1, 0, 0);
}

static void vk_clear(glide_backend_t *b, int target, float r, float g, float bl, float a) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    if (target < 0 || target > 1) return;
    if (vk_flush(p) != 0) return;
    if (vk_oneshot_begin(p) != 0) return;
    img_barrier(p, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue cc = { .float32 = { r, g, bl, a } };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(p->cmd, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &range);
    img_barrier(p, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT);
    vk_oneshot_end(p);
}

static int vk_read_target(glide_backend_t *b, int target, uint16_t *dst, int w, int h) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    if (vk_flush(p) != 0) return 0;
    VkDeviceSize need = (VkDeviceSize)w * h * 4;
    if (p->xfer.size < need) {
        destroy_buffer(p, &p->xfer);
        if (create_buffer(p, need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &p->xfer) != 0)
            return 0;
    }
    if (vk_oneshot_begin(p) != 0) return 0;
    img_barrier(p, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy r = { .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyImageToBuffer(p->cmd, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, p->xfer.buf, 1, &r);
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(p->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    img_barrier(p, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (vk_oneshot_end(p) != 0) return 0;
    const uint8_t *src = (const uint8_t *)p->xfer.map;
    for (int y = 0; y < h; y++) {
        const uint8_t *s = src + (size_t)y * w * 4;
        uint16_t *d = dst + (size_t)y * w;
        for (int x = 0; x < w; x++) d[x] = glide_rgb888_to_565(s[x * 4], s[x * 4 + 1], s[x * 4 + 2]);
    }
    return 1;
}

static int vk_upload_target(glide_backend_t *b, int target, const uint16_t *src, int w, int h) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    if (vk_flush(p) != 0) return 0;
    size_t need = (size_t)w * h * 4;
    if (p->conv_cap < need) {
        uint8_t *nc = (uint8_t *)realloc(p->conv, need);
        if (!nc) return 0;
        p->conv = nc; p->conv_cap = need;
    }
    for (int y = 0; y < h; y++) {
        const uint16_t *s = src + (size_t)y * w;
        uint8_t *d = p->conv + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            uint8_t r, g, bl;
            glide_565_to_888(s[x], &r, &g, &bl);
            d[x * 4] = r; d[x * 4 + 1] = g; d[x * 4 + 2] = bl; d[x * 4 + 3] = 255;
        }
    }
    if (p->xfer.size < (VkDeviceSize)need) {
        destroy_buffer(p, &p->xfer);
        if (create_buffer(p, (VkDeviceSize)need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &p->xfer) != 0)
            return 0;
    }
    memcpy(p->xfer.map, p->conv, need);
    if (vk_oneshot_begin(p) != 0) return 0;
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
    vkCmdPipelineBarrier(p->cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    img_barrier(p, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy r = { .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyBufferToImage(p->cmd, p->xfer.buf, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    img_barrier(p, p->target_img[target], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    return vk_oneshot_end(p) == 0;
}

static void vk_swap(glide_backend_t *b) {
    vk_priv_t *p = (vk_priv_t *)b->priv;
    VkImage ti = p->target_img[0]; p->target_img[0] = p->target_img[1]; p->target_img[1] = ti;
    VkDeviceMemory tm = p->target_mem[0]; p->target_mem[0] = p->target_mem[1]; p->target_mem[1] = tm;
    VkImageView tv = p->target_view[0]; p->target_view[0] = p->target_view[1]; p->target_view[1] = tv;
    VkFramebuffer tf = p->fb[0]; p->fb[0] = p->fb[1]; p->fb[1] = tf;
}

int glide_backend_vk_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    memset(b, 0, sizeof *b);
    if (vk_init(b, w, h, err, errlen) != 0) return -1;
    b->name = "vulkan";
    b->shutdown = vk_shutdown;
    b->upload_texture = vk_upload_texture;
    b->draw_triangles = vk_draw_triangles;
    b->clear = vk_clear;
    b->read_target = vk_read_target;
    b->upload_target = vk_upload_target;
    b->swap_targets = vk_swap;
    return 0;
}

#endif /* GLIDE_HAVE_VULKAN */
