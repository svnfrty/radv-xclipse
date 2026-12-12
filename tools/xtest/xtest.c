/*
 * xtest: regression tests for radv-xclipse, run from adb shell against a driver .so directly
 * (no Vulkan loader, nothing installed). Each test targets a bug this port fixed or a path that is
 * emulated on Xclipse.
 *
 * usage: xtest [-d driver.so] [-o outdir] [-v] [test ...]
 *   default driver: ./vulkan.radeon.so; default: all tests. Prints one line per test
 *   (PASS / FAIL / SKIP), exit status = number of failures. Failing images go to outdir as PPM.
 *
 * Copyright 2026 JimVulkan
 * SPDX-License-Identifier: MIT
 */
#define VK_NO_PROTOTYPES
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/hardware_buffer.h>
#endif
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "shaders.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* ---------------------------------------------------------------------------------------------- */
/* Function loading */

#define INSTANCE_FUNCS(X)                                                                          \
   X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties)                    \
   X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceFeatures2)                                   \
   X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties)                  \
   X(GetPhysicalDeviceFormatProperties) X(EnumerateDeviceExtensionProperties) X(CreateDevice)      \
   X(GetDeviceProcAddr)

#define DEVICE_FUNCS(X)                                                                            \
   X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit) X(QueueWaitIdle)             \
   X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer)      \
   X(EndCommandBuffer) X(ResetCommandPool) X(CreateBuffer) X(DestroyBuffer)                        \
   X(GetBufferMemoryRequirements) X(BindBufferMemory) X(CreateImage) X(DestroyImage)               \
   X(GetImageMemoryRequirements) X(BindImageMemory) X(AllocateMemory) X(FreeMemory) X(MapMemory)   \
   X(UnmapMemory) X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler)        \
   X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout)                       \
   X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout)                  \
   X(CreateComputePipelines) X(CreateGraphicsPipelines) X(DestroyPipeline)                         \
   X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets)                      \
   X(UpdateDescriptorSets) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants)         \
   X(CmdDispatch) X(CmdDraw) X(CmdPipelineBarrier) X(CmdCopyBufferToImage)                         \
   X(CmdCopyImageToBuffer) X(CmdClearColorImage) X(CmdBeginRendering) X(CmdEndRendering)           \
   X(CmdSetViewport) X(CmdSetScissor) X(CreateQueryPool) X(DestroyQueryPool)                       \
   X(GetQueryPoolResults) X(CmdResetQueryPool) X(CmdWriteTimestamp)

#define DECL(n) static PFN_vk##n vk##n;
static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkCreateInstance vkCreateInstance;
INSTANCE_FUNCS(DECL)
DEVICE_FUNCS(DECL)
static PFN_vkCmdDrawMeshTasksEXT vkCmdDrawMeshTasksEXT;
static PFN_vkCmdWriteBufferMarkerAMD vkCmdWriteBufferMarkerAMD;
#ifdef __ANDROID__
static PFN_vkGetAndroidHardwareBufferPropertiesANDROID vkGetAndroidHardwareBufferPropertiesANDROID;
#endif

/* ---------------------------------------------------------------------------------------------- */
/* Context */

static struct {
   VkInstance inst;
   VkPhysicalDevice pdev;
   VkPhysicalDeviceProperties props;
   VkPhysicalDeviceMemoryProperties mem;
   VkDevice dev;
   VkQueue queue;
   uint32_t qf;
   VkCommandPool pool;
   bool has_mesh, has_task, has_ahb, has_marker;
   VkPhysicalDeviceMeshShaderPropertiesEXT mesh_props;
   uint32_t subgroup_size;
   const char *outdir;
   bool verbose;
} C;

static char fail_msg[512];

static bool
failf(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(fail_msg, sizeof(fail_msg), fmt, ap);
   va_end(ap);
   return false;
}

#define CHECK(x)                                                                                   \
   do {                                                                                            \
      VkResult r_ = (x);                                                                           \
      if (r_ != VK_SUCCESS)                                                                        \
         return failf("%s:%d %s -> %d", __FILE__, __LINE__, #x, r_);                               \
   } while (0)

static void
vlog(const char *fmt, ...)
{
   if (!C.verbose)
      return;
   va_list ap;
   va_start(ap, fmt);
   fputs("    ", stdout);
   vprintf(fmt, ap);
   va_end(ap);
}

static uint32_t
mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < C.mem.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (C.mem.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return UINT32_MAX;
}

/* Host-visible buffer, persistently mapped. */
struct buf {
   VkBuffer b;
   VkDeviceMemory m;
   void *map;
   VkDeviceSize size;
};

static bool
buf_create(struct buf *o, VkDeviceSize size, VkBufferUsageFlags usage)
{
   memset(o, 0, sizeof(*o));
   o->size = size;
   VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   CHECK(vkCreateBuffer(C.dev, &bi, NULL, &o->b));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(C.dev, o->b, &req);
   uint32_t t = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (t == UINT32_MAX)
      return failf("no host-visible coherent memory type");
   VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = t};
   CHECK(vkAllocateMemory(C.dev, &ai, NULL, &o->m));
   CHECK(vkBindBufferMemory(C.dev, o->b, o->m, 0));
   CHECK(vkMapMemory(C.dev, o->m, 0, VK_WHOLE_SIZE, 0, &o->map));
   memset(o->map, 0, size);
   return true;
}

static void
buf_destroy(struct buf *o)
{
   if (o->b)
      vkDestroyBuffer(C.dev, o->b, NULL);
   if (o->m)
      vkFreeMemory(C.dev, o->m, NULL);
   memset(o, 0, sizeof(*o));
}

struct img {
   VkImage i;
   VkDeviceMemory m;
   VkImageView v;
   VkFormat fmt;
   uint32_t w, h, d;
};

static bool
img_create(struct img *o, VkImageType type, VkFormat fmt, uint32_t w, uint32_t h, uint32_t d,
           VkImageUsageFlags usage)
{
   memset(o, 0, sizeof(*o));
   o->fmt = fmt, o->w = w, o->h = h, o->d = d;
   VkImageCreateInfo ci = {
      VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = type,
      .format = fmt,
      .extent = {w, h, d},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = usage,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   CHECK(vkCreateImage(C.dev, &ci, NULL, &o->i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(C.dev, o->i, &req);
   uint32_t t = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (t == UINT32_MAX)
      t = mem_type(req.memoryTypeBits, 0);
   VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = t};
   CHECK(vkAllocateMemory(C.dev, &ai, NULL, &o->m));
   CHECK(vkBindImageMemory(C.dev, o->i, o->m, 0));
   VkImageViewCreateInfo vi = {
      VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = o->i,
      .viewType = type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D,
      .format = fmt,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   CHECK(vkCreateImageView(C.dev, &vi, NULL, &o->v));
   return true;
}

static void
img_destroy(struct img *o)
{
   if (o->v)
      vkDestroyImageView(C.dev, o->v, NULL);
   if (o->i)
      vkDestroyImage(C.dev, o->i, NULL);
   if (o->m)
      vkFreeMemory(C.dev, o->m, NULL);
   memset(o, 0, sizeof(*o));
}

/* One-shot command buffer. */
static VkCommandBuffer
cmd_begin(void)
{
   VkCommandBuffer cb;
   VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     .commandPool = C.pool,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                     .commandBufferCount = 1};
   if (vkAllocateCommandBuffers(C.dev, &ai, &cb) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   vkBeginCommandBuffer(cb, &bi);
   return cb;
}

static bool
cmd_submit(VkCommandBuffer cb)
{
   CHECK(vkEndCommandBuffer(cb));
   VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                      .pCommandBuffers = &cb};
   CHECK(vkQueueSubmit(C.queue, 1, &si, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(C.queue));
   CHECK(vkResetCommandPool(C.dev, C.pool, 0));
   return true;
}

static void
barrier_img(VkCommandBuffer cb, VkImage i, VkImageLayout from, VkImageLayout to)
{
   VkImageMemoryBarrier b = {
      VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = i,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        0, 0, NULL, 0, NULL, 1, &b);
}

static void
barrier_mem(VkCommandBuffer cb)
{
   VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0,
                        NULL, 0, NULL);
}

/* Upload `data` into a whole image (layout -> SHADER_READ_ONLY_OPTIMAL). */
static bool
img_upload(struct img *im, const void *data, size_t size)
{
   struct buf st;
   if (!buf_create(&st, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
      return false;
   memcpy(st.map, data, size);
   VkCommandBuffer cb = cmd_begin();
   barrier_img(cb, im->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .imageExtent = {im->w, im->h, im->d}};
   vkCmdCopyBufferToImage(cb, st.b, im->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
   barrier_img(cb, im->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   bool ok = cmd_submit(cb);
   buf_destroy(&st);
   return ok;
}

static VkShaderModule
shader(const uint32_t *code, size_t size)
{
   VkShaderModule m = VK_NULL_HANDLE;
   VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size,
                                  .pCode = code};
   vkCreateShaderModule(C.dev, &ci, NULL, &m);
   return m;
}
#define SHADER(name) shader(name, sizeof(name))

/* A compute "kernel": binding 0 combined sampler (optional), 1 and 2 storage buffers, 16 bytes of
 * push constants. */
struct kernel {
   VkDescriptorSetLayout dsl;
   VkPipelineLayout pl;
   VkPipeline p;
   VkDescriptorPool dp;
   VkDescriptorSet ds;
};

/* Optional specialization for the next kernel_create (constant 0 = kernel_spec0). */
static const VkSpecializationInfo *kernel_spec;

static bool
kernel_create(struct kernel *k, const uint32_t *code, size_t size)
{
   memset(k, 0, sizeof(*k));
   VkDescriptorSetLayoutBinding b[3] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
   };
   VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                         .bindingCount = 3, .pBindings = b};
   CHECK(vkCreateDescriptorSetLayout(C.dev, &dl, NULL, &k->dsl));
   VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
   VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1, .pSetLayouts = &k->dsl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
   CHECK(vkCreatePipelineLayout(C.dev, &pli, NULL, &k->pl));
   VkShaderModule m = shader(code, size);
   VkComputePipelineCreateInfo ci = {
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = m, .pName = "main", .pSpecializationInfo = kernel_spec},
      .layout = k->pl,
   };
   VkResult r = vkCreateComputePipelines(C.dev, VK_NULL_HANDLE, 1, &ci, NULL, &k->p);
   vkDestroyShaderModule(C.dev, m, NULL);
   CHECK(r);
   VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
   VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                     .poolSizeCount = 2, .pPoolSizes = ps};
   CHECK(vkCreateDescriptorPool(C.dev, &dpi, NULL, &k->dp));
   VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                     .descriptorPool = k->dp, .descriptorSetCount = 1,
                                     .pSetLayouts = &k->dsl};
   CHECK(vkAllocateDescriptorSets(C.dev, &ai, &k->ds));
   return true;
}

static void
kernel_bind(struct kernel *k, VkImageView view, VkSampler smp, struct buf *in, struct buf *out)
{
   VkDescriptorImageInfo ii = {smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   VkDescriptorBufferInfo bi[2] = {{in ? in->b : out->b, 0, VK_WHOLE_SIZE}, {out->b, 0, VK_WHOLE_SIZE}};
   VkWriteDescriptorSet w[3];
   unsigned n = 0;
   if (view)
      w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = k->ds,
                                      .dstBinding = 0, .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii};
   w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = k->ds,
                                   .dstBinding = 1, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   .pBufferInfo = &bi[0]};
   w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = k->ds,
                                   .dstBinding = 2, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   .pBufferInfo = &bi[1]};
   vkUpdateDescriptorSets(C.dev, n, w, 0, NULL);
}

static bool
kernel_run(struct kernel *k, uint32_t gx, uint32_t gy, const void *pc, uint32_t pc_size)
{
   VkCommandBuffer cb = cmd_begin();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k->p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k->pl, 0, 1, &k->ds, 0, NULL);
   if (pc_size)
      vkCmdPushConstants(cb, k->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_size, pc);
   vkCmdDispatch(cb, gx, gy, 1);
   barrier_mem(cb);
   return cmd_submit(cb);
}

static void
kernel_destroy(struct kernel *k)
{
   if (k->dp)
      vkDestroyDescriptorPool(C.dev, k->dp, NULL);
   if (k->p)
      vkDestroyPipeline(C.dev, k->p, NULL);
   if (k->pl)
      vkDestroyPipelineLayout(C.dev, k->pl, NULL);
   if (k->dsl)
      vkDestroyDescriptorSetLayout(C.dev, k->dsl, NULL);
}

/* Graphics pipeline for dynamic rendering into one RGBA8 attachment; vertex or mesh path; the
 * fragment shader writes a push-constant colour. */
struct gfx {
   VkPipelineLayout pl;
   VkPipeline p;
};

static bool
gfx_create_fs(struct gfx *g, VkFormat fmt, bool mesh, const uint32_t *fs_code, size_t fs_size)
{
   memset(g, 0, sizeof(*g));
   VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
   VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
   CHECK(vkCreatePipelineLayout(C.dev, &pli, NULL, &g->pl));
   VkShaderModule vs = mesh ? SHADER(spv_quad_mesh) : SHADER(spv_fullscreen_vert);
   VkShaderModule fs = shader(fs_code, fs_size);
   VkPipelineShaderStageCreateInfo st[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = mesh ? VK_SHADER_STAGE_MESH_BIT_EXT : VK_SHADER_STAGE_VERTEX_BIT, .module = vs,
       .pName = "main"},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = fs, .pName = "main"},
   };
   VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                           .viewportCount = 1, .scissorCount = 1};
   VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                              .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &ba};
   VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                          .dynamicStateCount = 2, .pDynamicStates = dyn};
   VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                       .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
   VkGraphicsPipelineCreateInfo ci = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = &ri,
      .stageCount = 2,
      .pStages = st,
      .pVertexInputState = mesh ? NULL : &vi,
      .pInputAssemblyState = mesh ? NULL : &ia,
      .pViewportState = &vp,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cbs,
      .pDynamicState = &ds,
      .layout = g->pl,
   };
   VkResult r = vkCreateGraphicsPipelines(C.dev, VK_NULL_HANDLE, 1, &ci, NULL, &g->p);
   vkDestroyShaderModule(C.dev, vs, NULL);
   vkDestroyShaderModule(C.dev, fs, NULL);
   CHECK(r);
   return true;
}

static bool
gfx_create(struct gfx *g, VkFormat fmt, bool mesh)
{
   return gfx_create_fs(g, fmt, mesh, spv_color_frag, sizeof(spv_color_frag));
}

static void
gfx_destroy(struct gfx *g)
{
   if (g->p)
      vkDestroyPipeline(C.dev, g->p, NULL);
   if (g->pl)
      vkDestroyPipelineLayout(C.dev, g->pl, NULL);
}

static void
begin_rendering(VkCommandBuffer cb, VkImageView v, uint32_t w, uint32_t h, VkAttachmentLoadOp load)
{
   VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                   .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                   .loadOp = load, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}},
                         .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
   vkCmdBeginRendering(cb, &ri);
   VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
   vkCmdSetViewport(cb, 0, 1, &vp);
}

/* Copy a 2D RGBA8 image (in `layout`) into a host buffer. */
static bool
img_readback(struct img *im, VkImageLayout layout, struct buf *out)
{
   if (!buf_create(out, (VkDeviceSize)im->w * im->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT))
      return false;
   VkCommandBuffer cb = cmd_begin();
   barrier_img(cb, im->i, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .imageExtent = {im->w, im->h, 1}};
   vkCmdCopyImageToBuffer(cb, im->i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->b, 1, &r);
   barrier_mem(cb);
   return cmd_submit(cb);
}

static void
write_ppm(const char *name, const uint8_t *rgba, uint32_t w, uint32_t h)
{
   if (!C.outdir)
      return;
   char path[512];
   snprintf(path, sizeof(path), "%s/%s.ppm", C.outdir, name);
   FILE *f = fopen(path, "wb");
   if (!f)
      return;
   fprintf(f, "P6\n%u %u\n255\n", w, h);
   for (uint32_t i = 0; i < w * h; i++)
      fwrite(rgba + i * 4, 1, 3, f);
   fclose(f);
   printf("    wrote %s\n", path);
}

/* ---------------------------------------------------------------------------------------------- */
/* Tests */

/* 24d4052: with ALTERNATE_RBS_PER_TILE on, the 960 drew outside a small scissor. Draw a fullscreen
 * triangle once per 128x128 (and 32x32) tile, scissored to the tile, with a per-tile colour; every
 * pixel must end up with its own tile's colour. */
static bool
test_scissor_tiles(void)
{
   const uint32_t W = 1024, H = 512;
   const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
   struct img im;
   struct gfx g;
   struct buf rb = {0};
   bool ok = img_create(&im, VK_IMAGE_TYPE_2D, fmt, W, H, 1,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
             gfx_create(&g, fmt, false);
   for (uint32_t tile = 128; ok && tile >= 32; tile /= 4) {
      VkCommandBuffer cb = cmd_begin();
      barrier_img(cb, im.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      begin_rendering(cb, im.v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.p);
      for (uint32_t ty = 0; ty < H / tile; ty++)
         for (uint32_t tx = 0; tx < W / tile; tx++) {
            uint32_t id = ty * (W / tile) + tx + 1;
            float c[4] = {(id & 0xff) / 255.0f, ((id >> 8) & 0xff) / 255.0f, 0.5f, 1.0f};
            VkRect2D sc = {{(int32_t)(tx * tile), (int32_t)(ty * tile)}, {tile, tile}};
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdPushConstants(cb, g.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, c);
            vkCmdDraw(cb, 3, 1, 0, 0);
         }
      vkCmdEndRendering(cb);
      ok = cmd_submit(cb) && img_readback(&im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, &rb);
      if (!ok)
         break;
      const uint8_t *px = rb.map;
      uint32_t bad = 0, first = UINT32_MAX;
      for (uint32_t y = 0; y < H; y++)
         for (uint32_t x = 0; x < W; x++) {
            uint32_t id = (y / tile) * (W / tile) + x / tile + 1;
            const uint8_t *p = px + (y * W + x) * 4;
            if (p[0] != (id & 0xff) || p[1] != ((id >> 8) & 0xff)) {
               if (first == UINT32_MAX)
                  first = y * W + x;
               bad++;
            }
         }
      vlog("tile %u: %u wrong pixels\n", tile, bad);
      if (bad) {
         char n[64];
         snprintf(n, sizeof(n), "scissor_tiles_%u", tile);
         write_ppm(n, px, W, H);
         ok = failf("tile %u: %u of %u pixels hold another tile's colour (first at %u,%u)", tile,
                    bad, W * H, first % W, first / W);
      }
      buf_destroy(&rb);
   }
   buf_destroy(&rb);
   gfx_destroy(&g);
   img_destroy(&im);
   return ok;
}

/* c6876df and radv_formats.c: Xclipse samples 32-bit float, 16-bit norm and depth channels nearest
 * even with a linear sampler. A format must either not advertise FILTER_LINEAR, or filter (the
 * driver lowers 3D float textures to manual trilinear). Samples halfway between texels. */
static uint16_t
float_to_half(float v)
{
   uint32_t f;
   memcpy(&f, &v, 4);
   uint32_t s = (f >> 16) & 0x8000;
   int e = (int)((f >> 23) & 0xff) - 112;
   if (e <= 0)
      return s;
   return s | (e << 10) | ((f >> 13) & 0x3ff);
}

struct filter_fmt {
   VkFormat fmt;
   const char *name;
   unsigned bpp;            /* bytes per texel */
   unsigned comps;          /* channels written/checked */
   int kind;                /* 0 float32, 1 unorm16, 2 float16 */
};

static void
store_texel(const struct filter_fmt *ff, uint8_t *dst, const float *v)
{
   for (unsigned c = 0; c < ff->comps; c++) {
      if (ff->kind == 0)
         memcpy(dst + c * 4, &v[c], 4);
      else if (ff->kind == 1) {
         uint16_t u = (uint16_t)lrintf(v[c] * 65535.0f);
         memcpy(dst + c * 2, &u, 2);
      } else {
         uint16_t hf = float_to_half(v[c]);
         memcpy(dst + c * 2, &hf, 2);
      }
   }
}

/* Expected value of a channel equal to index/4 after linear filtering at u (N texels). */
static float
filter_expect(float u, uint32_t N, bool repeat)
{
   float t = u * N - 0.5f;
   if (!repeat) {
      t = t < 0 ? 0 : (t > N - 1 ? N - 1 : t);
      return t / 4.0f;
   }
   const float i0 = floorf(t), f = t - i0;
   const int a = (((int)i0 % (int)N) + N) % N, b = (a + 1) % N;
   return (a * (1.0f - f) + b * f) / 4.0f;
}

static bool
filter_case(const struct filter_fmt *ff, bool is3d, bool repeat, bool *ran)
{
   *ran = false;
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(C.pdev, ff->fmt, &fp);
   const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
   if (!(fp.optimalTilingFeatures & need))
      return true;
   const bool linear = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
   if (!linear && !is3d) {
      vlog("%s 2D: FILTER_LINEAR not advertised (fine)\n", ff->name);
      return true;
   }
   /* 3D float textures are filtered by the driver even without the feature bit, since games
    * (shadPS4) don't check it: test both. */
   *ran = true;
   const uint32_t N = 4, D = is3d ? 4 : 1;
   uint8_t *data = calloc((size_t)N * N * D, ff->bpp);
   for (uint32_t z = 0; z < D; z++)
      for (uint32_t y = 0; y < N; y++)
         for (uint32_t x = 0; x < N; x++) {
            float v[4] = {x / 4.0f, y / 4.0f, z / 4.0f, ((x + y + z) & 1) ? 1.0f : 0.0f};
            store_texel(ff, data + ((z * N + y) * N + x) * ff->bpp, v);
         }
   struct img im;
   struct kernel k = {0};
   struct buf in = {0}, out = {0};
   VkSampler smp = VK_NULL_HANDLE;
   bool ok = img_create(&im, is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, ff->fmt, N, N, D,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
             img_upload(&im, data, (size_t)N * N * D * ff->bpp);
   free(data);
   const VkSamplerAddressMode am = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                             .minFilter = VK_FILTER_LINEAR, .addressModeU = am, .addressModeV = am,
                             .addressModeW = am, .maxLod = 0.25f};
   if (ok && vkCreateSampler(C.dev, &si, NULL, &smp) != VK_SUCCESS)
      ok = failf("vkCreateSampler");
   /* Points: texel centres are (i + 0.5) / N. Halfway between texel 1 and 2 = 0.5. */
   static const float clamp_pts[][3] = {{0.5f, 0.375f, 0.5f}, {0.25f, 0.5f, 0.5f},
                                        {0.4375f, 0.4375f, 0.4375f}, {0.625f, 0.625f, 0.625f}};
   /* Repeat: across the wrap seam (u = 0 and 1 sit between the last and the first texel) and
    * outside [0, 1]. */
   static const float repeat_pts[][3] = {{1.0f, 0.5f, 2.25f}, {-0.0625f, 1.375f, 0.5f},
                                         {3.5625f, -1.6875f, 0.125f}, {0.03125f, 0.96875f, -0.5f}};
   const float(*pts)[3] = repeat ? repeat_pts : clamp_pts;
   const uint32_t n = 4;
   ok = ok && buf_create(&in, n * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
        buf_create(&out, n * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   if (ok) {
      float *c = in.map;
      for (uint32_t i = 0; i < n; i++)
         c[i * 4 + 0] = pts[i][0], c[i * 4 + 1] = pts[i][1], c[i * 4 + 2] = pts[i][2];
      ok = is3d ? kernel_create(&k, spv_sample3d_comp, sizeof(spv_sample3d_comp))
                : kernel_create(&k, spv_sample2d_comp, sizeof(spv_sample2d_comp));
   }
   if (ok) {
      kernel_bind(&k, im.v, smp, &in, &out);
      ok = kernel_run(&k, 1, 1, &n, 4);
   }
   if (ok) {
      const float *o = out.map;
      const float tol = ff->kind == 2 ? 2e-3f : 1e-3f;
      for (uint32_t i = 0; i < n && ok; i++) {
         /* Expected: x/4 etc. are linear in the texel index, so filtering gives coord*N - 0.5
          * scaled back: (u*N - 0.5) / 4 for a channel equal to index/4. */
         float ex[3];
         for (int a = 0; a < 3; a++)
            ex[a] = filter_expect(pts[i][a], a < 2 || is3d ? N : 1, repeat);
         unsigned chk = ff->comps < 3 ? ff->comps : 3;
         if (!is3d && chk > 2)
            chk = 2;
         for (unsigned a = 0; a < chk; a++) {
            if (fabsf(o[i * 4 + a] - ex[a]) > tol)
               ok = failf("%s %s%s: linear sample at (%.4f,%.4f,%.4f) channel %u = %.5f, expected "
                          "%.5f (%s)%s",
                          ff->name, is3d ? "3D" : "2D", repeat ? " repeat" : "", pts[i][0], pts[i][1], pts[i][2], a,
                          o[i * 4 + a], ex[a],
                          fabsf(fmodf(o[i * 4 + a] * 4.0f, 1.0f)) < 1e-4f ? "snapped: nearest" : "off",
                          linear ? ", and the format advertises FILTER_LINEAR" : "");
         }
      }
   }
   kernel_destroy(&k);
   buf_destroy(&in);
   buf_destroy(&out);
   if (smp)
      vkDestroySampler(C.dev, smp, NULL);
   img_destroy(&im);
   return ok;
}

static bool
test_filter_linear(void)
{
   static const struct filter_fmt fmts[] = {
      {VK_FORMAT_R32G32B32A32_SFLOAT, "RGBA32F", 16, 4, 0},
      {VK_FORMAT_R32G32_SFLOAT, "RG32F", 8, 2, 0},
      {VK_FORMAT_R32_SFLOAT, "R32F", 4, 1, 0},
      {VK_FORMAT_R16G16B16A16_UNORM, "RGBA16_UNORM", 8, 4, 1},
      {VK_FORMAT_R16_UNORM, "R16_UNORM", 2, 1, 1},
      {VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F", 8, 4, 2},
   };
   bool ok = true;
   unsigned ran = 0;
   for (unsigned i = 0; i < ARRAY_LEN(fmts); i++)
      for (int is3d = 0; is3d < 2; is3d++) {
         bool r;
         /* 3D UNORM16 only when advertised linear; the driver's 3D lowering targets float
          * textures, which games use for LUTs without checking the feature bit. */
         if (is3d && fmts[i].kind == 1) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(C.pdev, fmts[i].fmt, &fp);
            if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
               continue;
         }
         /* Repeat on 3D only: the driver's lowering emulates the wrap there. */
         for (int repeat = 0; repeat < 1 + is3d; repeat++) {
            if (!filter_case(&fmts[i], is3d, repeat, &r)) {
               char keep[512];
               snprintf(keep, sizeof(keep), "%s", fail_msg);
               ok = false;
               printf("    %s\n", keep);
            }
            ran += r;
         }
      }
   vlog("%u format/dimension cases sampled\n", ran);
   return ok ? true : failf("see the lines above");
}

/* BC emulation: decode known blocks on the GPU (texelFetch) and compare with a CPU decoder. */
static void
rgb565(uint16_t c, int *r, int *g, int *b)
{
   *r = ((c >> 11) & 31) * 255 / 31;
   *g = ((c >> 5) & 63) * 255 / 63;
   *b = (c & 31) * 255 / 31;
}

static void
bc1_decode(const uint8_t *blk, uint8_t out[16][4])
{
   uint16_t c0 = blk[0] | blk[1] << 8, c1 = blk[2] | blk[3] << 8;
   int p[4][4];
   rgb565(c0, &p[0][0], &p[0][1], &p[0][2]);
   rgb565(c1, &p[1][0], &p[1][1], &p[1][2]);
   p[0][3] = p[1][3] = p[2][3] = 255;
   p[3][3] = 255;
   for (int c = 0; c < 3; c++) {
      if (c0 > c1) {
         p[2][c] = (2 * p[0][c] + p[1][c]) / 3;
         p[3][c] = (p[0][c] + 2 * p[1][c]) / 3;
      } else {
         p[2][c] = (p[0][c] + p[1][c]) / 2;
         p[3][c] = 0;
      }
   }
   if (c0 <= c1)
      p[3][3] = 0;
   uint32_t idx = blk[4] | blk[5] << 8 | blk[6] << 16 | (uint32_t)blk[7] << 24;
   for (int i = 0; i < 16; i++)
      for (int c = 0; c < 4; c++)
         out[i][c] = p[(idx >> (2 * i)) & 3][c];
}

static void
bc4_decode(const uint8_t *blk, uint8_t out[16])
{
   int r0 = blk[0], r1 = blk[1], p[8] = {r0, r1};
   for (int i = 2; i < 8; i++)
      p[i] = r0 > r1 ? ((8 - i) * r0 + (i - 1) * r1) / 7
                     : (i < 6 ? ((6 - i) * r0 + (i - 1) * r1) / 5 : (i == 6 ? 0 : 255));
   uint64_t idx = 0;
   for (int i = 0; i < 6; i++)
      idx |= (uint64_t)blk[2 + i] << (8 * i);
   for (int i = 0; i < 16; i++)
      out[i] = p[(idx >> (3 * i)) & 7];
}

/* BC7 mode 6 only (one subset, 7-bit endpoints + p-bit, 4-bit indices). */
static void
bc7_mode6_decode(const uint8_t *blk, uint8_t out[16][4])
{
   static const int w4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
   unsigned pos = 7;
   uint8_t lo[16];
   memcpy(lo, blk, 16);
#define BITS(n)                                                                                    \
   ({                                                                                              \
      unsigned v_ = 0;                                                                             \
      for (unsigned b_ = 0; b_ < (n); b_++, pos++)                                                 \
         v_ |= ((lo[pos >> 3] >> (pos & 7)) & 1u) << b_;                                           \
      v_;                                                                                          \
   })
   int e[2][4];
   for (int c = 0; c < 4; c++) {
      e[0][c] = BITS(7);
      e[1][c] = BITS(7);
   }
   int p0 = BITS(1), p1 = BITS(1);
   for (int c = 0; c < 4; c++) {
      e[0][c] = e[0][c] << 1 | p0;
      e[1][c] = e[1][c] << 1 | p1;
   }
   for (int i = 0; i < 16; i++) {
      unsigned ix = BITS(i == 0 ? 3 : 4);
      for (int c = 0; c < 4; c++)
         out[i][c] = ((64 - w4[ix]) * e[0][c] + w4[ix] * e[1][c] + 32) >> 6;
   }
#undef BITS
}

static void
bc7_mode6_encode(uint8_t blk[16], const int e0[4], const int e1[4], int p0, int p1,
                 const unsigned idx[16])
{
   memset(blk, 0, 16);
   unsigned pos = 0;
#define PUT(v, n)                                                                                  \
   for (unsigned b_ = 0; b_ < (n); b_++, pos++)                                                    \
      blk[pos >> 3] |= (((v) >> b_) & 1u) << (pos & 7);
   PUT(1u << 6, 7);
   for (int c = 0; c < 4; c++) {
      PUT((unsigned)e0[c], 7);
      PUT((unsigned)e1[c], 7);
   }
   PUT((unsigned)p0, 1);
   PUT((unsigned)p1, 1);
   for (int i = 0; i < 16; i++)
      PUT(idx[i], i == 0 ? 3 : 4);
#undef PUT
}

struct bc_case {
   VkFormat fmt;
   const char *name;
   unsigned block_bytes;
   int tol;          /* worst channel error, /255 */
   float mean_tol;   /* mean channel error, /255 */
};

static bool
bc_case_run(const struct bc_case *bc)
{
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(C.pdev, bc->fmt, &fp);
   if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
      vlog("%s: not supported\n", bc->name);
      return true;
   }
   const uint32_t BW = 4, BH = 4, W = BW * 4, H = BH * 4; /* 4x4 blocks */
   uint8_t blocks[16 * 16];
   uint8_t expect[16 * 16][4];
   uint32_t seed = 0x1234567u + bc->fmt;
#define RND() (seed = seed * 1664525u + 1013904223u, seed >> 8)
   for (uint32_t b = 0; b < BW * BH; b++) {
      uint8_t *blk = blocks + b * bc->block_bytes;
      uint8_t dec[16][4];
      if (bc->fmt == VK_FORMAT_BC1_RGB_UNORM_BLOCK) {
         for (unsigned i = 0; i < 8; i++)
            blk[i] = RND();
         /* Keep c0 > c1 (4-colour mode) for an opaque RGB format. */
         uint16_t c0 = blk[0] | blk[1] << 8, c1 = blk[2] | blk[3] << 8;
         if (c0 <= c1) {
            uint16_t t = c0;
            c0 = c1 + (c0 == c1), c1 = t;
            blk[0] = c0, blk[1] = c0 >> 8, blk[2] = c1, blk[3] = c1 >> 8;
         }
         bc1_decode(blk, dec);
      } else if (bc->fmt == VK_FORMAT_BC4_UNORM_BLOCK) {
         for (unsigned i = 0; i < 8; i++)
            blk[i] = RND();
         uint8_t r[16];
         bc4_decode(blk, r);
         for (int i = 0; i < 16; i++)
            dec[i][0] = r[i], dec[i][1] = 0, dec[i][2] = 0, dec[i][3] = 255;
      } else if (bc->fmt == VK_FORMAT_BC5_UNORM_BLOCK) {
         /* Two BC4 blocks: red, then green. */
         for (unsigned i = 0; i < 16; i++)
            blk[i] = RND();
         uint8_t r[16], g[16];
         bc4_decode(blk, r);
         bc4_decode(blk + 8, g);
         for (int i = 0; i < 16; i++)
            dec[i][0] = r[i], dec[i][1] = g[i], dec[i][2] = 0, dec[i][3] = 255;
      } else {
         int e0[4], e1[4];
         unsigned idx[16];
         for (int c = 0; c < 4; c++)
            e0[c] = RND() & 127, e1[c] = RND() & 127;
         e0[3] = e1[3] = 127; /* opaque: alpha is a separate story */
         for (int i = 0; i < 16; i++)
            idx[i] = RND() & (i == 0 ? 7 : 15);
         bc7_mode6_encode(blk, e0, e1, RND() & 1, 1, idx);
         bc7_mode6_decode(blk, dec);
      }
      for (int i = 0; i < 16; i++) {
         uint32_t x = (b % BW) * 4 + i % 4, y = (b / BW) * 4 + i / 4;
         memcpy(expect[y * W + x], dec[i], 4);
      }
   }
#undef RND
   struct img im;
   struct kernel k = {0};
   struct buf out = {0};
   VkSampler smp = VK_NULL_HANDLE;
   VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   bool ok = img_create(&im, VK_IMAGE_TYPE_2D, bc->fmt, W, H, 1,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
             img_upload(&im, blocks, BW * BH * bc->block_bytes) &&
             buf_create(&out, W * H * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
             kernel_create(&k, spv_fetch2d_comp, sizeof(spv_fetch2d_comp));
   if (ok && vkCreateSampler(C.dev, &si, NULL, &smp) != VK_SUCCESS)
      ok = failf("vkCreateSampler");
   if (ok) {
      kernel_bind(&k, im.v, smp, NULL, &out);
      ok = kernel_run(&k, W / 8, H / 8, NULL, 0);
   }
   if (ok) {
      const float *o = out.map;
      int worst = 0, wi = 0, wc = 0, zeros = 0;
      double sum = 0;
      unsigned nch = bc->fmt == VK_FORMAT_BC4_UNORM_BLOCK ? 1 : bc->fmt == VK_FORMAT_BC5_UNORM_BLOCK ? 2 : 3;
      for (uint32_t i = 0; i < W * H; i++)
         for (unsigned c = 0; c < nch; c++) {
            int got = (int)lrintf(o[i * 4 + c] * 255.0f);
            int d = abs(got - expect[i][c]);
            zeros += got == 0;
            sum += d;
            if (d > worst)
               worst = d, wi = i, wc = c;
         }
      float mean = (float)(sum / (W * H * nch));
      vlog("%s: channel error worst %d/255, mean %.2f/255 (tolerance %d, %.1f); %d of %u values 0, first "
           "texel (%.3f %.3f %.3f %.3f)\n",
           bc->name, worst, mean, bc->tol, bc->mean_tol, zeros, W * H * nch, o[0], o[1], o[2], o[3]);
      if (mean > bc->mean_tol)
         ok = failf("%s: mean channel error %.2f/255 > %.1f", bc->name, mean, bc->mean_tol);
      else if (worst > bc->tol)
         ok = failf("%s: texel (%u,%u) channel %d = %d, expected %d (error %d > %d)", bc->name,
                    wi % W, wi / W, wc, (int)lrintf(o[wi * 4 + wc] * 255.0f), expect[wi][wc],
                    worst, bc->tol);
   }
   kernel_destroy(&k);
   buf_destroy(&out);
   if (smp)
      vkDestroySampler(C.dev, smp, NULL);
   img_destroy(&im);
   return ok;
}

/* dcc_readback: render content that DCC compresses differently (constant, gradient, noise, 4x4
 * checker; pattern.frag) over a clear to a non-0/1 colour, then a second pass that loads it and
 * overwrites a strip, and read every texel back through the texture unit. Guards DCC layout
 * changes (RADV_XCLIPSE_DCC_LAYOUT): the CB and the texture unit must agree on the encoding. */
static uint32_t
dcc_hash(uint32_t x)
{
   x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
   return x;
}

static void
dcc_expect(uint32_t x, uint32_t y, uint32_t w, uint32_t shift, uint8_t c[4])
{
   const uint32_t qx = x + shift, region = (qx * 4 / w) & 3;
   if (region == 0) {
      c[0] = 64, c[1] = 128, c[2] = 192, c[3] = 255;
   } else if (region == 1) {
      c[0] = qx & 255, c[1] = y & 255, c[2] = 128, c[3] = 255;
   } else if (region == 2) {
      const uint32_t h = dcc_hash(y * 4096 + qx);
      c[0] = h & 255, c[1] = (h >> 8) & 255, c[2] = (h >> 16) & 255, c[3] = h >> 24;
   } else if (((qx >> 2) ^ (y >> 2)) & 1) {
      c[0] = 255, c[1] = 0, c[2] = 0, c[3] = 255;
   } else {
      c[0] = 0, c[1] = 0, c[2] = 255, c[3] = 255;
   }
}

static bool
dcc_case(VkFormat fmt, const char *name)
{
   const uint32_t W = 1024, H = 512, SHIFT = 300;
   const uint32_t x1 = W * 7 / 8;          /* pass 1 draws x < x1; the rest keeps the clear */
   const uint32_t sx0 = W / 8, sx1 = W / 2; /* pass 2 redraws this strip, shifted */
   static const uint8_t clear8[4] = {26, 51, 77, 102};
   struct img im;
   struct gfx g;
   struct kernel k = {0};
   struct buf out = {0};
   VkSampler smp = VK_NULL_HANDLE;
   VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   bool ok = img_create(&im, VK_IMAGE_TYPE_2D, fmt, W, H, 1,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) &&
             gfx_create_fs(&g, fmt, false, spv_pattern_frag, sizeof(spv_pattern_frag)) &&
             buf_create(&out, (VkDeviceSize)W * H * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
             kernel_create(&k, spv_fetch2d_comp, sizeof(spv_fetch2d_comp));
   if (ok && vkCreateSampler(C.dev, &si, NULL, &smp) != VK_SUCCESS)
      ok = failf("vkCreateSampler");
   if (ok) {
      VkCommandBuffer cb = cmd_begin();
      barrier_img(cb, im.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      for (int pass = 0; pass < 2; pass++) {
         VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = im.v,
                                         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                         .loadOp = pass ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
                                         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
         for (int c = 0; c < 4; c++)
            ca.clearValue.color.float32[c] = clear8[c] / 255.0f;
         VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, H}},
                               .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
         vkCmdBeginRendering(cb, &ri);
         VkViewport vp = {0, 0, (float)W, (float)H, 0, 1};
         vkCmdSetViewport(cb, 0, 1, &vp);
         vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.p);
         VkRect2D sc = pass ? (VkRect2D){{(int32_t)sx0, 0}, {sx1 - sx0, H}} : (VkRect2D){{0, 0}, {x1, H}};
         vkCmdSetScissor(cb, 0, 1, &sc);
         const float pc[4] = {(float)W, pass ? (float)SHIFT : 0.0f, 0, 0};
         vkCmdPushConstants(cb, g.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
         vkCmdDraw(cb, 3, 1, 0, 0);
         vkCmdEndRendering(cb);
         if (!pass)
            barrier_img(cb, im.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      }
      barrier_img(cb, im.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      ok = cmd_submit(cb);
   }
   if (ok) {
      kernel_bind(&k, im.v, smp, NULL, &out);
      ok = kernel_run(&k, W / 8, H / 8, NULL, 0);
   }
   if (ok) {
      /* RGBA8 is exact; fp16 holds k/255 to within 2^-11 relative. */
      const float tol = fmt == VK_FORMAT_R8G8B8A8_UNORM ? 0.5f / 255.0f : 0.001f;
      const float *o = out.map;
      uint32_t bad[5] = {0}, first = UINT32_MAX;
      for (uint32_t y = 0; y < H; y++)
         for (uint32_t x = 0; x < W; x++) {
            uint8_t e[4];
            unsigned zone;
            if (x >= sx0 && x < sx1)
               dcc_expect(x, y, W, SHIFT, e), zone = ((x + SHIFT) * 4 / W) & 3;
            else if (x < x1)
               dcc_expect(x, y, W, 0, e), zone = (x * 4 / W) & 3;
            else
               memcpy(e, clear8, 4), zone = 4;
            const float *p = o + ((size_t)y * W + x) * 4;
            bool wrong = false;
            for (int c = 0; c < 4; c++)
               wrong |= fabsf(p[c] - e[c] / 255.0f) > tol;
            if (wrong) {
               if (first == UINT32_MAX)
                  first = y * W + x;
               bad[zone]++;
            }
         }
      vlog("%s: wrong texels: constant %u, gradient %u, noise %u, checker %u, clear %u\n", name, bad[0],
           bad[1], bad[2], bad[3], bad[4]);
      if (first != UINT32_MAX) {
         const float *p = o + (size_t)first * 4;
         ok = failf("%s: %u wrong texels, first at (%u,%u) = (%.4f %.4f %.4f %.4f)", name,
                    bad[0] + bad[1] + bad[2] + bad[3] + bad[4], first % W, first / W, p[0], p[1], p[2],
                    p[3]);
      }
   }
   kernel_destroy(&k);
   buf_destroy(&out);
   if (smp)
      vkDestroySampler(C.dev, smp, NULL);
   gfx_destroy(&g);
   img_destroy(&im);
   return ok;
}

static bool
test_dcc_readback(void)
{
   bool ok = dcc_case(VK_FORMAT_R8G8B8A8_UNORM, "RGBA8");
   if (!ok)
      printf("    %s\n", fail_msg);
   if (!dcc_case(VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F")) {
      printf("    %s\n", fail_msg);
      ok = false;
   }
   return ok ? true : failf("see the lines above");
}

static bool
test_bc_decode(void)
{
   /* Tolerances: decoders differ in how they compute the 1/3 and 1/7 points (the spec allows
    * ~3% error for BC1-3 interpolants: NVIDIA lands 5/255 from an integer decoder). On Xclipse two
    * formats are re-encoded, lossy by design, so only gross errors (block layout, channel order)
    * fail them: BC4_UNORM -> EAC_R11 (S26: worst 8/255; debug.radv_xclipse_bc4_bc3 1 gives the
    * exact BC3 shuffle, worst 2/255) and BC7 -> BC3 (4 levels instead of 16: worst ~45/255 on
    * these random full-range blocks). */
   static const struct bc_case cases[] = {
      {VK_FORMAT_BC1_RGB_UNORM_BLOCK, "BC1", 8, 8, 2.0f},
      {VK_FORMAT_BC4_UNORM_BLOCK, "BC4", 8, 16, 3.0f},
      {VK_FORMAT_BC5_UNORM_BLOCK, "BC5", 16, 16, 3.0f},
      {VK_FORMAT_BC7_UNORM_BLOCK, "BC7 (mode 6)", 16, 72, 12.0f},
   };
   bool ok = true;
   for (unsigned i = 0; i < ARRAY_LEN(cases); i++)
      if (!bc_case_run(&cases[i])) {
         printf("    %s\n", fail_msg);
         ok = false;
      }
   return ok ? true : failf("see the lines above");
}

/* Wave64 cross-half operations (ACO's permlane64 workaround) and subgroup reductions. */
static bool
test_subgroup64(void)
{
   const uint32_t groups = 4, inv = groups * 64;
   struct kernel k;
   struct buf out = {0};
   bool ok = buf_create(&out, inv * 8 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
             kernel_create(&k, spv_subgroup_comp, sizeof(spv_subgroup_comp));
   if (!ok)
      return false;
   kernel_bind(&k, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, &out);
   ok = kernel_run(&k, groups, 1, NULL, 0);
   const uint32_t *o = out.map;
   uint32_t n = ok ? o[5] : 0;
   /* Any power of two up to the 64-wide workgroup (Xclipse: 32 or 64, desktop parts 8-32). */
   if (ok && (n < 4 || n > 64 || (n & (n - 1))))
      ok = failf("subgroup size %u", n);
   for (uint32_t g = 0; ok && g < inv; g++) {
      const uint32_t *r = o + g * 8;
      uint32_t base = g - g % n, id = g % n;
      uint32_t v = g * 7 + 3;
#define VAL(i) ((base + (i)) * 7u + 3u)
      uint32_t sum = 0;
      for (uint32_t i = 0; i < n; i++)
         sum += VAL(i);
      uint32_t ex[5] = {VAL(id ^ 1), VAL(id ^ (n / 2)), VAL(n - 1 - id), sum, n / 4};
#undef VAL
      static const char *const what[5] = {"shuffleXor 1", "shuffleXor half (cross-half)",
                                          "shuffle reverse", "subgroupAdd", "ballot count"};
      if (r[6] != id)
         ok = failf("invocation %u: subgroup id %u, expected %u", g, r[6], id);
      for (int t = 0; ok && t < 5; t++)
         if (r[t] != ex[t])
            ok = failf("invocation %u (wave%u lane %u): %s = %u, expected %u", g, n, id, what[t],
                       r[t], ex[t]);
      (void)v;
   }
   vlog("subgroup size %u\n", n);
   kernel_destroy(&k);
   buf_destroy(&out);
   return ok;
}

/* Scratch ring stride (c85b93f, PR #38 upstream): a shader spilling N 32-bit words per lane needs
 * 256*N bytes per wave64. ACO reports that in 256-byte units, but the queue encoded WAVESIZE in
 * GFX10.3's 1 KiB units: (256*N | 1024) >> 10. If the hardware reads WAVESIZE in 1 KiB units, the
 * stride is short when N & 4 and N % 4 != 0 (69, 71, 77: one wave overwrites the next one's tail);
 * if it reads 256-byte units, every N is short (66 and 72 too). So which sizes fail without the fix
 * says which unit the hardware uses. Many waves at once, each spinning between its writes and reads,
 * so that neighbours in the ring overlap in time. */
static bool
test_scratch(void)
{
   static const uint32_t sizes[] = {66, 69, 71, 72, 77, 100, 129};
   const uint32_t groups = 4096, inv = groups * 64, rounds = 3;
   struct buf out = {0};
   bool ok = buf_create(&out, inv * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t failed_sizes = 0;
   char fails[256] = "";
   for (uint32_t s = 0; ok && s < ARRAY_LEN(sizes); s++) {
      uint32_t n = sizes[s];
      const VkSpecializationMapEntry me = {0, 0, 4};
      const VkSpecializationInfo si = {1, &me, 4, &n};
      struct kernel k;
      kernel_spec = &si;
      ok = kernel_create(&k, spv_scratch_comp, sizeof(spv_scratch_comp));
      kernel_spec = NULL;
      if (!ok)
         break;
      kernel_bind(&k, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, &out);
      uint32_t bad_inv = 0, bad_words = 0;
      for (uint32_t r = 0; ok && r < rounds; r++) {
         const uint32_t pc[4] = {0x1234567u + r * 977u, (r * 13u + 5u) % n, (r * 29u + 11u) % n, 2000};
         memset(out.map, 0xff, inv * 4);
         ok = kernel_run(&k, groups, 1, pc, sizeof(pc));
         const uint32_t *o = out.map;
         for (uint32_t g = 0; ok && g < inv; g++) {
            bad_inv += o[g] != 0;
            bad_words += o[g] == 0xffffffffu ? n : o[g];
         }
      }
      kernel_destroy(&k);
      vlog("N=%3u words/lane (%5u B per wave64): %u of %u invocations wrong, %u wrong words\n", n,
           n * 256, bad_inv, inv * rounds, bad_words);
      if (bad_inv) {
         failed_sizes++;
         snprintf(fails + strlen(fails), sizeof(fails) - strlen(fails), "%s%u (%u inv)",
                  failed_sizes > 1 ? ", " : "", n, bad_inv);
      }
   }
   buf_destroy(&out);
   if (ok && failed_sizes)
      ok = failf("spilled arrays corrupted at N = %s", fails);
   return ok;
}

/* cc87fdf: mesh shaders. Two triangles from a mesh shader must cover the target. */
static bool
test_mesh_shader(void)
{
   if (!C.has_mesh)
      return failf("SKIP: VK_EXT_mesh_shader not exposed");
   const uint32_t W = 256, H = 256;
   const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
   struct img im;
   struct gfx g;
   struct buf rb = {0};
   bool ok = img_create(&im, VK_IMAGE_TYPE_2D, fmt, W, H, 1,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
             gfx_create(&g, fmt, true);
   if (ok) {
      VkCommandBuffer cb = cmd_begin();
      barrier_img(cb, im.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      begin_rendering(cb, im.v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR);
      VkRect2D sc = {{0, 0}, {W, H}};
      vkCmdSetScissor(cb, 0, 1, &sc);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.p);
      float c[4] = {0.0f, 1.0f, 0.0f, 1.0f};
      vkCmdPushConstants(cb, g.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, c);
      vkCmdDrawMeshTasksEXT(cb, 1, 1, 1);
      vkCmdEndRendering(cb);
      ok = cmd_submit(cb) && img_readback(&im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, &rb);
   }
   if (ok) {
      const uint8_t *px = rb.map;
      uint32_t bad = 0;
      for (uint32_t i = 0; i < W * H; i++)
         bad += !(px[i * 4] == 0 && px[i * 4 + 1] == 255);
      if (bad) {
         write_ppm("mesh_shader", px, W, H);
         ok = failf("%u of %u pixels not covered by the mesh shader's quad", bad, W * H);
      }
   }
   buf_destroy(&rb);
   gfx_destroy(&g);
   img_destroy(&im);
   return ok;
}

/* Task shaders that write storage buffers themselves, across payload / shared-memory sizes up to the
 * advertised limits (CTS mesh_shader.ext.properties.task_*: the task shader's writes went missing). */
static bool
task_ssbo_run(uint32_t P, uint32_t S, uint32_t out[4], uint32_t draws, double *gpu_us)
{
   VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT};
   VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                         .bindingCount = 1, .pBindings = &b};
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(C.dev, &dl, NULL, &dsl));
   VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &dsl};
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(C.dev, &pli, NULL, &pl));
   const uint32_t sc[2] = {P, S};
   const VkSpecializationMapEntry me[2] = {{0, 0, 4}, {1, 4, 4}};
   const VkSpecializationInfo si = {2, me, sizeof(sc), sc};
   VkShaderModule ts = SHADER(spv_taskssbo_task), ms = SHADER(spv_taskssbo_mesh);
   VkPipelineShaderStageCreateInfo st[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_TASK_BIT_EXT,
       .module = ts, .pName = "main", .pSpecializationInfo = &si},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_MESH_BIT_EXT,
       .module = ms, .pName = "main", .pSpecializationInfo = &si},
   };
   VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                           .viewportCount = 1, .scissorCount = 1};
   VkViewport vpv = {0, 0, 16, 16, 0, 1};
   VkRect2D scr = {{0, 0}, {16, 16}};
   vp.pViewports = &vpv;
   vp.pScissors = &scr;
   VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo msi = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
   VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                      .stageCount = 2, .pStages = st, .pViewportState = &vp,
                                      .pRasterizationState = &rs, .pMultisampleState = &msi, .layout = pl};
   VkPipeline p;
   VkResult r = vkCreateGraphicsPipelines(C.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
   vkDestroyShaderModule(C.dev, ts, NULL);
   vkDestroyShaderModule(C.dev, ms, NULL);
   CHECK(r);
   VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
   VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                     .poolSizeCount = 1, .pPoolSizes = &ps};
   VkDescriptorPool dp;
   CHECK(vkCreateDescriptorPool(C.dev, &dpi, NULL, &dp));
   VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
                                     .descriptorSetCount = 1, .pSetLayouts = &dsl};
   VkDescriptorSet ds;
   CHECK(vkAllocateDescriptorSets(C.dev, &ai, &ds));
   struct buf rb;
   bool ok = buf_create(&rb, 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   if (ok) {
      memset(rb.map, 0, 16);
      VkDescriptorBufferInfo bi = {rb.b, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
                                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                .pBufferInfo = &bi};
      vkUpdateDescriptorSets(C.dev, 1, &w, 0, NULL);
      VkQueryPool qp = VK_NULL_HANDLE;
      VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                  .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
      if (gpu_us)
         CHECK(vkCreateQueryPool(C.dev, &qi, NULL, &qp));
      VkCommandBuffer cb = cmd_begin();
      if (qp) {
         vkCmdResetQueryPool(cb, qp, 0, 2);
         vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
      }
      VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {16, 16}},
                               .layerCount = 1};
      vkCmdBeginRendering(cb, &rinfo);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
      for (uint32_t d = 0; d < draws; d++)
         vkCmdDrawMeshTasksEXT(cb, 1, 1, 1);
      vkCmdEndRendering(cb);
      if (qp)
         vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
      barrier_mem(cb);
      ok = cmd_submit(cb);
      if (ok)
         memcpy(out, rb.map, 16);
      if (ok && qp) {
         uint64_t ts[2];
         CHECK(vkGetQueryPoolResults(C.dev, qp, 0, 2, sizeof(ts), ts, 8,
                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
         *gpu_us = (double)(ts[1] - ts[0]) * C.props.limits.timestampPeriod / 1e3;
      }
      if (qp)
         vkDestroyQueryPool(C.dev, qp, NULL);
   }
   buf_destroy(&rb);
   vkDestroyDescriptorPool(C.dev, dp, NULL);
   vkDestroyPipeline(C.dev, p, NULL);
   vkDestroyPipelineLayout(C.dev, pl, NULL);
   vkDestroyDescriptorSetLayout(C.dev, dsl, NULL);
   return ok;
}

static bool
test_task_ssbo(void)
{
   if (!C.has_mesh || !C.has_task)
      return failf("SKIP: VK_EXT_mesh_shader task shaders not exposed");
   /* {payload words, shared words}: tiny, then each limit alone, then both. */
   const uint32_t maxP = C.mesh_props.maxTaskPayloadSize / 4, maxS = C.mesh_props.maxTaskSharedMemorySize / 4;
   const uint32_t both = C.mesh_props.maxTaskPayloadAndSharedMemorySize / 4;
   const uint32_t cases[][2] = {{1, 1}, {1024, 1}, {maxP, 1}, {1, 1024}, {1, 8192}, {1, maxS},
                                {maxP, both > maxP ? both - maxP : 1}};
   bool ok = true;
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
      uint32_t r[4] = {0};
      if (!task_ssbo_run(cases[c][0], cases[c][1], r, 1, NULL))
         return false;
      const bool good = r[0] == 0xA5 && r[1] == 128 && r[2] == 1 && r[3] == 1;
      if (!good || C.verbose)
         printf("    payload %5u B, shared %5u B: marker %#x, invocations %u, payload %s, shared %s%s\n",
                cases[c][0] * 4, cases[c][1] * 4, r[0], r[1], r[2] == 1 ? "ok" : r[2] ? "BAD" : "not run",
                r[3] == 1 ? "ok" : r[3] ? "BAD" : "not run", good ? "" : "  <-- FAIL");
      ok &= good;
   }
   return ok || failf("task shader storage-buffer writes lost (see sizes above)");
}

/* 64-bit float ALU: conversions, classification, arithmetic, compared with the CPU. Accepts what
 * Vulkan allows: any NaN bits where NaN is expected, flushed denormals, an unfused fma, ~1e-14
 * relative error for the lowered division / square root, either rounding for double->float. */
static double
u2d(uint64_t u)
{
   double d;
   memcpy(&d, &u, 8);
   return d;
}

static uint64_t
d2u(double d)
{
   uint64_t u;
   memcpy(&u, &d, 8);
   return u;
}

static bool
fp64_close(double got, double want, int kind)
{
   if (isnan(want))
      return isnan(got);
   if (d2u(got) == d2u(want) || got == want)
      return true;
   /* Denormal inputs or results may be flushed to (signed) zero. */
   if (fpclassify(want) == FP_SUBNORMAL && got == 0.0)
      return true;
   if (kind == 1 && isfinite(want)) /* lowered div / sqrt */
      return fabs(got - want) <= fabs(want) * 1e-14;
   if (kind == 2) /* double -> float -> double: either rounding, overflow to inf or FLT_MAX */
      return (float)want == (float)got || nextafterf((float)want, (float)got) == (float)got ||
             (isinf((float)want) && fabs(got) == FLT_MAX);
   return false;
}

/* Diagnostic (run only when named): one 64-bit operation per dispatch, to find instructions the
 * GPU cannot execute (no marker = the wave died before its first store). */
static bool
bench_fp64op(void)
{
   static const char *const names[] = {"move", "cvt f32->f64", "add", "mul", "fma", "isnan", "a<b",
                                       "floor", "cvt f64->f32", "cvt i32->f64", "cvt f64->i32", "div",
                                       "sqrt", "fract", "ldexp", "min", "trunc", "round",
                                       "f64->f32 bits", "f64->f32->f64",
                                       "both", "chain broken", "rt a"};
   struct buf in, out;
   bool ok = buf_create(&in, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
             buf_create(&out, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   if (ok) {
      uint32_t *w = in.map;
      const float f = 1.5f;
      const double a = 12.75, b = -2.5;
      memcpy(&w[0], &f, 4);
      w[1] = (uint32_t)-7;
      memcpy(&w[2], &a, 8);
      memcpy(&w[4], &b, 8);
   }
   const char *only = getenv("XTEST_FP64OP"); /* run one op (for shader dumps) */
   for (uint32_t op = 0; ok && op < ARRAY_LEN(names); op++) {
      if (only && (uint32_t)atoi(only) != op)
         continue;
      const VkSpecializationMapEntry me = {0, 0, 4};
      const VkSpecializationInfo si = {1, &me, 4, &op};
      struct kernel k;
      kernel_spec = &si;
      ok = kernel_create(&k, spv_fp64op_comp, sizeof(spv_fp64op_comp));
      kernel_spec = NULL;
      if (!ok)
         break;
      kernel_bind(&k, VK_NULL_HANDLE, VK_NULL_HANDLE, &in, &out);
      memset(out.map, 0xcd, 64);
      ok = kernel_run(&k, 1, 1, NULL, 0);
      const uint32_t *o = out.map;
      double r;
      memcpy(&r, &o[1], 8);
      printf("    %2u %-14s start %s  end %s  result %.17g  u %u\n", op, names[op],
             o[0] == 0x600D ? "yes" : "NO ", o[4] == 0xD0E5 ? "yes" : "NO ", r, o[3]);
      kernel_destroy(&k);
   }
   buf_destroy(&in);
   buf_destroy(&out);
   return ok;
}

static bool
test_fp64(void)
{
   enum { NF = 8, ND = 8 };
   const uint32_t f32[NF] = {0x3fc00000, 0x7fc00000, 0x7f800000, 0xff800000,
                             0x00000001, 0x80000000, 0x40400000, 0x7149f2ca /* 1e30 */};
   const char *f32n[NF] = {"1.5", "NaN", "+inf", "-inf", "denorm", "-0", "3", "1e30"};
   const uint64_t f64[ND] = {d2u(1.5), 0x7ff8000000000000ull, 0x7ff0000000000000ull, d2u(-2.25),
                             d2u(1e300), 0x1ull, d2u(-0.0), d2u(12345.678)};
   const char *f64n[ND] = {"1.5", "NaN", "+inf", "-2.25", "1e300", "denorm", "-0", "12345.678"};

   struct buf in, out;
   struct kernel k;
   bool ok = buf_create(&in, (NF + 2 * ND) * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
             buf_create(&out, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
             kernel_create(&k, spv_fp64_comp, sizeof(spv_fp64_comp));
   if (ok) {
      uint32_t *w = in.map;
      memcpy(w, f32, sizeof(f32));
      memcpy(w + NF, f64, sizeof(f64));
      memset(out.map, 0xcd, 4096);
      kernel_bind(&k, VK_NULL_HANDLE, VK_NULL_HANDLE, &in, &out);
      ok = kernel_run(&k, 1, 1, NULL, 0);
   }
   unsigned bad = 0, soft = 0, checked = 0;
   if (ok) {
      const uint32_t *o = out.map;
      unsigned n = 0;
#define GETD() (n += 2, u2d((uint64_t)o[n - 2] | (uint64_t)o[n - 1] << 32))
#define CHECKD(name, want, kind, a)                                                                \
   do {                                                                                            \
      double g_ = GETD(), w_ = (want);                                                             \
      checked++;                                                                                   \
      if (!fp64_close(g_, w_, kind)) {                                                             \
         if (bad++ < 40 || C.verbose)                                                              \
            printf("    %-14s %-10s got %-24.17g (%016llx) want %.17g\n", name, a, g_,                 \
                   (unsigned long long)d2u(g_), w_);                                               \
      }                                                                                            \
   } while (0)
#define CHECKU(name, want, a)                                                                      \
   do {                                                                                            \
      uint32_t g_ = o[n++], w_ = (want);                                                           \
      checked++;                                                                                   \
      if (g_ != w_) {                                                                              \
         if (bad++ < 40 || C.verbose)                                                              \
            printf("    %-14s %-10s got %u want %u\n", name, a, g_, w_);                           \
      }                                                                                            \
   } while (0)
      for (int i = 0; i < NF; i++) {
         float f;
         memcpy(&f, &f32[i], 4);
         double d = f;
         if (fpclassify(f) == FP_SUBNORMAL && o[n] == 0 && (o[n + 1] & 0x7fffffff) == 0)
            n += 2, checked++; /* flushed f32 denormal */
         else
            CHECKD("f32->f64", d, 0, f32n[i]);
         CHECKU("isnan(f2f64)", isnan(d) ? 1 : 0, f32n[i]);
         CHECKU("isinf(f2f64)", isinf(d) ? 1 : 0, f32n[i]);
      }
      for (int i = 0; i < ND; i++) {
         const double a = u2d(f64[i]), b = u2d(f64[(i + 3) % ND]);
         const bool den = fpclassify(a) == FP_SUBNORMAL || fpclassify(b) == FP_SUBNORMAL;
         CHECKU("isnan", isnan(a) ? 1 : 0, f64n[i]);
         CHECKU("isinf", isinf(a) ? 1 : 0, f64n[i]);
         /* Arithmetic: denormal inputs may be flushed (af/bf), and NaN/Inf propagation is not
          * guaranteed without SignedZeroInfNanPreserve: reported, not counted. */
         const double af = fpclassify(a) == FP_SUBNORMAL ? copysign(0.0, a) : a;
         const double bf = fpclassify(b) == FP_SUBNORMAL ? copysign(0.0, b) : b;
         const bool nonfinite = !isfinite(a) || !isfinite(b);
#define ARITH(name, expr_ab, expr_f, kind)                                                         \
   do {                                                                                            \
      double g_ = GETD();                                                                          \
      checked++;                                                                                   \
      const double w_ = (expr_ab);                                                                \
      /* a denormal result may be flushed, or 1 ulp off (soft fp64 rounds it imprecisely) */      \
      const bool dres_ = fpclassify(w_) == FP_SUBNORMAL && (g_ == 0.0 || fabs(g_ - w_) <= DBL_TRUE_MIN); \
      if (!dres_ && !fp64_close(g_, w_, kind) && !(den && fp64_close(g_, (expr_f), kind))) {     \
         if (nonfinite)                                                                            \
            soft++;                                                                                \
         else                                                                                      \
            bad++;                                                                                 \
         if (!nonfinite || C.verbose)                                                              \
            printf("    %-14s %-10s got %-24.17g want %.17g%s\n", name, f64n[i], g_, (expr_ab),     \
                   nonfinite ? "  (NaN/Inf input: allowed)" : "");                                \
      }                                                                                            \
   } while (0)
         ARITH("add", a + b, af + bf, 0);
         ARITH("mul", a * b, af * bf, 0);
         {
            double g = GETD();
            checked++;
            if (!fp64_close(g, fma(a, b, a), 0) && !fp64_close(g, a * b + a, 0) &&
                !(den && (fp64_close(g, fma(af, bf, af), 0) || fp64_close(g, af * bf + af, 0)))) {
               if (nonfinite)
                  soft++;
               else
                  bad++;
               if (!nonfinite || C.verbose)
                  printf("    %-14s %-10s got %.17g want %.17g%s\n", "fma", f64n[i], g, fma(a, b, a),
                         nonfinite ? "  (NaN/Inf input: allowed)" : "");
            }
         }
         CHECKU("a<b", a < b ? 1 : 0, f64n[i]);
         CHECKU("a==b", a == b ? 1 : 0, f64n[i]);
         CHECKD("abs", fabs(a), 0, f64n[i]);
         CHECKD("neg", -a, 0, f64n[i]);
         CHECKD("floor", floor(a), 0, f64n[i]);
         CHECKD("f64->f32->f64", (double)(float)a, 2, f64n[i]);
         ARITH("div", a / b, af / bf, 1);
         ARITH("sqrt(abs)", sqrt(fabs(a)), sqrt(fabs(af)), 1);
#undef ARITH
         if (isnan(a)) {
            n++; /* int(NaN) is undefined */
         } else {
            double c = a < -1e9 ? -1e9 : a > 1e9 ? 1e9 : a;
            CHECKU("int(clamp)", (uint32_t)(int32_t)c, f64n[i]);
         }
         {
            int32_t iv;
            memcpy(&iv, &f32[i], 4);
            CHECKD("i32->f64", (double)iv, 0, f64n[i]);
         }
      }
      {
         const double v[4] = {u2d(f64[0]), u2d(f64[3]), u2d(f64[6]), u2d(f64[7])};
         CHECKU("dvec4 == 0 (-0)", 1, "vector");
         CHECKU("dvec4 == 0", 2, "vector");
         CHECKU("any(v < -0)", 1, "vector");
         CHECKD("dot(dvec4)", v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3], 1, "vector");
         CHECKD("mix", v[0] + (v[1] - v[0]) * 0.25, 1, "1.5,-2.25");
         CHECKU("!(a < b)", 1, "1.5,-2.25");
         CHECKU("a<b || b<a", 1, "1.5,-2.25");
         CHECKU("!(a != a)", 1, "1.5");
      }
#undef GETD
#undef CHECKD
#undef CHECKU
   }
   kernel_destroy(&k);
   buf_destroy(&in);
   buf_destroy(&out);
   if (ok && (bad || soft || C.verbose))
      printf("    %u of %u fp64 results wrong (+%u differ only on NaN/Inf inputs)\n", bad, checked, soft);
   return ok && (!bad || failf("%u of %u fp64 results wrong", bad, checked));
}

/* Benchmark (run only when named): cost of VK_AMD_buffer_marker the way Bloodborne-Android uses it,
 * one marker after every draw. Reports CPU recording time and GPU time per marker. */
#include <time.h>
static double
now_us(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static bool
bench_marker_run(struct gfx *g, struct img *im, struct buf *mb, VkQueryPool qp, int mode, uint32_t n,
                 double *cpu_us, double *gpu_us)
{
   const VkPipelineStageFlagBits stage[3] = {0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT};
   VkCommandBuffer cb = cmd_begin();
   vkCmdResetQueryPool(cb, qp, 0, 2);
   barrier_img(cb, im->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
   begin_rendering(cb, im->v, im->w, im->h, VK_ATTACHMENT_LOAD_OP_CLEAR);
   VkRect2D sc = {{0, 0}, {im->w, im->h}};
   vkCmdSetScissor(cb, 0, 1, &sc);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g->p);
   const double t0 = now_us();
   for (uint32_t i = 0; i < n; i++) {
      float c[4] = {(float)(i & 255) / 255.0f, 0, 0, 1};
      vkCmdPushConstants(cb, g->pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, c);
      vkCmdDraw(cb, 3, 1, 0, 0);
      if (mode)
         vkCmdWriteBufferMarkerAMD(cb, stage[mode], mb->b, (i & 1023) * 4, i);
   }
   *cpu_us = now_us() - t0;
   vkCmdEndRendering(cb);
   vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
   if (!cmd_submit(cb))
      return false;
   uint64_t ts[2];
   CHECK(vkGetQueryPoolResults(C.dev, qp, 0, 2, sizeof(ts), ts, 8,
                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
   *gpu_us = (double)(ts[1] - ts[0]) * C.props.limits.timestampPeriod / 1e3;
   return true;
}

static bool
bench_marker(void)
{
   if (!C.has_marker)
      return failf("SKIP: VK_AMD_buffer_marker not exposed");
   const uint32_t N = 4000, REPS = 7;
   struct img im;
   struct gfx g;
   struct buf mb;
   VkQueryPool qp;
   VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                               .queryCount = 2};
   CHECK(vkCreateQueryPool(C.dev, &qi, NULL, &qp));
   /* XTEST_BENCH_SIZE: render-target edge; small = CP-bound draws, large = shader-bound like a game. */
   const char *sz = getenv("XTEST_BENCH_SIZE");
   const uint32_t S = sz ? (uint32_t)atoi(sz) : 64;
   bool ok = img_create(&im, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, S, S, 1,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
             gfx_create(&g, VK_FORMAT_R8G8B8A8_UNORM, false) &&
             buf_create(&mb, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   static const char *const names[3] = {"no markers", "BOTTOM_OF_PIPE marker per draw",
                                        "TOP_OF_PIPE marker per draw"};
   /* Warm up (the GPU clock ramps), then interleave the modes in every round so a clock change
    * hits all of them alike; keep each mode's best round. */
   double cpu[3] = {1e30, 1e30, 1e30}, gpu[3] = {1e30, 1e30, 1e30};
   for (uint32_t r = 0; ok && r < 3; r++) {
      double c, gt;
      ok = bench_marker_run(&g, &im, &mb, qp, 0, N, &c, &gt);
   }
   for (uint32_t r = 0; ok && r < REPS; r++) {
      for (int mode = 0; ok && mode < 3; mode++) {
         double c, gt;
         ok = bench_marker_run(&g, &im, &mb, qp, mode, N, &c, &gt);
         cpu[mode] = c < cpu[mode] ? c : cpu[mode];
         gpu[mode] = gt < gpu[mode] ? gt : gpu[mode];
         if (C.verbose)
            printf("      round %u %-32s GPU %7.0f us\n", r, names[mode], gt);
      }
   }
   for (int mode = 0; ok && mode < 3; mode++) {
      printf("    %-32s %u draws %ux%u: CPU %7.0f us, GPU %7.0f us", names[mode], N, S, S, cpu[mode], gpu[mode]);
      if (mode)
         printf("  ->  per marker: CPU %+.0f ns, GPU %+.0f ns", (cpu[mode] - cpu[0]) * 1e3 / N,
                (gpu[mode] - gpu[0]) * 1e3 / N);
      printf("\n");
   }
   buf_destroy(&mb);
   gfx_destroy(&g);
   img_destroy(&im);
   vkDestroyQueryPool(C.dev, qp, NULL);
   return ok;
}

/* Benchmark (run only when named): back-to-back emulated task draws (1 task workgroup of 128,
 * 256 B payload, one mesh workgroup each). Also checks every draw ran. */
static bool
bench_task(void)
{
   if (!C.has_task)
      return failf("SKIP: task shaders not exposed");
   const uint32_t draws[3] = {1, 200, 2000};
   double best[3] = {1e30, 1e30, 1e30};
   for (uint32_t r = 0; r < 8; r++) {
      for (unsigned i = 0; i < 3; i++) {
         uint32_t out[4] = {0};
         double us = 0;
         if (!task_ssbo_run(64, 1, out, draws[i], &us))
            return false;
         if (out[1] != 128 * draws[i] || out[2] != 1)
            return failf("%u draws: %u task invocations (want %u), payload %s", draws[i], out[1],
                         128 * draws[i], out[2] == 1 ? "ok" : "BAD");
         if (r >= 2 && us < best[i]) /* rounds 0-1 warm the clock up */
            best[i] = us;
      }
   }
   for (unsigned i = 0; i < 3; i++)
      printf("    %5u task draws: GPU %8.1f us  (%.2f us per draw)\n", draws[i], best[i], best[i] / draws[i]);
   return true;
}

#ifdef __ANDROID__
/* f90d63e and AHB import: allocate an AHardwareBuffer, import it as a colour target, clear it with
 * a draw and read it back on the CPU through AHardwareBuffer_lock. */
static bool
test_ahb_import(void)
{
   if (!C.has_ahb)
      return failf("SKIP: VK_ANDROID_external_memory_android_hardware_buffer not exposed");
   const uint32_t W = 256, H = 128;
   AHardwareBuffer_Desc desc = {
      .width = W, .height = H, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
      .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
   };
   AHardwareBuffer *ahb = NULL;
   if (AHardwareBuffer_allocate(&desc, &ahb) != 0)
      return failf("SKIP: AHardwareBuffer_allocate refused (no gralloc access from this process?)");
   AHardwareBuffer_describe(ahb, &desc);

   VkAndroidHardwareBufferFormatPropertiesANDROID fmtp = {
      VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
   VkAndroidHardwareBufferPropertiesANDROID props = {
      VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, .pNext = &fmtp};
   VkImage img = VK_NULL_HANDLE;
   VkDeviceMemory mem = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   struct gfx g = {0};
   bool ok = true;
   VkResult r = vkGetAndroidHardwareBufferPropertiesANDROID(C.dev, ahb, &props);
   if (r != VK_SUCCESS)
      ok = failf("vkGetAndroidHardwareBufferPropertiesANDROID -> %d", r);
   if (ok) {
      VkExternalMemoryImageCreateInfo ext = {
         VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
         .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
      VkImageCreateInfo ci = {
         VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext, .imageType = VK_IMAGE_TYPE_2D,
         .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1,
         .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
      r = vkCreateImage(C.dev, &ci, NULL, &img);
      if (r != VK_SUCCESS)
         ok = failf("vkCreateImage (AHB) -> %d", r);
   }
   if (ok) {
      VkImportAndroidHardwareBufferInfoANDROID imp = {
         VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .buffer = ahb};
      VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                           .pNext = &imp, .image = img};
      uint32_t t = mem_type(props.memoryTypeBits, 0);
      VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                 .allocationSize = props.allocationSize, .memoryTypeIndex = t};
      r = vkAllocateMemory(C.dev, &ai, NULL, &mem);
      if (r != VK_SUCCESS)
         ok = failf("vkAllocateMemory (AHB import) -> %d", r);
      else if ((r = vkBindImageMemory(C.dev, img, mem, 0)) != VK_SUCCESS)
         ok = failf("vkBindImageMemory (AHB) -> %d", r);
   }
   if (ok) {
      VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
                                  .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                  .format = VK_FORMAT_R8G8B8A8_UNORM,
                                  .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      r = vkCreateImageView(C.dev, &vi, NULL, &view);
      if (r != VK_SUCCESS)
         ok = failf("vkCreateImageView (AHB) -> %d", r);
   }
   ok = ok && gfx_create(&g, VK_FORMAT_R8G8B8A8_UNORM, false);
   if (ok) {
      /* Left half one colour, right half another: catches a wrong pitch or tiling. */
      VkCommandBuffer cb = cmd_begin();
      barrier_img(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      begin_rendering(cb, view, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.p);
      for (int half = 0; half < 2; half++) {
         VkRect2D sc = {{half ? (int32_t)W / 2 : 0, 0}, {W / 2, H}};
         float c[4] = {half ? 0.0f : 1.0f, 0.5f, half ? 1.0f : 0.0f, 1.0f};
         vkCmdSetScissor(cb, 0, 1, &sc);
         vkCmdPushConstants(cb, g.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, c);
         vkCmdDraw(cb, 3, 1, 0, 0);
      }
      vkCmdEndRendering(cb);
      /* Hand it to the "foreign" (CPU) side. */
      VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = C.qf,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
                                .image = img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
      ok = cmd_submit(cb);
   }
   if (ok) {
      void *p = NULL;
      if (AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &p) != 0 || !p) {
         ok = failf("AHardwareBuffer_lock failed");
      } else {
         uint32_t bad = 0, fx = 0, fy = 0;
         uint8_t *rows = malloc((size_t)W * H * 4);
         for (uint32_t y = 0; y < H; y++) {
            memcpy(rows + y * W * 4, (uint8_t *)p + (size_t)y * desc.stride * 4, W * 4);
            for (uint32_t x = 0; x < W; x++) {
               const uint8_t *px = rows + (y * W + x) * 4;
               bool right = x >= W / 2;
               if (abs(px[0] - (right ? 0 : 255)) > 1 || abs(px[1] - 128) > 1 ||
                   abs(px[2] - (right ? 255 : 0)) > 1) {
                  if (!bad)
                     fx = x, fy = y;
                  bad++;
               }
            }
         }
         AHardwareBuffer_unlock(ahb, NULL);
         if (bad) {
            write_ppm("ahb_import", rows, W, H);
            ok = failf("%u of %u pixels wrong through AHardwareBuffer_lock (first %u,%u; stride %u)",
                       bad, W * H, fx, fy, desc.stride);
         }
         free(rows);
      }
   }
   gfx_destroy(&g);
   if (view)
      vkDestroyImageView(C.dev, view, NULL);
   if (img)
      vkDestroyImage(C.dev, img, NULL);
   if (mem)
      vkFreeMemory(C.dev, mem, NULL);
   AHardwareBuffer_release(ahb);
   return ok;
}
#endif

/* Compile-only (run only when named): subgroup reductions/scans of doubles. The pipeline is created
 * and never dispatched; run with RADV_DEBUG=shaders and check the ISA for hardware *_f64 ops. */
static bool
bench_fp64red(void)
{
   struct kernel k;
   if (!kernel_create(&k, spv_fp64red_comp, sizeof(spv_fp64red_comp)))
      return false;
   kernel_destroy(&k);
   return true;
}

static const struct {
   const char *name;
   bool (*fn)(void);
   const char *what;
} tests[] = {
   {"scissor_tiles", test_scissor_tiles, "scissored per-tile draws stay inside their tile (24d4052)"},
   {"filter_linear", test_filter_linear, "linear filtering of 32-bit float / 16-bit formats, 3D LUTs (c6876df)"},
   {"dcc_readback", test_dcc_readback, "DCC-compressed renders (constant/gradient/noise/checker, clear) read back by the texture unit"},
   {"bc_decode", test_bc_decode, "BC1/BC4/BC5/BC7 emulation against a CPU decoder"},
   {"subgroup64", test_subgroup64, "subgroup shuffles across wave halves, reductions"},
   {"scratch", test_scratch, "spilled private arrays survive many concurrent waves (scratch ring stride, c85b93f)"},
   {"mesh_shader", test_mesh_shader, "VK_EXT_mesh_shader draws (cc87fdf)"},
   {"bench_marker", bench_marker, "benchmark: VK_AMD_buffer_marker after every draw (run only when named)"},
   {"bench_task", bench_task, "benchmark: back-to-back emulated task draws (run only when named)"},
   {"bench_fp64op", bench_fp64op, "diagnostic: one 64-bit operation per dispatch (run only when named)"},
   {"bench_fp64red", bench_fp64red, "compile-only: subgroup reductions/scans of doubles (run only when named)"},
   {"fp64", test_fp64, "64-bit float conversions, classification and arithmetic vs the CPU"},
   {"task_ssbo", test_task_ssbo, "task shaders writing storage buffers, payload/shared memory up to the limits"},
#ifdef __ANDROID__
   {"ahb_import", test_ahb_import, "AHardwareBuffer import as a colour target (f90d63e)"},
#endif
};

/* ---------------------------------------------------------------------------------------------- */
/* Setup */

static bool
has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
   for (uint32_t i = 0; i < n; i++)
      if (!strcmp(e[i].extensionName, name))
         return true;
   return false;
}

static bool
setup(const char *driver)
{
   void *lib = dlopen(driver, RTLD_NOW | RTLD_LOCAL);
   if (!lib)
      return failf("dlopen %s: %s", driver, dlerror());
   gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!gipa)
      gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
   if (!gipa)
      return failf("%s exports neither vk_icdGetInstanceProcAddr nor vkGetInstanceProcAddr", driver);
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "xtest",
                            .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   CHECK(vkCreateInstance(&ici, NULL, &C.inst));
#define LOADI(n)                                                                                   \
   vk##n = (PFN_vk##n)gipa(C.inst, "vk" #n);                                                       \
   if (!vk##n)                                                                                     \
      return failf("missing vk" #n);
   INSTANCE_FUNCS(LOADI)
   uint32_t n = 1;
   VkResult r = vkEnumeratePhysicalDevices(C.inst, &n, &C.pdev);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n)
      return failf("no physical device (%d): is the GPU node accessible from this process?", r);
   vkGetPhysicalDeviceProperties(C.pdev, &C.props);
   vkGetPhysicalDeviceMemoryProperties(C.pdev, &C.mem);

   uint32_t ne = 0;
   vkEnumerateDeviceExtensionProperties(C.pdev, NULL, &ne, NULL);
   VkExtensionProperties *exts = calloc(ne, sizeof(*exts));
   vkEnumerateDeviceExtensionProperties(C.pdev, NULL, &ne, exts);
   const char *want[8];
   uint32_t nwant = 0;
   C.has_mesh = has_ext(exts, ne, VK_EXT_MESH_SHADER_EXTENSION_NAME);
   C.has_marker = has_ext(exts, ne, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
   if (C.has_marker)
      want[nwant++] = VK_AMD_BUFFER_MARKER_EXTENSION_NAME;
   if (C.has_mesh)
      want[nwant++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;
#ifdef __ANDROID__
   C.has_ahb = has_ext(exts, ne, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) &&
               has_ext(exts, ne, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
   if (C.has_ahb) {
      want[nwant++] = VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME;
      want[nwant++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
   }
#endif
   free(exts);

   VkPhysicalDeviceMeshShaderFeaturesEXT mesh = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
   VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                           .pNext = C.has_mesh ? &mesh : NULL};
   VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13};
   vkGetPhysicalDeviceFeatures2(C.pdev, &f2);
   if (!f13.dynamicRendering)
      return failf("dynamicRendering not supported");
   /* Enable only what the tests use. */
   VkPhysicalDeviceMeshShaderFeaturesEXT mesh_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
                                                    .meshShader = mesh.meshShader,
                                                    .taskShader = mesh.taskShader};
   VkPhysicalDeviceVulkan13Features f13_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                              .pNext = C.has_mesh ? &mesh_on : NULL,
                                              .dynamicRendering = VK_TRUE};
   C.has_mesh = C.has_mesh && mesh.meshShader;
   C.has_task = C.has_mesh && mesh.taskShader;
   if (C.has_mesh) {
      C.mesh_props = (VkPhysicalDeviceMeshShaderPropertiesEXT){
         VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};
      VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &C.mesh_props};
      vkGetPhysicalDeviceProperties2(C.pdev, &p2);
   }

   VkPhysicalDeviceSubgroupProperties sg = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
   VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sg};
   vkGetPhysicalDeviceProperties2(C.pdev, &p2);
   C.subgroup_size = sg.subgroupSize;

   uint32_t nq = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(C.pdev, &nq, NULL);
   VkQueueFamilyProperties qp[16];
   nq = nq > 16 ? 16 : nq;
   vkGetPhysicalDeviceQueueFamilyProperties(C.pdev, &nq, qp);
   C.qf = UINT32_MAX;
   for (uint32_t i = 0; i < nq; i++)
      if ((qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
          (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
         C.qf = i;
         break;
      }
   if (C.qf == UINT32_MAX)
      return failf("no graphics+compute queue");
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                  .queueFamilyIndex = C.qf, .queueCount = 1, .pQueuePriorities = &prio};
   VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13_on,
                             .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                             .enabledExtensionCount = nwant, .ppEnabledExtensionNames = want};
   CHECK(vkCreateDevice(C.pdev, &dci, NULL, &C.dev));
#define LOADD(n)                                                                                   \
   vk##n = (PFN_vk##n)vkGetDeviceProcAddr(C.dev, "vk" #n);                                         \
   if (!vk##n)                                                                                     \
      return failf("missing vk" #n);
   DEVICE_FUNCS(LOADD)
   if (C.has_mesh)
      vkCmdDrawMeshTasksEXT = (PFN_vkCmdDrawMeshTasksEXT)vkGetDeviceProcAddr(C.dev, "vkCmdDrawMeshTasksEXT");
   if (C.has_marker)
      vkCmdWriteBufferMarkerAMD =
         (PFN_vkCmdWriteBufferMarkerAMD)vkGetDeviceProcAddr(C.dev, "vkCmdWriteBufferMarkerAMD");
#ifdef __ANDROID__
   if (C.has_ahb)
      vkGetAndroidHardwareBufferPropertiesANDROID = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)
         vkGetDeviceProcAddr(C.dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
#endif
   vkGetDeviceQueue(C.dev, C.qf, 0, &C.queue);
   VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = C.qf};
   CHECK(vkCreateCommandPool(C.dev, &cpi, NULL, &C.pool));
   return true;
}

int
main(int argc, char **argv)
{
   const char *driver = "./vulkan.radeon.so";
   int first = argc;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "-d") && i + 1 < argc)
         driver = argv[++i];
      else if (!strcmp(argv[i], "-o") && i + 1 < argc)
         C.outdir = argv[++i];
      else if (!strcmp(argv[i], "-v"))
         C.verbose = true;
      else if (!strcmp(argv[i], "-l")) {
         for (unsigned t = 0; t < ARRAY_LEN(tests); t++)
            printf("%-14s %s\n", tests[t].name, tests[t].what);
         return 0;
      } else if (argv[i][0] == '-') {
         fprintf(stderr, "usage: %s [-d driver.so] [-o outdir] [-v] [-l] [test ...]\n", argv[0]);
         return 2;
      } else {
         first = i;
         break;
      }
   }
   if (C.outdir)
      mkdir(C.outdir, 0775);
   if (!setup(driver)) {
      printf("SETUP FAILED: %s\n", fail_msg);
      return 100;
   }
   printf("device: %s (driver %u.%u.%u, subgroup %u, mesh %s, ahb %s)\n", C.props.deviceName,
          VK_API_VERSION_MAJOR(C.props.driverVersion), VK_API_VERSION_MINOR(C.props.driverVersion),
          VK_API_VERSION_PATCH(C.props.driverVersion), C.subgroup_size, C.has_mesh ? "yes" : "no",
          C.has_ahb ? "yes" : "no");
   int fails = 0, passes = 0, skips = 0;
   for (unsigned t = 0; t < ARRAY_LEN(tests); t++) {
      bool selected = first == argc && strncmp(tests[t].name, "bench_", 6);
      for (int i = first; i < argc; i++)
         selected |= !strcmp(argv[i], tests[t].name);
      if (!selected)
         continue;
      fflush(stdout);
      fail_msg[0] = 0;
      bool ok = tests[t].fn();
      if (ok) {
         printf("PASS %s\n", tests[t].name);
         passes++;
      } else if (!strncmp(fail_msg, "SKIP: ", 6)) {
         printf("SKIP %s: %s\n", tests[t].name, fail_msg + 6);
         skips++;
      } else {
         printf("FAIL %s: %s\n", tests[t].name, fail_msg);
         fails++;
      }
      fflush(stdout);
   }
   printf("%d passed, %d failed, %d skipped\n", passes, fails, skips);
   vkDeviceWaitIdle(C.dev);
   vkDestroyCommandPool(C.dev, C.pool, NULL);
   vkDestroyDevice(C.dev, NULL);
   vkDestroyInstance(C.inst, NULL);
   return fails;
}
