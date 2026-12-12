/*
 * libvkshim.so: lets dEQP-VK (--deqp-vk-library-path) drive radv-xclipse without the Vulkan
 * loader. dEQP dlsyms vkGetInstanceProcAddr; the driver only exports the ICD entry point
 * vk_icdGetInstanceProcAddr, so this forwards to it, loading the driver from $XCLIPSE_ICD
 * (default: vulkan.radeon.so next to this library).
 *
 * Copyright 2026 JimVulkan
 * SPDX-License-Identifier: MIT
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr icd_gipa;

static VKAPI_ATTR VkResult VKAPI_CALL
no_layers(uint32_t *count, VkLayerProperties *props)
{
   (void)props;
   *count = 0;
   return VK_SUCCESS;
}

static void
load(void)
{
   if (icd_gipa)
      return;
   const char *path = getenv("XCLIPSE_ICD");
   char buf[4096];
   if (!path || !path[0]) {
      Dl_info info;
      if (dladdr((void *)load, &info) && info.dli_fname) {
         snprintf(buf, sizeof(buf), "%s", info.dli_fname);
         char *slash = strrchr(buf, '/');
         snprintf(slash ? slash + 1 : buf, sizeof(buf) - (slash ? (size_t)(slash + 1 - buf) : 0),
                  "vulkan.radeon.so");
         path = buf;
      } else {
         path = "vulkan.radeon.so";
      }
   }
   void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   if (!lib) {
      fprintf(stderr, "vkshim: dlopen %s: %s\n", path, dlerror());
      return;
   }
   icd_gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!icd_gipa)
      fprintf(stderr, "vkshim: %s has no vk_icdGetInstanceProcAddr\n", path);
}

__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
   load();
   if (!icd_gipa)
      return NULL;
   PFN_vkVoidFunction f = icd_gipa(instance, name);
   /* The loader, not the ICD, answers for layers. */
   if (!f && !strcmp(name, "vkEnumerateInstanceLayerProperties"))
      return (PFN_vkVoidFunction)no_layers;
   if (!strcmp(name, "vkGetInstanceProcAddr"))
      return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
   return f;
}
