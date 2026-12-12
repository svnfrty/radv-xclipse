/*
 * gamebench: performance scenarios that do what games and emulators do with Vulkan, run from adb
 * shell against a driver .so directly (no Vulkan loader, nothing installed), like xtest.
 *
 * usage: gamebench [-d driver.so | -L] [-r WxH] [-f frames] [-w warmup] [-s scale] [-v] [-l]
 *                  [scenario ...]
 *   -d    driver to dlopen (default ./vulkan.radeon.so). A HAL driver exporting only HMI also works,
 *         but Android's vendor driver needs the sphal namespace: reach it with -L.
 *   -L    use the system Vulkan loader instead: the phone's own driver, or a PC driver.
 *   -r    render resolution (default 1920x1080), -f measured frames (60), -w warm-up frames (15),
 *   -s    workload scale for draw and object counts (1.0).
 *   -nobc RGBA8 textures even where BC1/BC7 are supported (same work on every driver; the vendor
 *         driver has no BC).
 * Each frame is recorded from scratch with two frames in flight, as a game does. Per scenario it
 * prints the median CPU record and submit time, GPU time per pass (timestamps), frame time
 * (wall clock per frame, i.e. throughput) and the mean GPU clock (/sys/kernel/gpu/gpu_clock), and
 * one "CSV,scenario,metric,median,p10,p90" line per metric for run.sh / compare.py.
 *
 * SPDX-License-Identifier: MIT
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "shaders.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MIN2(a, b)   ((a) < (b) ? (a) : (b))
#define MAX2(a, b)   ((a) > (b) ? (a) : (b))

/* ---------------------------------------------------------------------------------------------- */
/* Function loading */

#define INSTANCE_FUNCS(X)                                                                          \
   X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties)                    \
   X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceFeatures2)                                      \
   X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties)                  \
   X(GetPhysicalDeviceFormatProperties) X(EnumerateDeviceExtensionProperties) X(CreateDevice)      \
   X(GetDeviceProcAddr)

#define DEVICE_FUNCS(X)                                                                            \
   X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit) X(QueueWaitIdle)             \
   X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer)      \
   X(EndCommandBuffer) X(ResetCommandPool) X(CreateBuffer) X(DestroyBuffer)                        \
   X(GetBufferMemoryRequirements) X(BindBufferMemory) X(CreateImage) X(DestroyImage)               \
   X(GetImageMemoryRequirements) X(BindImageMemory) X(AllocateMemory) X(FreeMemory) X(MapMemory)   \
   X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler)                       \
   X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout)                       \
   X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout)                  \
   X(CreateComputePipelines) X(CreateGraphicsPipelines) X(DestroyPipeline)                         \
   X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool)                         \
   X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CmdBindPipeline) X(CmdBindDescriptorSets)   \
   X(CmdPushConstants) X(CmdDispatch) X(CmdDraw) X(CmdDrawIndexed) X(CmdBindVertexBuffers)         \
   X(CmdBindIndexBuffer) X(CmdPipelineBarrier) X(CmdCopyBuffer) X(CmdCopyBufferToImage)            \
   X(CmdFillBuffer) X(CmdBeginRendering) X(CmdEndRendering) X(CmdSetViewport) X(CmdSetScissor)     \
   X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdResetQueryPool)              \
   X(CmdWriteTimestamp) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences)

#define DECL(n) static PFN_vk##n vk##n;
static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkCreateInstance vkCreateInstance;
INSTANCE_FUNCS(DECL)
DEVICE_FUNCS(DECL)
static PFN_vkCmdWriteBufferMarkerAMD vkCmdWriteBufferMarkerAMD;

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
   uint64_t ts_mask;
   VkCommandPool pool; /* setup uploads */
   VkDescriptorPool dpool;
   bool has_marker, has_bc7, has_bc1, aniso;
   uint32_t w, h, frames, warmup;
   double scale;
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

static double
now_ms(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}

static uint32_t
scaled(uint32_t n)
{
   return MAX2(1u, (uint32_t)(n * C.scale + 0.5));
}

/* GPU clock in MHz from the Samsung sgpu sysfs node (kHz), 0 where there is none. */
static double
gpu_mhz(void)
{
   FILE *f = fopen("/sys/kernel/gpu/gpu_clock", "r");
   if (!f)
      return 0;
   long khz = 0;
   if (fscanf(f, "%ld", &khz) != 1)
      khz = 0;
   fclose(f);
   return khz / 1000.0;
}

/* ---------------------------------------------------------------------------------------------- */
/* Object tracking: everything a scenario creates is destroyed after it. */

enum obj_kind { O_BUF, O_IMG, O_VIEW, O_SAMPLER, O_PIPE, O_LAYOUT, O_DSL, O_MEM };
static struct {
   enum obj_kind k;
   uint64_t h;
} objs[1024];
static unsigned nobjs;

static void
track(enum obj_kind k, uint64_t h)
{
   if (nobjs < ARRAY_LEN(objs))
      objs[nobjs++] = (typeof(objs[0])){k, h};
}

static void
destroy_tracked(void)
{
   vkDeviceWaitIdle(C.dev);
   while (nobjs) {
      nobjs--;
      uint64_t h = objs[nobjs].h;
      switch (objs[nobjs].k) {
      case O_BUF: vkDestroyBuffer(C.dev, (VkBuffer)h, NULL); break;
      case O_IMG: vkDestroyImage(C.dev, (VkImage)h, NULL); break;
      case O_VIEW: vkDestroyImageView(C.dev, (VkImageView)h, NULL); break;
      case O_SAMPLER: vkDestroySampler(C.dev, (VkSampler)h, NULL); break;
      case O_PIPE: vkDestroyPipeline(C.dev, (VkPipeline)h, NULL); break;
      case O_LAYOUT: vkDestroyPipelineLayout(C.dev, (VkPipelineLayout)h, NULL); break;
      case O_DSL: vkDestroyDescriptorSetLayout(C.dev, (VkDescriptorSetLayout)h, NULL); break;
      case O_MEM: vkFreeMemory(C.dev, (VkDeviceMemory)h, NULL); break;
      }
   }
   vkResetDescriptorPool(C.dev, C.dpool, 0);
}

/* ---------------------------------------------------------------------------------------------- */
/* Resources */

static uint32_t
mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer)
{
   for (int pass = 0; pass < 2; pass++)
      for (uint32_t i = 0; i < C.mem.memoryTypeCount; i++) {
         const VkMemoryPropertyFlags need = pass ? want : want | prefer;
         if ((bits & (1u << i)) && (C.mem.memoryTypes[i].propertyFlags & need) == need)
            return i;
      }
   return UINT32_MAX;
}

static bool
alloc_bind(VkMemoryRequirements req, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer,
           VkDeviceMemory *m)
{
   const uint32_t t = mem_type(req.memoryTypeBits, want, prefer);
   if (t == UINT32_MAX)
      return failf("no memory type for 0x%x", want);
   VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = t};
   CHECK(vkAllocateMemory(C.dev, &ai, NULL, m));
   track(O_MEM, (uint64_t)*m);
   return true;
}

struct buf {
   VkBuffer b;
   void *map; /* host-visible buffers only */
   VkDeviceSize size;
};

/* host: host-visible + coherent (device-local preferred, as on UMA phones); else device-local. */
static bool
buf_create(struct buf *b, VkDeviceSize size, VkBufferUsageFlags usage, bool host)
{
   memset(b, 0, sizeof(*b));
   b->size = size;
   VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   CHECK(vkCreateBuffer(C.dev, &ci, NULL, &b->b));
   track(O_BUF, (uint64_t)b->b);
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(C.dev, b->b, &req);
   VkDeviceMemory m;
   if (host) {
      if (!alloc_bind(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &m))
         return false;
   } else if (!alloc_bind(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, &m)) {
      return false;
   }
   CHECK(vkBindBufferMemory(C.dev, b->b, m, 0));
   if (host)
      CHECK(vkMapMemory(C.dev, m, 0, VK_WHOLE_SIZE, 0, &b->map));
   return true;
}

struct img {
   VkImage i;
   VkImageView v; /* whole image */
   VkFormat f;
   uint32_t w, h, d, mips;
   VkImageAspectFlags aspect;
};

static bool
view_create(VkImageView *v, VkImage i, VkImageViewType type, VkFormat f, VkImageAspectFlags aspect,
            uint32_t base_mip, uint32_t mips)
{
   VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i, .viewType = type,
                               .format = f, .subresourceRange = {aspect, base_mip, mips, 0, 1}};
   CHECK(vkCreateImageView(C.dev, &vi, NULL, v));
   track(O_VIEW, (uint64_t)*v);
   return true;
}

static bool
img_create(struct img *im, VkImageType type, VkFormat f, uint32_t w, uint32_t h, uint32_t d,
           uint32_t mips, VkSampleCountFlagBits samples, VkImageUsageFlags usage)
{
   memset(im, 0, sizeof(*im));
   im->f = f;
   im->w = w;
   im->h = h;
   im->d = d;
   im->mips = mips;
   im->aspect = (f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM) ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                        : VK_IMAGE_ASPECT_COLOR_BIT;
   VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                           .imageType = type,
                           .format = f,
                           .extent = {w, h, d},
                           .mipLevels = mips,
                           .arrayLayers = 1,
                           .samples = samples,
                           .tiling = VK_IMAGE_TILING_OPTIMAL,
                           .usage = usage};
   CHECK(vkCreateImage(C.dev, &ci, NULL, &im->i));
   track(O_IMG, (uint64_t)im->i);
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(C.dev, im->i, &req);
   VkDeviceMemory m;
   if (!alloc_bind(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, &m))
      return false;
   CHECK(vkBindImageMemory(C.dev, im->i, m, 0));
   return view_create(&im->v, im->i, type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, f,
                      im->aspect, 0, mips);
}

static void
barrier_img(VkCommandBuffer cb, const struct img *im, VkImageLayout from, VkImageLayout to,
            VkPipelineStageFlags src_stage, VkAccessFlags src_access, VkPipelineStageFlags dst_stage,
            VkAccessFlags dst_access)
{
   VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                             .srcAccessMask = src_access,
                             .dstAccessMask = dst_access,
                             .oldLayout = from,
                             .newLayout = to,
                             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                             .image = im->i,
                             .subresourceRange = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
   vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

static void
barrier_mem(VkCommandBuffer cb, VkPipelineStageFlags src_stage, VkAccessFlags src_access,
            VkPipelineStageFlags dst_stage, VkAccessFlags dst_access)
{
   VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = src_access, .dstAccessMask = dst_access};
   vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 1, &b, 0, NULL, 0, NULL);
}

/* One-shot command buffer for setup work, waited on. */
static VkCommandBuffer
oneshot_begin(void)
{
   VkCommandBuffer cb;
   VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = C.pool,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   if (vkAllocateCommandBuffers(C.dev, &ai, &cb) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   vkBeginCommandBuffer(cb, &bi);
   return cb;
}

static bool
oneshot_end(VkCommandBuffer cb)
{
   vkEndCommandBuffer(cb);
   VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   CHECK(vkQueueSubmit(C.queue, 1, &si, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(C.queue));
   vkResetCommandPool(C.dev, C.pool, 0);
   return true;
}

/* Size of a w x h level: 4 bytes per texel, or per 4x4 block (8 or 16 bytes) for BCn. */
static VkDeviceSize
level_size(VkFormat f, uint32_t w, uint32_t h, uint32_t d)
{
   if (f == VK_FORMAT_BC7_UNORM_BLOCK || f == VK_FORMAT_BC1_RGB_UNORM_BLOCK)
      return (VkDeviceSize)((w + 3) / 4) * ((h + 3) / 4) * d * (f == VK_FORMAT_BC7_UNORM_BLOCK ? 16 : 8);
   if (f == VK_FORMAT_R32G32B32A32_SFLOAT)
      return (VkDeviceSize)w * h * d * 16;
   return (VkDeviceSize)w * h * d * 4;
}

static VkDeviceSize
chain_size(VkFormat f, uint32_t w, uint32_t h, uint32_t d, uint32_t mips)
{
   VkDeviceSize s = 0;
   for (uint32_t l = 0; l < mips; l++)
      s += level_size(f, MAX2(w >> l, 1u), MAX2(h >> l, 1u), MAX2(d >> l, 1u));
   return s;
}

/* Fill a texture's data: a pattern for RGBA8, valid BC7 mode 6 / BC1 blocks with varied colours,
 * a smooth colour ramp for the float LUT. */
static void
fill_texels(void *dst, VkFormat f, VkDeviceSize size, uint32_t seed)
{
   uint32_t x = seed * 2654435761u + 1;
   if (f == VK_FORMAT_R32G32B32A32_SFLOAT) {
      float *p = dst;
      const VkDeviceSize n = size / 16;
      for (VkDeviceSize i = 0; i < n; i++) {
         p[i * 4 + 0] = (float)(i % 16) / 15.0f;
         p[i * 4 + 1] = (float)((i / 16) % 16) / 15.0f;
         p[i * 4 + 2] = (float)((i / 256) % 16) / 15.0f;
         p[i * 4 + 3] = 1.0f;
      }
      return;
   }
   uint32_t *p = dst;
   for (VkDeviceSize i = 0; i < size / 4; i++) {
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      p[i] = x;
   }
   if (f == VK_FORMAT_BC7_UNORM_BLOCK) {
      uint8_t *b = dst;
      for (VkDeviceSize i = 0; i < size; i += 16)
         b[i] = 0x40; /* mode 6 */
   }
}

/* Upload a full mip chain from a host buffer into a SAMPLED|TRANSFER_DST image and leave it in
 * SHADER_READ_ONLY_OPTIMAL. Recorded into cb; staging must stay alive until it runs. */
static void
record_upload(VkCommandBuffer cb, const struct img *im, const struct buf *staging, VkDeviceSize offset)
{
   barrier_img(cb, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_ACCESS_TRANSFER_WRITE_BIT);
   VkBufferImageCopy r[16];
   for (uint32_t l = 0; l < im->mips; l++) {
      r[l] = (VkBufferImageCopy){.bufferOffset = offset,
                                 .imageSubresource = {im->aspect, l, 0, 1},
                                 .imageExtent = {MAX2(im->w >> l, 1u), MAX2(im->h >> l, 1u), MAX2(im->d >> l, 1u)}};
      offset += level_size(im->f, r[l].imageExtent.width, r[l].imageExtent.height, r[l].imageExtent.depth);
   }
   vkCmdCopyBufferToImage(cb, staging->b, im->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, im->mips, r);
   barrier_img(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT);
}

/* A mipmapped texture with generated contents. */
static bool
texture_create(struct img *im, VkImageType type, VkFormat f, uint32_t w, uint32_t h, uint32_t d,
               uint32_t mips, uint32_t seed)
{
   if (!img_create(im, type, f, w, h, d, mips, VK_SAMPLE_COUNT_1_BIT,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
      return false;
   const VkDeviceSize size = chain_size(f, w, h, d, mips);
   struct buf st;
   if (!buf_create(&st, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
      return false;
   fill_texels(st.map, f, size, seed);
   VkCommandBuffer cb = oneshot_begin();
   record_upload(cb, im, &st, 0);
   return oneshot_end(cb);
}

static uint32_t
mip_count(uint32_t w, uint32_t h)
{
   uint32_t n = 1;
   while ((w | h) >> n)
      n++;
   return n;
}

static bool
sampler_create(VkSampler *s, VkFilter filter, VkSamplerAddressMode mode, bool aniso)
{
   VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                             .magFilter = filter,
                             .minFilter = filter,
                             .mipmapMode = filter == VK_FILTER_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                      : VK_SAMPLER_MIPMAP_MODE_NEAREST,
                             .addressModeU = mode,
                             .addressModeV = mode,
                             .addressModeW = mode,
                             .anisotropyEnable = aniso && C.aniso,
                             .maxAnisotropy = 8.0f,
                             .maxLod = VK_LOD_CLAMP_NONE};
   CHECK(vkCreateSampler(C.dev, &ci, NULL, s));
   track(O_SAMPLER, (uint64_t)*s);
   return true;
}

/* ---------------------------------------------------------------------------------------------- */
/* Geometry and math */

struct vtx {
   float pos[3], nrm[3], uv[2];
};

struct mesh {
   struct buf vb, ib;
   uint32_t nidx;
};

/* UV sphere with stacks x slices quads, uploaded to device-local buffers. */
static bool
mesh_sphere(struct mesh *m, uint32_t stacks, uint32_t slices)
{
   const uint32_t nv = (stacks + 1) * (slices + 1);
   m->nidx = stacks * slices * 6;
   struct buf st;
   const VkDeviceSize vsize = nv * sizeof(struct vtx), isize = m->nidx * 4;
   if (!buf_create(&st, vsize + isize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true) ||
       !buf_create(&m->vb, vsize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false) ||
       !buf_create(&m->ib, isize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false))
      return false;
   struct vtx *v = st.map;
   for (uint32_t i = 0; i <= stacks; i++)
      for (uint32_t j = 0; j <= slices; j++) {
         const float th = (float)M_PI * i / stacks, ph = 2.0f * (float)M_PI * j / slices;
         struct vtx *p = &v[i * (slices + 1) + j];
         p->nrm[0] = sinf(th) * cosf(ph);
         p->nrm[1] = cosf(th);
         p->nrm[2] = sinf(th) * sinf(ph);
         memcpy(p->pos, p->nrm, sizeof(p->pos));
         p->uv[0] = (float)j / slices;
         p->uv[1] = (float)i / stacks;
      }
   uint32_t *idx = (uint32_t *)((char *)st.map + vsize);
   for (uint32_t i = 0, k = 0; i < stacks; i++)
      for (uint32_t j = 0; j < slices; j++) {
         const uint32_t a = i * (slices + 1) + j, b = a + slices + 1;
         idx[k++] = a;
         idx[k++] = b;
         idx[k++] = a + 1;
         idx[k++] = a + 1;
         idx[k++] = b;
         idx[k++] = b + 1;
      }
   VkCommandBuffer cb = oneshot_begin();
   VkBufferCopy cv = {0, 0, vsize}, ci = {vsize, 0, isize};
   vkCmdCopyBuffer(cb, st.b, m->vb.b, 1, &cv);
   vkCmdCopyBuffer(cb, st.b, m->ib.b, 1, &ci);
   barrier_mem(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
               VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT);
   return oneshot_end(cb);
}

/* Column-major 4x4. */
typedef struct {
   float m[16];
} mat4;

static mat4
mat_mul(mat4 a, mat4 b)
{
   mat4 r;
   for (int c = 0; c < 4; c++)
      for (int row = 0; row < 4; row++) {
         float s = 0;
         for (int k = 0; k < 4; k++)
            s += a.m[k * 4 + row] * b.m[c * 4 + k];
         r.m[c * 4 + row] = s;
      }
   return r;
}

/* Vulkan clip space: y down, depth 0..1. Camera at the origin looking down -z. */
static mat4
mat_proj(float fovy, float aspect, float zn, float zf)
{
   const float f = 1.0f / tanf(fovy * 0.5f);
   mat4 r = {{0}};
   r.m[0] = f / aspect;
   r.m[5] = -f;
   r.m[10] = zf / (zn - zf);
   r.m[11] = -1.0f;
   r.m[14] = zn * zf / (zn - zf);
   return r;
}

static mat4
mat_model(float x, float y, float z, float s)
{
   mat4 r = {{0}};
   r.m[0] = r.m[5] = r.m[10] = s;
   r.m[12] = x;
   r.m[13] = y;
   r.m[14] = z;
   r.m[15] = 1;
   return r;
}

/* General inverse (cofactors). */
static mat4
mat_inverse(mat4 a)
{
   const float *m = a.m;
   mat4 r;
   float *o = r.m;
   o[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
          m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
   o[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
          m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
   o[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
          m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
   o[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
           m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
   o[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
          m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
   o[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
          m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
   o[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
          m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
   o[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
           m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
   o[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
          m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
   o[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
          m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
   o[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
           m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
   o[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
           m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
   o[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
          m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
   o[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
          m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
   o[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
           m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
   o[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
           m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
   float det = m[0] * o[0] + m[1] * o[4] + m[2] * o[8] + m[3] * o[12];
   det = det != 0 ? 1.0f / det : 0;
   for (int i = 0; i < 16; i++)
      o[i] *= det;
   return r;
}

/* Per-draw uniform slot (scene.vert's Obj), 256 bytes apart. */
#define OBJ_SLOT 256
struct obj_ubo {
   mat4 mvp, world;
   float color[4];
};

struct push {
   float tint[4];
   uint32_t material, pad[3];
};

/* Object i of a scene: a grid of spheres in front of the camera, several layers deep. */
static void
object_ubo(struct obj_ubo *o, const mat4 *proj, uint32_t i, uint32_t frame, float size)
{
   const float x = (float)(i % 48) - 23.5f, y = (float)((i / 48) % 24) - 11.5f;
   const float z = -18.0f - (float)(i / (48 * 24)) * 2.0f;
   const float wob = sinf((float)(frame + i) * 0.05f) * 0.2f;
   o->world = mat_model(x * 0.9f + wob, y * 0.9f, z, size);
   o->mvp = mat_mul(*proj, o->world);
   o->color[0] = o->color[1] = o->color[2] = o->color[3] = 1.0f;
}

/* ---------------------------------------------------------------------------------------------- */
/* Pipelines */

static bool
shader_create(VkShaderModule *m, const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
   CHECK(vkCreateShaderModule(C.dev, &ci, NULL, m));
   return true;
}
#define SHADER(m, name) shader_create(m, name, sizeof(name))

static bool
dsl_create(VkDescriptorSetLayout *l, const VkDescriptorType *types, const VkShaderStageFlags *stages, uint32_t n)
{
   VkDescriptorSetLayoutBinding b[8];
   for (uint32_t i = 0; i < n; i++)
      b[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, stages[i]};
   VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n,
                                         .pBindings = b};
   CHECK(vkCreateDescriptorSetLayout(C.dev, &ci, NULL, l));
   track(O_DSL, (uint64_t)*l);
   return true;
}

static bool
layout_create(VkPipelineLayout *pl, VkDescriptorSetLayout dsl, VkShaderStageFlags pc_stages, uint32_t pc_size)
{
   VkPushConstantRange pc = {pc_stages, 0, pc_size};
   VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                    .pSetLayouts = &dsl, .pushConstantRangeCount = pc_size ? 1 : 0,
                                    .pPushConstantRanges = &pc};
   CHECK(vkCreatePipelineLayout(C.dev, &ci, NULL, pl));
   track(O_LAYOUT, (uint64_t)*pl);
   return true;
}

static bool
set_alloc(VkDescriptorSet *s, VkDescriptorSetLayout l)
{
   VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = C.dpool,
                                     .descriptorSetCount = 1, .pSetLayouts = &l};
   CHECK(vkAllocateDescriptorSets(C.dev, &ai, s));
   return true;
}

/* Descriptor writes: up to 8 bindings, given in order 0..n-1. */
struct dw {
   VkDescriptorType type;
   VkBuffer buf;
   VkDeviceSize range;
   VkSampler sampler;
   VkImageView view;
   VkImageLayout layout;
};

static void
set_write(VkDescriptorSet s, const struct dw *d, uint32_t n)
{
   VkWriteDescriptorSet w[8];
   VkDescriptorBufferInfo bi[8];
   VkDescriptorImageInfo ii[8];
   for (uint32_t i = 0; i < n; i++) {
      w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s, .dstBinding = i,
                                    .descriptorCount = 1, .descriptorType = d[i].type};
      if (d[i].buf) {
         bi[i] = (VkDescriptorBufferInfo){d[i].buf, 0, d[i].range ? d[i].range : VK_WHOLE_SIZE};
         w[i].pBufferInfo = &bi[i];
      } else {
         ii[i] = (VkDescriptorImageInfo){d[i].sampler, d[i].view, d[i].layout};
         w[i].pImageInfo = &ii[i];
      }
   }
   vkUpdateDescriptorSets(C.dev, n, w, 0, NULL);
}

struct gfx_desc {
   const uint32_t *vs, *fs;
   size_t vs_size, fs_size;
   VkPipelineLayout layout;
   VkFormat color[4];
   uint32_t ncolor;
   VkFormat depth; /* UNDEFINED = none */
   VkSampleCountFlagBits samples;
   bool vertex_input, depth_test, blend;
   int32_t alu;
   uint32_t seed;
};

static bool
gfx_create(VkPipeline *p, const struct gfx_desc *d)
{
   VkShaderModule vs, fs;
   if (!shader_create(&vs, d->vs, d->vs_size) || !shader_create(&fs, d->fs, d->fs_size))
      return false;
   const uint32_t spec_data[2] = {(uint32_t)d->alu, d->seed};
   const VkSpecializationMapEntry spec_map[2] = {{0, 0, 4}, {1, 4, 4}};
   const VkSpecializationInfo spec = {2, spec_map, sizeof(spec_data), spec_data};
   VkPipelineShaderStageCreateInfo st[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs,
       .pName = "main"},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs,
       .pName = "main", .pSpecializationInfo = d->alu ? &spec : NULL},
   };
   const VkVertexInputBindingDescription vb = {0, sizeof(struct vtx), VK_VERTEX_INPUT_RATE_VERTEX};
   const VkVertexInputAttributeDescription va[3] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12}, {2, 0, VK_FORMAT_R32G32_SFLOAT, 24}};
   VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   if (d->vertex_input) {
      vi.vertexBindingDescriptionCount = 1;
      vi.pVertexBindingDescriptions = &vb;
      vi.vertexAttributeDescriptionCount = 3;
      vi.pVertexAttributeDescriptions = va;
   }
   VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                           .viewportCount = 1, .scissorCount = 1};
   VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                .cullMode = d->vertex_input ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE,
                                                .frontFace = VK_FRONT_FACE_CLOCKWISE,
                                                .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                              .rasterizationSamples = d->samples ? d->samples : VK_SAMPLE_COUNT_1_BIT};
   VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                               .depthTestEnable = d->depth_test,
                                               .depthWriteEnable = d->depth_test && !d->blend,
                                               .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL};
   VkPipelineColorBlendAttachmentState cba[4];
   for (uint32_t i = 0; i < 4; i++)
      cba[i] = (VkPipelineColorBlendAttachmentState){
         .blendEnable = d->blend,
         .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
         .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
         .colorBlendOp = VK_BLEND_OP_ADD,
         .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
         .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
         .alphaBlendOp = VK_BLEND_OP_ADD,
         .colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                             .attachmentCount = d->ncolor, .pAttachments = cba};
   const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                          .dynamicStateCount = 2, .pDynamicStates = dyn};
   VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                       .colorAttachmentCount = d->ncolor, .pColorAttachmentFormats = d->color,
                                       .depthAttachmentFormat = d->depth};
   VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                      .pNext = &ri,
                                      .stageCount = 2,
                                      .pStages = st,
                                      .pVertexInputState = &vi,
                                      .pInputAssemblyState = &ia,
                                      .pViewportState = &vp,
                                      .pRasterizationState = &rs,
                                      .pMultisampleState = &ms,
                                      .pDepthStencilState = &ds,
                                      .pColorBlendState = &cb,
                                      .pDynamicState = &dy,
                                      .layout = d->layout};
   VkResult r = vkCreateGraphicsPipelines(C.dev, VK_NULL_HANDLE, 1, &ci, NULL, p);
   vkDestroyShaderModule(C.dev, vs, NULL);
   vkDestroyShaderModule(C.dev, fs, NULL);
   CHECK(r);
   track(O_PIPE, (uint64_t)*p);
   return true;
}
#define GFX_SHADERS(d, v, f) ((d).vs = v, (d).vs_size = sizeof(v), (d).fs = f, (d).fs_size = sizeof(f))

static bool
compute_create(VkPipeline *p, VkPipelineLayout layout, const uint32_t *code, size_t size)
{
   VkShaderModule m;
   if (!shader_create(&m, code, size))
      return false;
   VkComputePipelineCreateInfo ci = {
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = m, .pName = "main"},
      .layout = layout};
   VkResult r = vkCreateComputePipelines(C.dev, VK_NULL_HANDLE, 1, &ci, NULL, p);
   vkDestroyShaderModule(C.dev, m, NULL);
   CHECK(r);
   track(O_PIPE, (uint64_t)*p);
   return true;
}

static void
set_viewport(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
   VkViewport v = {(float)x, (float)y, (float)w, (float)h, 0.0f, 1.0f};
   VkRect2D s = {{(int32_t)x, (int32_t)y}, {w, h}};
   vkCmdSetViewport(cb, 0, 1, &v);
   vkCmdSetScissor(cb, 0, 1, &s);
}

/* Begin dynamic rendering, clearing every attachment. resolve: single-sample targets for the
 * colour attachments (MSAA). */
/* Experiment toggles, read from the environment so they reach every driver alike (run.sh
 * driver@GB_X=1): each removes one part of a scenario's work, and the time saved, compared between
 * drivers, shows which part a gap comes from. Results are wrong with them; timings are not.
 *   GB_RTT_NOCOPY       rtt: no buffer copy + barrier before each pass
 *   GB_RTT_KEEP         rtt: render targets keep their contents (no UNDEFINED transition)
 *   GB_RTT_LOAD         rtt: load instead of clear at the start of each pass
 *   GB_RTT_NOREAD       rtt: no attachment-to-texture barrier at the end of each pass
 *   GB_RTT_NODRAW       rtt: the passes without their 8 draws (pass overhead alone)
 *   GB_POST_SKIP=bits   deferred post: 1 no LUT sample, 2 no HDR read, 4 no bloom read
 *   GB_POST_HDR_NEAREST deferred post: sample the HDR target nearest (same texels, no filtering)
 *   GB_BLOOM_NOBARRIER  deferred: no barrier between the bloom dispatches (the last one stays) */
static bool
gb_flag(const char *name)
{
   const char *v = getenv(name);
   return v && v[0] && v[0] != '0';
}

static VkAttachmentLoadOp color_load_op = VK_ATTACHMENT_LOAD_OP_CLEAR;

static void
begin_rendering(VkCommandBuffer cb, const struct img *const *color, uint32_t ncolor, const struct img *depth,
                const struct img *const *resolve, uint32_t w, uint32_t h)
{
   VkRenderingAttachmentInfo ca[4], da;
   for (uint32_t i = 0; i < ncolor; i++)
      ca[i] = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                          .imageView = color[i]->v,
                                          .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                          .resolveMode = resolve ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE,
                                          .resolveImageView = resolve ? resolve[i]->v : VK_NULL_HANDLE,
                                          .resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                          .loadOp = color_load_op,
                                          .storeOp = resolve ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                                             : VK_ATTACHMENT_STORE_OP_STORE};
   if (depth)
      da = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                       .imageView = depth->v,
                                       .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                       .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                       .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                       .clearValue = {.depthStencil = {1.0f, 0}}};
   VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO,
                         .renderArea = {{0, 0}, {w, h}},
                         .layerCount = 1,
                         .colorAttachmentCount = ncolor,
                         .pColorAttachments = ca,
                         .pDepthAttachment = depth ? &da : NULL};
   vkCmdBeginRendering(cb, &ri);
}

/* Render targets are rewritten every frame: discard (UNDEFINED) after the previous frame's
 * readers, which run on the same queue. */
#define RT_PREV_STAGES                                                                             \
   (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |       \
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)

static void
rt_begin_color(VkCommandBuffer cb, const struct img *im)
{
   barrier_img(cb, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, RT_PREV_STAGES, 0,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
}

static void
rt_begin_depth(VkCommandBuffer cb, const struct img *im)
{
   barrier_img(cb, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               0, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
}

static void
rt_color_to_read(VkCommandBuffer cb, const struct img *im, VkPipelineStageFlags readers)
{
   barrier_img(cb, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, readers,
               VK_ACCESS_SHADER_READ_BIT);
}

/* ---------------------------------------------------------------------------------------------- */
/* Scenario harness */

#define MAX_PASSES 8
#define FRAMES_IN_FLIGHT 2

struct frame_ctx {
   VkCommandBuffer cb;
   uint32_t frame, slot;
   VkQueryPool qp;
   uint32_t nts;
};

/* Marks the end of a pass (timestamp after everything recorded so far). */
static void
pass_end(struct frame_ctx *f)
{
   vkCmdWriteTimestamp(f->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f->qp, f->nts++);
}

struct scenario {
   const char *name, *what;
   const char *passes[MAX_PASSES]; /* one name per pass_end() */
   bool (*setup)(void);
   void (*record)(struct frame_ctx *f);
   bool (*custom)(void);  /* instead of the frame loop */
   uint32_t draws;        /* per frame, for the per-draw CPU figure */
};

static int
cmp_double(const void *a, const void *b)
{
   const double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y;
}

static void
report(const char *scen, const char *metric, double *v, uint32_t n, const char *unit)
{
   if (!n)
      return;
   qsort(v, n, sizeof(*v), cmp_double);
   const double med = v[n / 2], p10 = v[n / 10], p90 = v[(n * 9) / 10 < n ? (n * 9) / 10 : n - 1];
   printf("  %-22s %10.3f %s  (p10 %.3f, p90 %.3f)\n", metric, med, unit, p10, p90);
   printf("CSV,%s,%s,%.4f,%.4f,%.4f\n", scen, metric, med, p10, p90);
}

static bool
run_frames(const struct scenario *s)
{
   VkCommandPool pools[FRAMES_IN_FLIGHT];
   VkCommandBuffer cbs[FRAMES_IN_FLIGHT];
   VkFence fences[FRAMES_IN_FLIGHT];
   VkQueryPool qps[FRAMES_IN_FLIGHT];
   bool pending[FRAMES_IN_FLIGHT] = {0};
   uint32_t pending_frame[FRAMES_IN_FLIGHT] = {0};
   uint32_t npasses = 0;
   while (npasses < MAX_PASSES && s->passes[npasses])
      npasses++;

   for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; i++) {
      VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                     .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = C.qf};
      CHECK(vkCreateCommandPool(C.dev, &pci, NULL, &pools[i]));
      VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pools[i],
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      CHECK(vkAllocateCommandBuffers(C.dev, &ai, &cbs[i]));
      VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      CHECK(vkCreateFence(C.dev, &fci, NULL, &fences[i]));
      VkQueryPoolCreateInfo qci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                   .queryCount = MAX_PASSES + 1};
      CHECK(vkCreateQueryPool(C.dev, &qci, NULL, &qps[i]));
   }

   const uint32_t total = C.warmup + C.frames;
   double *rec = calloc(C.frames, sizeof(double)), *sub = calloc(C.frames, sizeof(double));
   double *gpu = calloc(C.frames, sizeof(double)), *pass = calloc((size_t)C.frames * MAX_PASSES, sizeof(double));
   double mhz_sum = 0, t_first = 0, t_last = 0;
   uint32_t ngpu = 0, nmhz = 0;
   bool ok = true;

   for (uint32_t frame = 0; frame < total + FRAMES_IN_FLIGHT && ok; frame++) {
      const uint32_t slot = frame % FRAMES_IN_FLIGHT;
      if (pending[slot]) {
         if (vkWaitForFences(C.dev, 1, &fences[slot], VK_TRUE, 10ull * 1000 * 1000 * 1000) != VK_SUCCESS) {
            ok = failf("frame %u: fence wait failed (GPU hang?)", pending_frame[slot]);
            break;
         }
         const uint32_t done = pending_frame[slot];
         if (done == C.warmup)
            t_first = now_ms();
         if (done == total - 1)
            t_last = now_ms();
         if (done >= C.warmup) {
            uint64_t ts[MAX_PASSES + 1];
            if (vkGetQueryPoolResults(C.dev, qps[slot], 0, npasses + 1, sizeof(ts), ts, 8,
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
               const double period = C.props.limits.timestampPeriod * 1e-6;
               for (uint32_t p = 0; p < npasses; p++)
                  pass[(size_t)p * C.frames + ngpu] = ((ts[p + 1] - ts[p]) & C.ts_mask) * period;
               gpu[ngpu++] = ((ts[npasses] - ts[0]) & C.ts_mask) * period;
            }
         }
         pending[slot] = false;
      }
      if (frame >= total)
         continue;

      const double t0 = now_ms();
      vkResetCommandPool(C.dev, pools[slot], 0);
      VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      vkBeginCommandBuffer(cbs[slot], &bi);
      vkCmdResetQueryPool(cbs[slot], qps[slot], 0, MAX_PASSES + 1);
      struct frame_ctx f = {cbs[slot], frame, slot, qps[slot], 0};
      vkCmdWriteTimestamp(f.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, f.qp, f.nts++);
      s->record(&f);
      vkEndCommandBuffer(cbs[slot]);
      const double t1 = now_ms();
      vkResetFences(C.dev, 1, &fences[slot]);
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cbs[slot]};
      if (vkQueueSubmit(C.queue, 1, &si, fences[slot]) != VK_SUCCESS) {
         ok = failf("frame %u: vkQueueSubmit failed", frame);
         break;
      }
      const double t2 = now_ms();
      pending[slot] = true;
      pending_frame[slot] = frame;
      if (f.nts != npasses + 1) {
         ok = failf("scenario recorded %u passes, declares %u", f.nts - 1, npasses);
         break;
      }
      if (frame >= C.warmup) {
         rec[frame - C.warmup] = t1 - t0;
         sub[frame - C.warmup] = t2 - t1;
         const double mhz = gpu_mhz();
         if (mhz > 0) {
            mhz_sum += mhz;
            nmhz++;
         }
      }
   }
   vkDeviceWaitIdle(C.dev);

   if (ok) {
      report(s->name, "cpu_record_ms", rec, C.frames, "ms");
      if (s->draws) {
         double *pd = calloc(C.frames, sizeof(double));
         for (uint32_t i = 0; i < C.frames; i++)
            pd[i] = rec[i] * 1000.0 / s->draws;
         report(s->name, "cpu_us_per_draw", pd, C.frames, "us");
         free(pd);
      }
      report(s->name, "cpu_submit_ms", sub, C.frames, "ms");
      report(s->name, "gpu_ms", gpu, ngpu, "ms");
      for (uint32_t p = 0; p < npasses && npasses > 1; p++) {
         char name[64];
         snprintf(name, sizeof(name), "gpu_%s_ms", s->passes[p]);
         report(s->name, name, &pass[(size_t)p * C.frames], ngpu, "ms");
      }
      double frame_ms = C.frames > 1 && t_last > t_first ? (t_last - t_first) / (C.frames - 1) : 0;
      printf("  %-22s %10.3f ms\nCSV,%s,frame_ms,%.4f,%.4f,%.4f\n", "frame_ms (throughput)", frame_ms, s->name,
             frame_ms, frame_ms, frame_ms);
      if (nmhz)
         printf("  %-22s %10.0f MHz\nCSV,%s,gpu_mhz,%.1f,%.1f,%.1f\n", "gpu clock (mean)", mhz_sum / nmhz, s->name,
                mhz_sum / nmhz, mhz_sum / nmhz, mhz_sum / nmhz);
   }

   for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; i++) {
      vkDestroyQueryPool(C.dev, qps[i], NULL);
      vkDestroyFence(C.dev, fences[i], NULL);
      vkDestroyCommandPool(C.dev, pools[i], NULL);
   }
   free(rec);
   free(sub);
   free(gpu);
   free(pass);
   return ok;
}

/* ---------------------------------------------------------------------------------------------- */
/* Shared scene resources (draws, markers, msaa, rtt) */

#define NTEX  16
#define NMATS 64
#define NPIPE 8

static struct {
   struct mesh small, big;
   struct img tex[NTEX], nmap[NTEX];
   VkSampler samp;
   VkDescriptorSetLayout dsl;
   VkPipelineLayout layout;
   VkDescriptorSet mats[NMATS];
   struct buf ubo[FRAMES_IN_FLIGHT]; /* per-object slots, rewritten every frame */
   uint32_t ubo_slots;
   mat4 proj;
} S;

/* Textures (BC7 albedo / BC1 normal maps where the GPU takes them, else RGBA8), meshes, the scene
 * descriptor layout {dynamic UBO, albedo, normal map} and NMATS material sets. */
static bool
scene_common(uint32_t ubo_slots)
{
   if (!mesh_sphere(&S.small, 12, 16) || !mesh_sphere(&S.big, 32, 48))
      return false;
   for (uint32_t i = 0; i < NTEX; i++) {
      const VkFormat af = C.has_bc7 ? VK_FORMAT_BC7_UNORM_BLOCK : VK_FORMAT_R8G8B8A8_UNORM;
      const VkFormat nf = C.has_bc1 ? VK_FORMAT_BC1_RGB_UNORM_BLOCK : VK_FORMAT_R8G8B8A8_UNORM;
      if (!texture_create(&S.tex[i], VK_IMAGE_TYPE_2D, af, 256, 256, 1, mip_count(256, 256), i) ||
          !texture_create(&S.nmap[i], VK_IMAGE_TYPE_2D, nf, 256, 256, 1, mip_count(256, 256), 100 + i))
         return false;
   }
   if (!sampler_create(&S.samp, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT, true))
      return false;
   const VkDescriptorType t[3] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
   const VkShaderStageFlags st[3] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                     VK_SHADER_STAGE_FRAGMENT_BIT};
   if (!dsl_create(&S.dsl, t, st, 3) ||
       !layout_create(&S.layout, S.dsl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                      sizeof(struct push)))
      return false;
   S.ubo_slots = ubo_slots;
   for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; i++)
      if (!buf_create(&S.ubo[i], (VkDeviceSize)ubo_slots * OBJ_SLOT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true))
         return false;
   /* The sets point at slot buffer 0 or 1 by index parity; a set per material and frame slot. */
   for (uint32_t i = 0; i < NMATS; i++) {
      if (!set_alloc(&S.mats[i], S.dsl))
         return false;
      const struct dw d[3] = {
         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, S.ubo[i % FRAMES_IN_FLIGHT].b, sizeof(struct obj_ubo)},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = S.samp, .view = S.tex[i % NTEX].v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = S.samp, .view = S.nmap[(i * 7) % NTEX].v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      };
      set_write(S.mats[i], d, 3);
   }
   S.proj = mat_proj(1.0f, (float)C.w / C.h, 0.5f, 200.0f);
   return true;
}

/* Material set for frame slot `slot`: the sets alternate between the two UBO buffers. */
static VkDescriptorSet
mat_set(uint32_t mat, uint32_t slot)
{
   return S.mats[((mat / FRAMES_IN_FLIGHT) * FRAMES_IN_FLIGHT + slot) % NMATS];
}

/* The DXVK / shadPS4 per-draw pattern: per-object UBO data written by the CPU, a descriptor set
 * bind with a dynamic offset on every draw (a new material every 4), push constants, viewport
 * and scissor set again (same values), vertex/index buffers rebound every 16 draws, a pipeline
 * change every 50. */
static void
record_draw_storm(VkCommandBuffer cb, uint32_t frame, uint32_t slot, uint32_t ndraws, const VkPipeline *pipes,
                  uint32_t npipes, uint32_t w, uint32_t h, const struct buf *marker)
{
   struct obj_ubo *ubo = S.ubo[slot].map;
   for (uint32_t i = 0; i < ndraws; i++) {
      if (i % 50 == 0)
         vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[(i / 50) % npipes]);
      if (i % 16 == 0) {
         const struct mesh *m = (i / 16) % 4 == 3 ? &S.big : &S.small;
         const VkDeviceSize off = 0;
         vkCmdBindVertexBuffers(cb, 0, 1, &m->vb.b, &off);
         vkCmdBindIndexBuffer(cb, m->ib.b, 0, VK_INDEX_TYPE_UINT32);
      }
      const uint32_t s = i % S.ubo_slots;
      object_ubo((struct obj_ubo *)((char *)ubo + (size_t)s * OBJ_SLOT), &S.proj, i, frame, 0.45f);
      const uint32_t dyn = s * OBJ_SLOT;
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S.layout, 0, 1, &(VkDescriptorSet){mat_set(i / 4, slot)},
                              1, &dyn);
      const struct push pc = {{1.0f, 0.9f, 0.8f, (i % 50) < 25 ? 1.0f : 0.6f}, i};
      vkCmdPushConstants(cb, S.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
      set_viewport(cb, 0, 0, w, h);
      const uint32_t nidx = (i / 16) % 4 == 3 ? S.big.nidx : S.small.nidx;
      vkCmdDrawIndexed(cb, nidx, 1, 0, 0, 0);
      if (marker)
         vkCmdWriteBufferMarkerAMD(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, marker->b, (i % 1024) * 4, frame * 65536 + i);
   }
}

/* ---------------------------------------------------------------------------------------------- */
/* draws / markers: CPU-bound draw storm into RGBA8 + D32 */

static struct {
   struct img color, depth;
   VkPipeline pipes[NPIPE];
   struct buf marker;
   uint32_t ndraws;
} D;

static bool
setup_forward_pipes(VkPipeline *pipes, uint32_t n, VkSampleCountFlagBits samples)
{
   for (uint32_t i = 0; i < n; i++) {
      struct gfx_desc d = {.layout = S.layout,
                           .color = {VK_FORMAT_R8G8B8A8_UNORM},
                           .ncolor = 1,
                           .depth = VK_FORMAT_D32_SFLOAT,
                           .samples = samples,
                           .vertex_input = true,
                           .depth_test = true,
                           .blend = i % 4 == 3,
                           .alu = 2 + (int32_t)(i % 4) * 2};
      GFX_SHADERS(d, spv_scene_vert, spv_forward_frag);
      if (!gfx_create(&pipes[i], &d))
         return false;
   }
   return true;
}

static bool
setup_draws_common(void)
{
   D.ndraws = scaled(4000);
   if (!scene_common(D.ndraws) ||
       !img_create(&D.color, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
       !img_create(&D.depth, VK_IMAGE_TYPE_2D, VK_FORMAT_D32_SFLOAT, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
      return false;
   return setup_forward_pipes(D.pipes, NPIPE, VK_SAMPLE_COUNT_1_BIT);
}

static bool
setup_draws(void)
{
   return setup_draws_common();
}

static bool
setup_markers(void)
{
   if (!C.has_marker)
      return failf("SKIP: no VK_AMD_buffer_marker");
   return setup_draws_common() &&
          buf_create(&D.marker, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
}

static void
record_draws_impl(struct frame_ctx *f, bool markers)
{
   const struct img *c[1] = {&D.color};
   rt_begin_color(f->cb, &D.color);
   rt_begin_depth(f->cb, &D.depth);
   begin_rendering(f->cb, c, 1, &D.depth, NULL, C.w, C.h);
   record_draw_storm(f->cb, f->frame, f->slot, D.ndraws, D.pipes, NPIPE, C.w, C.h, markers ? &D.marker : NULL);
   vkCmdEndRendering(f->cb);
   pass_end(f);
}

static void
record_draws(struct frame_ctx *f)
{
   record_draws_impl(f, false);
}

static void
record_markers(struct frame_ctx *f)
{
   record_draws_impl(f, true);
}

/* ---------------------------------------------------------------------------------------------- */
/* msaa: draw storm into 4x MSAA colour + depth, resolved at the end of the pass */

static struct {
   struct img color, depth, resolve;
   VkPipeline pipes[NPIPE];
   uint32_t ndraws;
} M;

static bool
setup_msaa(void)
{
   const VkSampleCountFlags ok = C.props.limits.framebufferColorSampleCounts &
                                 C.props.limits.framebufferDepthSampleCounts;
   if (!(ok & VK_SAMPLE_COUNT_4_BIT))
      return failf("SKIP: no 4x MSAA");
   M.ndraws = scaled(1500);
   if (!scene_common(M.ndraws) ||
       !img_create(&M.color, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_4_BIT,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) ||
       !img_create(&M.depth, VK_IMAGE_TYPE_2D, VK_FORMAT_D32_SFLOAT, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_4_BIT,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
       !img_create(&M.resolve, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
      return false;
   return setup_forward_pipes(M.pipes, NPIPE, VK_SAMPLE_COUNT_4_BIT);
}

static void
record_msaa(struct frame_ctx *f)
{
   const struct img *c[1] = {&M.color}, *r[1] = {&M.resolve};
   rt_begin_color(f->cb, &M.color);
   rt_begin_color(f->cb, &M.resolve);
   rt_begin_depth(f->cb, &M.depth);
   begin_rendering(f->cb, c, 1, &M.depth, r, C.w, C.h);
   record_draw_storm(f->cb, f->frame, f->slot, M.ndraws, M.pipes, NPIPE, C.w, C.h, NULL);
   vkCmdEndRendering(f->cb);
   pass_end(f);
}

/* ---------------------------------------------------------------------------------------------- */
/* deferred: G-buffer, tiled lighting, auto exposure, bloom, tonemap + 3D LUT */

#define BLOOM_MIPS 6
#define NLIGHTS    64

static struct {
   struct img g[4], depth, hdr, bloom, lut, out;
   bool nobarrier;
   VkImageView bloom_mip[BLOOM_MIPS];
   VkPipeline gpipe[4], light, lum_pipe, down, up, tonemap;
   VkDescriptorSetLayout light_dsl, comp_dsl, post_dsl;
   VkPipelineLayout light_layout, comp_layout, post_layout;
   VkDescriptorSet light_set, lum_set, down_set[BLOOM_MIPS], up_set[BLOOM_MIPS], post_set;
   struct buf lights, lum;
   VkSampler nearest, linear_clamp;
   uint32_t ndraws;
} F;

struct lights_ubo {
   mat4 inv_vp;
   float cam[4];
   float pos_rad[NLIGHTS][4];
   float col[NLIGHTS][4];
};

static bool
setup_deferred(void)
{
   F.nobarrier = gb_flag("GB_BLOOM_NOBARRIER");
   F.ndraws = scaled(500);
   if (!scene_common(F.ndraws))
      return false;
   const VkFormat gf[4] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R16G16_SFLOAT};
   const VkImageUsageFlags rt = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
   for (uint32_t i = 0; i < 4; i++)
      if (!img_create(&F.g[i], VK_IMAGE_TYPE_2D, gf[i], C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT, rt))
         return false;
   const uint32_t bw = MAX2(C.w / 2, 1u), bh = MAX2(C.h / 2, 1u);
   if (!img_create(&F.depth, VK_IMAGE_TYPE_2D, VK_FORMAT_D32_SFLOAT, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
       !img_create(&F.hdr, VK_IMAGE_TYPE_2D, VK_FORMAT_R16G16B16A16_SFLOAT, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT, rt) ||
       !img_create(&F.bloom, VK_IMAGE_TYPE_2D, VK_FORMAT_R16G16B16A16_SFLOAT, bw, bh, 1, BLOOM_MIPS,
                   VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
       !img_create(&F.out, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, C.w, C.h, 1, 1, VK_SAMPLE_COUNT_1_BIT, rt) ||
       !texture_create(&F.lut, VK_IMAGE_TYPE_3D, VK_FORMAT_R32G32B32A32_SFLOAT, 16, 16, 16, 1, 7))
      return false;
   for (uint32_t l = 0; l < BLOOM_MIPS; l++)
      if (!view_create(&F.bloom_mip[l], F.bloom.i, VK_IMAGE_VIEW_TYPE_2D, F.bloom.f, VK_IMAGE_ASPECT_COLOR_BIT, l, 1))
         return false;
   if (!sampler_create(&F.nearest, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false) ||
       !sampler_create(&F.linear_clamp, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false))
      return false;

   /* G-buffer pipelines: 4 variants (2 with alpha-tested-like heavier sampling via ALU spec). */
   for (uint32_t i = 0; i < 4; i++) {
      struct gfx_desc d = {.layout = S.layout,
                           .color = {gf[0], gf[1], gf[2], gf[3]},
                           .ncolor = 4,
                           .depth = VK_FORMAT_D32_SFLOAT,
                           .vertex_input = true,
                           .depth_test = true};
      GFX_SHADERS(d, spv_scene_vert, spv_gbuffer_frag);
      if (!gfx_create(&F.gpipe[i], &d))
         return false;
   }

   /* Lighting: 4 G-buffer textures + depth + light UBO. */
   const VkDescriptorType lt[6] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
   const VkShaderStageFlags fs6[6] = {VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                      VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                      VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   if (!dsl_create(&F.light_dsl, lt, fs6, 6) ||
       !layout_create(&F.light_layout, F.light_dsl, VK_SHADER_STAGE_FRAGMENT_BIT, 16))
      return false;
   {
      struct gfx_desc d = {.layout = F.light_layout, .color = {VK_FORMAT_R16G16B16A16_SFLOAT}, .ncolor = 1};
      GFX_SHADERS(d, spv_fullscreen_vert, spv_light_frag);
      if (!gfx_create(&F.light, &d))
         return false;
   }
   if (!buf_create(&F.lights, sizeof(struct lights_ubo), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true) ||
       !buf_create(&F.lum, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false))
      return false;
   struct lights_ubo *lu = F.lights.map;
   lu->inv_vp = mat_inverse(S.proj);
   lu->cam[0] = lu->cam[1] = lu->cam[2] = 0;
   lu->cam[3] = 1;
   for (uint32_t i = 0; i < NLIGHTS; i++) {
      lu->pos_rad[i][0] = (float)(i % 8) * 5.0f - 17.5f;
      lu->pos_rad[i][1] = (float)(i / 8) * 2.5f - 9.0f;
      lu->pos_rad[i][2] = -16.0f;
      lu->pos_rad[i][3] = 9.0f;
      lu->col[i][0] = 0.5f + 0.5f * sinf((float)i);
      lu->col[i][1] = 0.5f + 0.5f * sinf((float)i * 1.7f);
      lu->col[i][2] = 0.5f + 0.5f * sinf((float)i * 2.3f);
      lu->col[i][3] = 1;
   }
   if (!set_alloc(&F.light_set, F.light_dsl))
      return false;
   {
      struct dw d[6];
      for (uint32_t i = 0; i < 4; i++)
         d[i] = (struct dw){VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.nearest, .view = F.g[i].v,
                            .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      d[4] = (struct dw){VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.nearest, .view = F.depth.v,
                         .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
      d[5] = (struct dw){VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, F.lights.b};
      set_write(F.light_set, d, 6);
   }

   /* Compute: {sampler src, storage image dst, storage buffer}. */
   const VkDescriptorType ct[3] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
   const VkShaderStageFlags cs3[3] = {VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_COMPUTE_BIT,
                                      VK_SHADER_STAGE_COMPUTE_BIT};
   if (!dsl_create(&F.comp_dsl, ct, cs3, 3) ||
       !layout_create(&F.comp_layout, F.comp_dsl, VK_SHADER_STAGE_COMPUTE_BIT, 16) ||
       !compute_create(&F.lum_pipe, F.comp_layout, spv_luminance_comp, sizeof(spv_luminance_comp)) ||
       !compute_create(&F.down, F.comp_layout, spv_bloom_down_comp, sizeof(spv_bloom_down_comp)) ||
       !compute_create(&F.up, F.comp_layout, spv_bloom_up_comp, sizeof(spv_bloom_up_comp)))
      return false;
   /* luminance: hdr -> lum buffer (binding 1 unused but valid: bloom mip 0). */
   if (!set_alloc(&F.lum_set, F.comp_dsl))
      return false;
   {
      const struct dw d[3] = {
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.nearest, .view = F.hdr.v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .view = F.bloom_mip[0], .layout = VK_IMAGE_LAYOUT_GENERAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, F.lum.b},
      };
      set_write(F.lum_set, d, 3);
   }
   /* down l: (l == 0 ? hdr : mip l-1) -> mip l; up l: mip l+1 -> mip l. */
   for (uint32_t l = 0; l < BLOOM_MIPS; l++) {
      if (!set_alloc(&F.down_set[l], F.comp_dsl) || !set_alloc(&F.up_set[l], F.comp_dsl))
         return false;
      const struct dw dd[3] = {
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.linear_clamp, .view = l ? F.bloom_mip[l - 1] : F.hdr.v,
          .layout = l ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .view = F.bloom_mip[l], .layout = VK_IMAGE_LAYOUT_GENERAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, F.lum.b},
      };
      set_write(F.down_set[l], dd, 3);
      const struct dw du[3] = {
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.linear_clamp,
          .view = F.bloom_mip[MIN2(l + 1, BLOOM_MIPS - 1)], .layout = VK_IMAGE_LAYOUT_GENERAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .view = F.bloom_mip[l], .layout = VK_IMAGE_LAYOUT_GENERAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, F.lum.b},
      };
      set_write(F.up_set[l], du, 3);
   }

   /* Tonemap: hdr, bloom mip 0, LUT, lum buffer. */
   const VkDescriptorType pt[4] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
   if (!dsl_create(&F.post_dsl, pt, fs6, 4) ||
       !layout_create(&F.post_layout, F.post_dsl, VK_SHADER_STAGE_FRAGMENT_BIT, 16) ||
       !set_alloc(&F.post_set, F.post_dsl))
      return false;
   {
      /* GB_POST_SKIP drops reads from the tonemap (spec constant 0, see tonemap.frag). */
      const char *skip = getenv("GB_POST_SKIP");
      struct gfx_desc d = {.layout = F.post_layout,
                           .color = {VK_FORMAT_R8G8B8A8_UNORM},
                           .ncolor = 1,
                           .alu = skip ? atoi(skip) & 7 : 0};
      GFX_SHADERS(d, spv_fullscreen_vert, spv_tonemap_frag);
      if (!gfx_create(&F.tonemap, &d))
         return false;
      /* The LUT is sampled linear although Xclipse may not report FILTER_LINEAR for it: that is
       * what the game does (see tonemap.frag). */
      const struct dw dp[4] = {
         /* GB_POST_HDR_NEAREST: same texels (the tonemap samples texel centres), no filtering. */
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          .sampler = gb_flag("GB_POST_HDR_NEAREST") ? F.nearest : F.linear_clamp, .view = F.hdr.v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.linear_clamp, .view = F.bloom_mip[0],
          .layout = VK_IMAGE_LAYOUT_GENERAL},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = F.linear_clamp, .view = F.lut.v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, F.lum.b},
      };
      set_write(F.post_set, dp, 4);
   }
   return true;
}

static void
dispatch_2d(VkCommandBuffer cb, uint32_t w, uint32_t h, uint32_t local)
{
   vkCmdDispatch(cb, (w + local - 1) / local, (h + local - 1) / local, 1);
}

static void
record_deferred(struct frame_ctx *f)
{
   VkCommandBuffer cb = f->cb;

   /* G-buffer */
   const struct img *g[4] = {&F.g[0], &F.g[1], &F.g[2], &F.g[3]};
   for (uint32_t i = 0; i < 4; i++)
      rt_begin_color(cb, &F.g[i]);
   rt_begin_depth(cb, &F.depth);
   begin_rendering(cb, g, 4, &F.depth, NULL, C.w, C.h);
   record_draw_storm(cb, f->frame, f->slot, F.ndraws, F.gpipe, 4, C.w, C.h, NULL);
   vkCmdEndRendering(cb);
   for (uint32_t i = 0; i < 4; i++)
      rt_color_to_read(cb, &F.g[i], VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   barrier_img(cb, &F.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
   pass_end(f);

   /* Lighting: one fullscreen triangle per 128x128 scissor tile. */
   const struct img *h[1] = {&F.hdr};
   rt_begin_color(cb, &F.hdr);
   begin_rendering(cb, h, 1, NULL, NULL, C.w, C.h);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, F.light);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, F.light_layout, 0, 1, &F.light_set, 0, NULL);
   const VkViewport vp = {0, 0, (float)C.w, (float)C.h, 0, 1};
   vkCmdSetViewport(cb, 0, 1, &vp);
   for (uint32_t ty = 0, t = 0; ty < C.h; ty += 128)
      for (uint32_t tx = 0; tx < C.w; tx += 128, t++) {
         const VkRect2D sc = {{(int32_t)tx, (int32_t)ty}, {MIN2(128u, C.w - tx), MIN2(128u, C.h - ty)}};
         vkCmdSetScissor(cb, 0, 1, &sc);
         const struct {
            uint32_t first, count;
            float inv[2];
         } pc = {t * 5, 12, {1.0f / C.w, 1.0f / C.h}};
         vkCmdPushConstants(cb, F.light_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
         vkCmdDraw(cb, 3, 1, 0, 0);
      }
   vkCmdEndRendering(cb);
   rt_color_to_read(cb, &F.hdr, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   pass_end(f);

   /* Auto exposure + bloom (compute). */
   vkCmdFillBuffer(cb, F.lum.b, 0, 8, 0);
   barrier_mem(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
   barrier_img(cb, &F.bloom, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.lum_pipe);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.comp_layout, 0, 1, &F.lum_set, 0, NULL);
   dispatch_2d(cb, (C.w + 3) / 4, (C.h + 3) / 4, 16);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.down);
   for (uint32_t l = 0; l < BLOOM_MIPS; l++) {
      const uint32_t mw = MAX2(F.bloom.w >> l, 1u), mh = MAX2(F.bloom.h >> l, 1u);
      const float pc[4] = {1.0f / mw, 1.0f / mh, l ? 0.0f : 1.0f, 0};
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.comp_layout, 0, 1, &F.down_set[l], 0, NULL);
      vkCmdPushConstants(cb, F.comp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
      dispatch_2d(cb, mw, mh, 8);
      if (!F.nobarrier)
         barrier_mem(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
   }
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.up);
   for (int l = BLOOM_MIPS - 2; l >= 0; l--) {
      const uint32_t mw = MAX2(F.bloom.w >> l, 1u), mh = MAX2(F.bloom.h >> l, 1u);
      const float pc[4] = {1.0f / mw, 1.0f / mh, 0, 0};
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.comp_layout, 0, 1, &F.up_set[l], 0, NULL);
      vkCmdPushConstants(cb, F.comp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
      dispatch_2d(cb, mw, mh, 8);
      if (!F.nobarrier || l == 0)
         barrier_mem(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
   }
   pass_end(f);

   /* Tonemap + LUT into the output. */
   const struct img *o[1] = {&F.out};
   rt_begin_color(cb, &F.out);
   begin_rendering(cb, o, 1, NULL, NULL, C.w, C.h);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, F.tonemap);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, F.post_layout, 0, 1, &F.post_set, 0, NULL);
   set_viewport(cb, 0, 0, C.w, C.h);
   const float pc[4] = {1.0f / C.w, 1.0f / C.h, 0, 0};
   vkCmdPushConstants(cb, F.post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRendering(cb);
   pass_end(f);
}

/* ---------------------------------------------------------------------------------------------- */
/* rtt: emulator-style chains of small render-to-texture passes */

#define RTT_RING 8
#define RTT_SIZE 256

static struct {
   struct img ring[RTT_RING];
   bool ring_used[RTT_RING];
   bool nocopy, keep, load, noread, nodraw;
   VkDescriptorSet sets[RTT_RING];
   VkPipeline pipe;
   struct buf staging, dynvb;
   uint32_t steps;
} R;

static bool
setup_rtt(void)
{
   R.nocopy = gb_flag("GB_RTT_NOCOPY");
   R.keep = gb_flag("GB_RTT_KEEP");
   R.load = gb_flag("GB_RTT_LOAD");
   R.noread = gb_flag("GB_RTT_NOREAD");
   R.nodraw = gb_flag("GB_RTT_NODRAW");
   memset(R.ring_used, 0, sizeof(R.ring_used));
   R.steps = scaled(128);
   if (!scene_common(R.steps * 8))
      return false;
   for (uint32_t i = 0; i < RTT_RING; i++)
      if (!img_create(&R.ring[i], VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, RTT_SIZE, RTT_SIZE, 1, 1,
                      VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
         return false;
   struct gfx_desc d = {.layout = S.layout,
                        .color = {VK_FORMAT_R8G8B8A8_UNORM},
                        .ncolor = 1,
                        .vertex_input = true,
                        .alu = 2};
   GFX_SHADERS(d, spv_scene_vert, spv_forward_frag);
   if (!gfx_create(&R.pipe, &d))
      return false;
   /* Image k samples image k-1: one set per ring image and frame slot. */
   for (uint32_t i = 0; i < RTT_RING; i++) {
      if (!set_alloc(&R.sets[i], S.dsl))
         return false;
      const struct dw dws[3] = {
         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, S.ubo[0].b, sizeof(struct obj_ubo)},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = S.samp, .view = R.ring[(i + RTT_RING - 1) % RTT_RING].v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .sampler = S.samp, .view = S.nmap[0].v,
          .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      };
      set_write(R.sets[i], dws, 3);
   }
   /* Guest vertex data copied before each pass: the small sphere's vertices. */
   const VkDeviceSize vsize = S.small.vb.size;
   if (!buf_create(&R.staging, vsize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true) ||
       !buf_create(&R.dynvb, vsize * R.steps * FRAMES_IN_FLIGHT,
                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false))
      return false;
   VkCommandBuffer cb = oneshot_begin();
   VkBufferCopy c = {0, 0, vsize};
   vkCmdCopyBuffer(cb, S.small.vb.b, R.staging.b, 1, &c);
   for (uint32_t i = 0; i < RTT_RING; i++)
      barrier_img(cb, &R.ring[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
   return oneshot_end(cb);
}

static void
record_rtt(struct frame_ctx *f)
{
   VkCommandBuffer cb = f->cb;
   const VkDeviceSize vsize = S.small.vb.size;
   struct obj_ubo *ubo = S.ubo[0].map;
   const mat4 proj = mat_proj(1.0f, 1.0f, 0.5f, 200.0f);
   for (uint32_t s = 0; s < R.steps; s++) {
      const uint32_t k = s % RTT_RING;
      const VkDeviceSize voff = vsize * (s + f->slot * R.steps);
      VkBufferCopy c = {0, voff, vsize};
      if (!R.nocopy)
         vkCmdCopyBuffer(cb, R.staging.b, R.dynvb.b, 1, &c);
      VkBufferMemoryBarrier bb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                  .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT,
                                  .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                  .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                  .buffer = R.dynvb.b,
                                  .offset = voff,
                                  .size = vsize};
      if (!R.nocopy)
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, NULL, 1, &bb,
                              0, NULL);
      const bool keep = R.keep && R.ring_used[k];
      barrier_img(cb, &R.ring[k], keep ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (R.load ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT : 0));
      R.ring_used[k] = true;
      const struct img *c1[1] = {&R.ring[k]};
      color_load_op = R.load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
      begin_rendering(cb, c1, 1, NULL, NULL, RTT_SIZE, RTT_SIZE);
      color_load_op = VK_ATTACHMENT_LOAD_OP_CLEAR;
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, R.pipe);
      vkCmdBindVertexBuffers(cb, 0, 1, &R.dynvb.b, &voff);
      vkCmdBindIndexBuffer(cb, S.small.ib.b, 0, VK_INDEX_TYPE_UINT32);
      set_viewport(cb, 0, 0, RTT_SIZE, RTT_SIZE);
      for (uint32_t d = 0; d < (R.nodraw ? 0u : 8u); d++) {
         /* Only frame slot 0's buffer is bound in these sets: write slot s*8+d there. With two
          * frames in flight that is a race on the data, never on correctness of the timing. */
         const uint32_t slot = (s * 8 + d) % S.ubo_slots;
         object_ubo((struct obj_ubo *)((char *)ubo + (size_t)slot * OBJ_SLOT), &proj, d * 97 + s, f->frame, 3.0f);
         const uint32_t dyn = slot * OBJ_SLOT;
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S.layout, 0, 1, &R.sets[k], 1, &dyn);
         const struct push pc = {{1, 1, 1, 1}, d};
         vkCmdPushConstants(cb, S.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
         vkCmdDrawIndexed(cb, S.small.nidx, 1, 0, 0, 0);
      }
      vkCmdEndRendering(cb);
      if (!R.noread)
         rt_color_to_read(cb, &R.ring[k], VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   }
   pass_end(f);
}

/* ---------------------------------------------------------------------------------------------- */
/* upload: streaming buffer and texture uploads (RGBA8 and BC7, full mip chains) */

#define UP_TEX 4

static struct {
   struct buf staging, dst;
   struct img rgba[FRAMES_IN_FLIGHT][UP_TEX], bc7[FRAMES_IN_FLIGHT][UP_TEX];
   VkDeviceSize rgba_off, bc7_off, buf_size;
} U;

static bool
setup_upload(void)
{
   U.buf_size = (VkDeviceSize)scaled(4) << 20;
   const uint32_t mips = mip_count(512, 512);
   const VkDeviceSize rs = chain_size(VK_FORMAT_R8G8B8A8_UNORM, 512, 512, 1, mips);
   const VkDeviceSize bs = chain_size(VK_FORMAT_BC7_UNORM_BLOCK, 512, 512, 1, mips);
   U.rgba_off = U.buf_size;
   U.bc7_off = U.rgba_off + rs;
   if (!buf_create(&U.staging, U.bc7_off + bs, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true) ||
       !buf_create(&U.dst, U.buf_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false))
      return false;
   fill_texels(U.staging.map, VK_FORMAT_R8G8B8A8_UNORM, U.bc7_off, 3);
   fill_texels((char *)U.staging.map + U.bc7_off, VK_FORMAT_BC7_UNORM_BLOCK, bs, 4);
   for (uint32_t s = 0; s < FRAMES_IN_FLIGHT; s++)
      for (uint32_t i = 0; i < UP_TEX; i++) {
         const VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
         if (!img_create(&U.rgba[s][i], VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, 512, 512, 1, mips,
                         VK_SAMPLE_COUNT_1_BIT, u))
            return false;
         if (C.has_bc7 && !img_create(&U.bc7[s][i], VK_IMAGE_TYPE_2D, VK_FORMAT_BC7_UNORM_BLOCK, 512, 512, 1, mips,
                                      VK_SAMPLE_COUNT_1_BIT, u))
            return false;
      }
   return true;
}

static void
record_upload_scen(struct frame_ctx *f)
{
   VkCommandBuffer cb = f->cb;
   VkBufferCopy c = {0, 0, U.buf_size};
   barrier_mem(cb, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
   vkCmdCopyBuffer(cb, U.staging.b, U.dst.b, 1, &c);
   barrier_mem(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
               VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT);
   pass_end(f);
   for (uint32_t i = 0; i < UP_TEX; i++)
      record_upload(cb, &U.rgba[f->slot][i], &U.staging, U.rgba_off);
   pass_end(f);
   if (C.has_bc7)
      for (uint32_t i = 0; i < UP_TEX; i++)
         record_upload(cb, &U.bc7[f->slot][i], &U.staging, U.bc7_off);
   pass_end(f);
}

/* ---------------------------------------------------------------------------------------------- */
/* compile: pipeline creation (shader compile stutter), cache-proof */

static bool
run_compile(void)
{
   if (!scene_common(16))
      return false;
   const uint32_t n = scaled(24);
   double *t = calloc(n, sizeof(double));
   const uint32_t seed = (uint32_t)time(NULL) * 2654435761u;
   for (uint32_t i = 0; i < n; i++) {
      struct gfx_desc d = {.layout = S.layout,
                           .color = {VK_FORMAT_R8G8B8A8_UNORM},
                           .ncolor = 1,
                           .depth = VK_FORMAT_D32_SFLOAT,
                           .vertex_input = true,
                           .depth_test = true,
                           .blend = i & 1,
                           .alu = 4 + (int32_t)(i % 8),
                           .seed = seed + i};
      GFX_SHADERS(d, spv_scene_vert, spv_forward_frag);
      VkPipeline p;
      const double t0 = now_ms();
      if (!gfx_create(&p, &d)) {
         free(t);
         return false;
      }
      t[i] = now_ms() - t0;
   }
   report("compile", "pipeline_ms", t, n, "ms");
   free(t);
   return true;
}

/* ---------------------------------------------------------------------------------------------- */

static const struct scenario scenarios[] = {
   {"draws", "4k draws/frame: dynamic-UBO set binds, push constants, redundant viewport/scissor (DXVK, shadPS4)",
    {"scene"}, setup_draws, record_draws},
   {"markers", "draws + vkCmdWriteBufferMarkerAMD after every draw (Bloodborne-Android)", {"scene"}, setup_markers,
    record_markers},
   {"deferred", "G-buffer x4, tiled lighting (128x128 scissors), exposure + bloom compute, tonemap + 3D LUT",
    {"gbuffer", "lighting", "bloom", "post"}, setup_deferred, record_deferred},
   {"rtt", "128 small render-to-texture passes/frame with barriers and buffer copies (emulators)", {"passes"},
    setup_rtt, record_rtt},
   {"upload", "streaming: 4 MB buffer copy, 4 RGBA8 + 4 BC7 512x512 mip chains per frame",
    {"buffer", "rgba8", "bc7"}, setup_upload, record_upload_scen},
   {"msaa", "1.5k draws into 4x MSAA colour + depth, resolved", {"scene"}, setup_msaa, record_msaa},
   {"compile", "graphics pipeline creation, a new shader each time (stutter)", {0}, NULL, NULL, run_compile},
};

/* ---------------------------------------------------------------------------------------------- */
/* Setup */

/* Android HAL Vulkan drivers (/vendor/lib64/hw/vulkan.*.so) export HMI, not the ICD entry point. */
struct hw_module_t;
struct hw_device_t {
   uint32_t tag, version;
   struct hw_module_t *module;
   uint64_t reserved[12];
   int (*close)(struct hw_device_t *);
};
struct hw_module_methods_t {
   int (*open)(const struct hw_module_t *, const char *, struct hw_device_t **);
};
struct hw_module_t {
   uint32_t tag;
   uint16_t module_api_version, hal_api_version;
   const char *id, *name, *author;
   struct hw_module_methods_t *methods;
   void *dso;
   uint64_t reserved[32 - 7];
};
struct hwvulkan_device_t {
   struct hw_device_t common;
   PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
   PFN_vkCreateInstance CreateInstance;
   PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
};

static bool
load_driver(const char *driver, bool loader)
{
   void *lib = dlopen(loader ? "libvulkan.so.1" : driver, RTLD_NOW | RTLD_LOCAL);
   if (!lib && loader)
      lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
   if (!lib)
      return failf("dlopen %s: %s", loader ? "libvulkan.so.1" : driver, dlerror());
   gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, loader ? "vkGetInstanceProcAddr" : "vk_icdGetInstanceProcAddr");
   if (!gipa)
      gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
   if (!gipa) {
      struct hw_module_t *hmi = dlsym(lib, "HMI");
      struct hw_device_t *dev = NULL;
      if (!hmi || !hmi->methods || hmi->methods->open(hmi, "vk0", &dev) || !dev)
         return failf("%s: no Vulkan entry point (ICD or HAL)", driver);
      gipa = ((struct hwvulkan_device_t *)dev)->GetInstanceProcAddr;
   }
   return true;
}

static bool
setup(const char *driver, bool loader)
{
   if (!load_driver(driver, loader))
      return false;
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "gamebench",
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
      return failf("no physical device (%d)", r);
   vkGetPhysicalDeviceProperties(C.pdev, &C.props);
   vkGetPhysicalDeviceMemoryProperties(C.pdev, &C.mem);
   if (C.props.apiVersion < VK_API_VERSION_1_3)
      return failf("Vulkan 1.3 needed (device has %u.%u)", VK_API_VERSION_MAJOR(C.props.apiVersion),
                   VK_API_VERSION_MINOR(C.props.apiVersion));

   uint32_t ne = 0;
   vkEnumerateDeviceExtensionProperties(C.pdev, NULL, &ne, NULL);
   VkExtensionProperties *exts = calloc(ne, sizeof(*exts));
   vkEnumerateDeviceExtensionProperties(C.pdev, NULL, &ne, exts);
   const char *want[2];
   uint32_t nwant = 0;
   for (uint32_t i = 0; i < ne; i++)
      if (!strcmp(exts[i].extensionName, VK_AMD_BUFFER_MARKER_EXTENSION_NAME)) {
         C.has_marker = true;
         want[nwant++] = VK_AMD_BUFFER_MARKER_EXTENSION_NAME;
      }
   free(exts);

   uint32_t nq = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(C.pdev, &nq, NULL);
   VkQueueFamilyProperties *qp = calloc(nq, sizeof(*qp));
   vkGetPhysicalDeviceQueueFamilyProperties(C.pdev, &nq, qp);
   C.qf = UINT32_MAX;
   for (uint32_t i = 0; i < nq && C.qf == UINT32_MAX; i++)
      if ((qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
          (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
         C.qf = i;
         C.ts_mask = qp[i].timestampValidBits >= 64 ? ~0ull : (1ull << qp[i].timestampValidBits) - 1;
      }
   free(qp);
   if (C.qf == UINT32_MAX)
      return failf("no graphics+compute queue");
   if (!C.ts_mask)
      return failf("the queue has no timestamps");

   VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
   VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13};
   vkGetPhysicalDeviceFeatures2(C.pdev, &f2);
   if (!f13.dynamicRendering)
      return failf("dynamicRendering not supported");
   C.aniso = f2.features.samplerAnisotropy;
   VkPhysicalDeviceVulkan13Features f13_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                              .dynamicRendering = VK_TRUE};
   VkPhysicalDeviceFeatures2 f2_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13_on,
                                      .features = {.samplerAnisotropy = C.aniso,
                                                   .textureCompressionBC = f2.features.textureCompressionBC}};
   VkFormatProperties fp;
   const VkFormatFeatureFlags tex_feat = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
   vkGetPhysicalDeviceFormatProperties(C.pdev, VK_FORMAT_BC7_UNORM_BLOCK, &fp);
   C.has_bc7 = f2.features.textureCompressionBC && (fp.optimalTilingFeatures & tex_feat) == tex_feat;
   vkGetPhysicalDeviceFormatProperties(C.pdev, VK_FORMAT_BC1_RGB_UNORM_BLOCK, &fp);
   C.has_bc1 = f2.features.textureCompressionBC && (fp.optimalTilingFeatures & tex_feat) == tex_feat;

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = C.qf,
                                  .queueCount = 1, .pQueuePriorities = &prio};
   VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2_on, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qci, .enabledExtensionCount = nwant,
                             .ppEnabledExtensionNames = want};
   CHECK(vkCreateDevice(C.pdev, &dci, NULL, &C.dev));
#define LOADD(n)                                                                                   \
   vk##n = (PFN_vk##n)vkGetDeviceProcAddr(C.dev, "vk" #n);                                         \
   if (!vk##n)                                                                                     \
      return failf("missing vk" #n);
   DEVICE_FUNCS(LOADD)
   if (C.has_marker)
      vkCmdWriteBufferMarkerAMD = (PFN_vkCmdWriteBufferMarkerAMD)vkGetDeviceProcAddr(C.dev, "vkCmdWriteBufferMarkerAMD");
   vkGetDeviceQueue(C.dev, C.qf, 0, &C.queue);
   VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = C.qf};
   CHECK(vkCreateCommandPool(C.dev, &cpi, NULL, &C.pool));
   const VkDescriptorPoolSize ps[5] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 256},
                                       {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64},
                                       {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024},
                                       {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64},
                                       {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64}};
   VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 512,
                                     .poolSizeCount = 5, .pPoolSizes = ps};
   CHECK(vkCreateDescriptorPool(C.dev, &dpi, NULL, &C.dpool));
   return true;
}

int
main(int argc, char **argv)
{
   const char *driver = "./vulkan.radeon.so";
   bool loader = false, nobc = false;
   int first = argc;
   C.w = 1920;
   C.h = 1080;
   C.frames = 60;
   C.warmup = 15;
   C.scale = 1.0;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "-d") && i + 1 < argc)
         driver = argv[++i];
      else if (!strcmp(argv[i], "-L"))
         loader = true;
      else if (!strcmp(argv[i], "-r") && i + 1 < argc)
         sscanf(argv[++i], "%ux%u", &C.w, &C.h);
      else if (!strcmp(argv[i], "-f") && i + 1 < argc) {
         const int f = atoi(argv[++i]);
         C.frames = f > 2 ? (uint32_t)f : 2;
      }
      else if (!strcmp(argv[i], "-w") && i + 1 < argc)
         C.warmup = atoi(argv[++i]);
      else if (!strcmp(argv[i], "-s") && i + 1 < argc)
         C.scale = atof(argv[++i]);
      else if (!strcmp(argv[i], "-nobc"))
         nobc = true;
      else if (!strcmp(argv[i], "-v"))
         C.verbose = true;
      else if (!strcmp(argv[i], "-l")) {
         for (unsigned s = 0; s < ARRAY_LEN(scenarios); s++)
            printf("%-10s %s\n", scenarios[s].name, scenarios[s].what);
         return 0;
      } else if (argv[i][0] == '-') {
         fprintf(stderr, "usage: %s [-d driver.so | -L] [-r WxH] [-f frames] [-w warmup] [-s scale] [-nobc] [-v] [-l] "
                         "[scenario ...]\n", argv[0]);
         return 2;
      } else {
         first = i;
         break;
      }
   }
   if (!setup(driver, loader)) {
      printf("SETUP FAILED: %s\n", fail_msg);
      return 100;
   }
   if (nobc)
      C.has_bc7 = C.has_bc1 = false;
   printf("device: %s, driver 0x%x, %ux%u, %u frames (+%u warm-up), scale %.2f, BC7 %s, markers %s\n",
          C.props.deviceName, C.props.driverVersion, C.w, C.h, C.frames, C.warmup, C.scale,
          C.has_bc7 ? "yes" : "no", C.has_marker ? "yes" : "no");
   printf("CSV,device,%s,0,0,0\n", C.props.deviceName);
   int fails = 0;
   for (unsigned s = 0; s < ARRAY_LEN(scenarios); s++) {
      bool selected = first == argc;
      for (int i = first; i < argc; i++)
         selected |= !strcmp(argv[i], scenarios[s].name);
      if (!selected)
         continue;
      const struct scenario *sc = &scenarios[s];
      printf("%s: %s\n", sc->name, sc->what);
      fflush(stdout);
      memset(&S, 0, sizeof(S));
      fail_msg[0] = 0;
      bool ok;
      if (sc->custom) {
         ok = sc->custom();
      } else {
         ok = sc->setup();
         if (ok) {
            struct scenario run = *sc;
            if (sc->record == record_draws || sc->record == record_markers)
               run.draws = D.ndraws;
            else if (sc->record == record_msaa)
               run.draws = M.ndraws;
            ok = run_frames(&run);
         }
      }
      if (!ok) {
         if (!strncmp(fail_msg, "SKIP: ", 6)) {
            printf("  SKIP: %s\n", fail_msg + 6);
         } else {
            printf("  FAIL: %s\n", fail_msg);
            fails++;
         }
      }
      fflush(stdout);
      destroy_tracked();
   }
   vkDestroyDescriptorPool(C.dev, C.dpool, NULL);
   vkDestroyCommandPool(C.dev, C.pool, NULL);
   vkDestroyDevice(C.dev, NULL);
   vkDestroyInstance(C.inst, NULL);
   return fails;
}
