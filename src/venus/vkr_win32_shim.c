/*
 * Copyright 2026 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifdef _WIN32

#include "vkr_win32_shim.h"

#include <inttypes.h>
#include <stdio.h>
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#include "util/os_file.h"

#include "vkr_device.h"
#include "vkr_device_memory.h"
#include "vkr_physical_device.h"

/* Entries are owned by the Vulkan device. Never move a live entry when a
 * different context creates or destroys a device on another thread. */
static SRWLOCK device_lock = SRWLOCK_INIT;
static struct vkr_win32_device_entry *devices;

static struct vkr_win32_device_entry *
vkr_win32_lookup_device(VkDevice device)
{
   struct vkr_win32_device_entry *entry;
   AcquireSRWLockShared(&device_lock);
   for (entry = devices; entry && entry->handle != device; entry = entry->next)
      ;
   ReleaseSRWLockShared(&device_lock);
   return entry;
}

/*
 * Determine the host external memory handle type for a device.
 */
static VkExternalMemoryHandleTypeFlags
vkr_win32_get_host_handle_type(struct vkr_device *dev)
{
   if (dev->physical_device->host_external_memory_win32)
      return VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
   return 0;
}

/* ------------------------------------------------------------------ */
/* pNext chain helpers                                                 */
/* ------------------------------------------------------------------ */

/*
 * Walk a pNext chain and remap OPAQUE_FD handle types to the host
 * equivalent (OPAQUE_WIN32).  This is needed because the guest Venus
 * driver speaks in fd terms but the Windows host driver uses Win32.
 */
static void
vkr_win32_remap_external_handle_types_in_chain(const void *pNext)
{
   for (VkBaseOutStructure *iter = (VkBaseOutStructure *)pNext; iter;
        iter = iter->pNext) {
      switch (iter->sType) {
      case VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO: {
         VkExternalMemoryBufferCreateInfo *info =
            (VkExternalMemoryBufferCreateInfo *)iter;
         if (info->handleTypes & (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)) {
            info->handleTypes &= ~(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
            info->handleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
         }
         break;
      }
      case VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO: {
         VkExternalMemoryImageCreateInfo *info =
            (VkExternalMemoryImageCreateInfo *)iter;
         if (info->handleTypes & (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)) {
            info->handleTypes &= ~(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
            info->handleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
         }
         break;
      }
      case VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO: {
         VkExportMemoryAllocateInfo *info = (VkExportMemoryAllocateInfo *)iter;
         if (info->handleTypes & (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)) {
            info->handleTypes &= ~(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
            info->handleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
         }
         break;
      }
      case VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO: {
         VkExportFenceCreateInfo *info = (VkExportFenceCreateInfo *)iter;
         if (info->handleTypes & VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT) {
            info->handleTypes &= ~VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT;
            info->handleTypes |= VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
         }
         break;
      }
      case VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO: {
         VkExportSemaphoreCreateInfo *info = (VkExportSemaphoreCreateInfo *)iter;
         if (info->handleTypes & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT) {
            info->handleTypes &= ~VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
            info->handleTypes |= VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
         }
         break;
      }
      default:
         break;
      }
   }
}

/* ------------------------------------------------------------------ */
/* CreateDescriptorSetLayout shim                                      */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_CreateDescriptorSetLayout(VkDevice device,
                                    const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                                    const VkAllocationCallbacks *pAllocator,
                                    VkDescriptorSetLayout *pSetLayout)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry)
      return VK_ERROR_DEVICE_LOST;

   /* Intel's Windows Vulkan driver crashes in CreatePipelineLayout when
    * a push descriptor DSL has VkDescriptorSetLayoutBindingFlagsCreateInfo
    * in its pNext chain.  The driver accepts the DSL creation but later
    * segfaults when the DSL handle is referenced in a pipeline layout.
    * Strip the binding flags struct from push descriptor layouts.
    */
   if (pCreateInfo->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) {
      VkBaseOutStructure *prev = (VkBaseOutStructure *)pCreateInfo;
      while (prev->pNext) {
         if (prev->pNext->sType ==
             VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
            prev->pNext = prev->pNext->pNext;
            break;
         }
         prev = prev->pNext;
      }
   }

   return entry->saved_proc_table.CreateDescriptorSetLayout(
      device, pCreateInfo, pAllocator, pSetLayout);
}

/* ------------------------------------------------------------------ */
/* CreateBuffer shim                                                   */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_CreateBuffer(VkDevice device,
                       const VkBufferCreateInfo *pCreateInfo,
                       const VkAllocationCallbacks *pAllocator,
                       VkBuffer *pBuffer)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry)
      return VK_ERROR_DEVICE_LOST;

   const VkExternalMemoryHandleTypeFlags host_type =
      vkr_win32_get_host_handle_type(entry->dev);

   /* Remap any existing external memory info in the pNext chain */
   vkr_win32_remap_external_handle_types_in_chain(pCreateInfo->pNext);

   /* If the device uses external memory and the guest didn't chain
    * VkExternalMemoryBufferCreateInfo, add one.  This is needed because
    * vkAllocateMemory forces HOST_VISIBLE memory to be external, but the
    * guest doesn't know this and creates buffers without the matching info.
    */
   VkBufferCreateInfo local_info;
   VkExternalMemoryBufferCreateInfo ext_info;
   const VkBufferCreateInfo *create_info = pCreateInfo;

   if (host_type) {
      bool has_external = false;
      for (const VkBaseInStructure *iter = (const VkBaseInStructure *)pCreateInfo->pNext;
           iter; iter = iter->pNext) {
         if (iter->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO) {
            has_external = true;
            break;
         }
      }

      if (!has_external) {
         local_info = *pCreateInfo;
         ext_info = (VkExternalMemoryBufferCreateInfo){
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
            .pNext = (void *)local_info.pNext,
            .handleTypes = host_type,
         };
         local_info.pNext = &ext_info;
         create_info = &local_info;
      }
   }

   return entry->saved_proc_table.CreateBuffer(device, create_info, pAllocator, pBuffer);
}

/* ------------------------------------------------------------------ */
/* CreateImage shim                                                    */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_CreateImage(VkDevice device,
                      const VkImageCreateInfo *pCreateInfo,
                      const VkAllocationCallbacks *pAllocator,
                      VkImage *pImage)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry)
      return VK_ERROR_DEVICE_LOST;

   const VkExternalMemoryHandleTypeFlags host_type =
      vkr_win32_get_host_handle_type(entry->dev);

   /* Remap any existing external memory info in the pNext chain */
   vkr_win32_remap_external_handle_types_in_chain(pCreateInfo->pNext);

   /*
    * For any image that requests external memory (OPAQUE_WIN32 after remap),
    * force VK_IMAGE_TILING_LINEAR. Intel's Windows Vulkan driver picks a D3D-
    * oriented layout for OPAQUE_WIN32-exportable memory with TILING_OPTIMAL,
    * and that layout's byte order does NOT match the declared VkFormat. For
    * example, VK_FORMAT_B8G8R8A8_UNORM + OPTIMAL + OPAQUE_WIN32 ends up with
    * bytes laid out as if the format were DXGI-R8G8B8A8, so every later
    * consumer that takes the dma-buf at face value (kwin, XWayland, ANGLE)
    * sees R and B swapped.
    *
    * Forcing LINEAR tells Intel's driver to use a plain row-major layout
    * that respects the declared VkFormat byte order, which matches what
    * Vulkan, GL, libva and every Wayland compositor expect from a
    * dma-buf with modifier=LINEAR. Side effects: LINEAR is slower than
    * OPTIMAL for GPU sampling, but swapchain images are write-rarely-read-
    * once so the overhead is ~0 on GPUs that natively support both layouts
    * (all modern Intel/NVIDIA/AMD).
    *
    * The narrower version of this coercion (only when a
    * VkImageDrmFormatModifierListCreateInfoEXT is chained) lives in
    * vkr_dispatch_vkCreateImage; that path strips the modifier pNext and
    * then this broader coercion picks up every other external-memory image
    * Mesa might create for xcb/xlib DRI3, direct presentation, etc.
    */
   const VkImageCreateInfo *info_in = pCreateInfo;
   VkImageCreateInfo info_local;
   const void *pnext = info_in->pNext;
   const VkExternalMemoryImageCreateInfo *ext_info = NULL;
   for (const VkBaseInStructure *iter = (const VkBaseInStructure *)pnext;
        iter; iter = iter->pNext) {
      if (iter->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) {
         ext_info = (const VkExternalMemoryImageCreateInfo *)iter;
         break;
      }
   }
   if (ext_info && ext_info->handleTypes &&
       info_in->tiling != VK_IMAGE_TILING_LINEAR) {
      info_local = *info_in;
      info_local.tiling = VK_IMAGE_TILING_LINEAR;
      info_in = &info_local;
   }

   return entry->saved_proc_table.CreateImage(device, info_in, pAllocator, pImage);
}

/* ------------------------------------------------------------------ */
/* GetMemoryFdKHR shim                                                 */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_GetMemoryFdKHR(VkDevice device,
                         const VkMemoryGetFdInfoKHR *pGetFdInfo,
                         int *pFd)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry || !entry->dev->GetMemoryWin32HandleKHR)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   VkExternalMemoryHandleTypeFlagBits win32_type =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
   if (pGetFdInfo->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
      win32_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

   const VkMemoryGetWin32HandleInfoKHR win32_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
      .memory = pGetFdInfo->memory,
      .handleType = win32_type,
   };

   HANDLE handle = INVALID_HANDLE_VALUE;
   VkResult result =
      entry->dev->GetMemoryWin32HandleKHR(device, &win32_info, &handle);
   if (result != VK_SUCCESS)
      return result;

   int fd = os_wrap_win32_handle(handle);
   if (fd < 0) {
      CloseHandle(handle);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *pFd = fd;
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* GetFenceFdKHR shim                                                  */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_GetFenceFdKHR(VkDevice device,
                        const VkFenceGetFdInfoKHR *pGetFdInfo,
                        int *pFd)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry || !entry->dev->GetFenceWin32HandleKHR)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   const VkFenceGetWin32HandleInfoKHR win32_info = {
      .sType = VK_STRUCTURE_TYPE_FENCE_GET_WIN32_HANDLE_INFO_KHR,
      .fence = pGetFdInfo->fence,
      .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
   };

   HANDLE handle = INVALID_HANDLE_VALUE;
   VkResult result =
      entry->dev->GetFenceWin32HandleKHR(device, &win32_info, &handle);
   if (result != VK_SUCCESS)
      return result;

   int fd = os_wrap_win32_handle(handle);
   if (fd < 0) {
      CloseHandle(handle);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *pFd = fd;
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* GetSemaphoreFdKHR shim                                              */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_GetSemaphoreFdKHR(VkDevice device,
                            const VkSemaphoreGetFdInfoKHR *pGetFdInfo,
                            int *pFd)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry || !entry->dev->GetSemaphoreWin32HandleKHR)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   const VkSemaphoreGetWin32HandleInfoKHR win32_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR,
      .semaphore = pGetFdInfo->semaphore,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
   };

   HANDLE handle = INVALID_HANDLE_VALUE;
   VkResult result =
      entry->dev->GetSemaphoreWin32HandleKHR(device, &win32_info, &handle);
   if (result != VK_SUCCESS)
      return result;

   int fd = os_wrap_win32_handle(handle);
   if (fd < 0) {
      CloseHandle(handle);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *pFd = fd;
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* ImportFenceFdKHR shim                                               */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_ImportFenceFdKHR(VkDevice device,
                           const VkImportFenceFdInfoKHR *pImportFenceFdInfo)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry || !entry->dev->ImportFenceWin32HandleKHR)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   HANDLE import_handle = INVALID_HANDLE_VALUE;
   if (pImportFenceFdInfo->fd >= 0) {
      import_handle = os_get_win32_handle_from_fd(pImportFenceFdInfo->fd);
      if (import_handle == INVALID_HANDLE_VALUE)
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }

   HANDLE dup_handle = INVALID_HANDLE_VALUE;
   if (import_handle != INVALID_HANDLE_VALUE) {
      if (!DuplicateHandle(GetCurrentProcess(), import_handle,
                           GetCurrentProcess(), &dup_handle, 0, FALSE,
                           DUPLICATE_SAME_ACCESS))
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }

   const VkImportFenceWin32HandleInfoKHR win32_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_FENCE_WIN32_HANDLE_INFO_KHR,
      .fence = pImportFenceFdInfo->fence,
      .flags = pImportFenceFdInfo->flags,
      .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
      .handle = dup_handle,
   };

   VkResult result =
      entry->dev->ImportFenceWin32HandleKHR(device, &win32_info);
   /* OPAQUE_WIN32 imports never take ownership of the NT handle. */
   if (dup_handle != INVALID_HANDLE_VALUE)
      CloseHandle(dup_handle);
   return result;
}

/* ------------------------------------------------------------------ */
/* ImportSemaphoreFdKHR shim                                           */
/* ------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL
vkr_win32_ImportSemaphoreFdKHR(
   VkDevice device,
   const VkImportSemaphoreFdInfoKHR *pImportSemaphoreFdInfo)
{
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);
   if (!entry || !entry->dev->ImportSemaphoreWin32HandleKHR)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   HANDLE import_handle = INVALID_HANDLE_VALUE;
   if (pImportSemaphoreFdInfo->fd >= 0) {
      import_handle = os_get_win32_handle_from_fd(pImportSemaphoreFdInfo->fd);
      if (import_handle == INVALID_HANDLE_VALUE)
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }

   HANDLE dup_handle = INVALID_HANDLE_VALUE;
   if (import_handle != INVALID_HANDLE_VALUE) {
      if (!DuplicateHandle(GetCurrentProcess(), import_handle,
                           GetCurrentProcess(), &dup_handle, 0, FALSE,
                           DUPLICATE_SAME_ACCESS))
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }

   const VkImportSemaphoreWin32HandleInfoKHR win32_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
      .semaphore = pImportSemaphoreFdInfo->semaphore,
      .flags = pImportSemaphoreFdInfo->flags,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
      .handle = dup_handle,
   };

   VkResult result =
      entry->dev->ImportSemaphoreWin32HandleKHR(device, &win32_info);
   if (dup_handle != INVALID_HANDLE_VALUE)
      CloseHandle(dup_handle);
   return result;
}

/*
 * Opt-in Venus diagnostics. These are successful device memory allocations
 * and explicit frees before device teardown, not process residency. Imported
 * aliases count towards the total, so report their contribution separately.
 * Keep counters per device and serialize updates from different Venus rings.
 */
static const struct {
   VkObjectType type;
   const char *name;
} deferred_types[] = {
#define VKR_TYPE(t) { VK_OBJECT_TYPE_##t, #t }
   VKR_TYPE(DESCRIPTOR_SET_LAYOUT), VKR_TYPE(PIPELINE_LAYOUT),
   VKR_TYPE(PIPELINE), VKR_TYPE(RENDER_PASS), VKR_TYPE(SHADER_MODULE),
   VKR_TYPE(FRAMEBUFFER), VKR_TYPE(SAMPLER), VKR_TYPE(IMAGE_VIEW),
   VKR_TYPE(BUFFER_VIEW), VKR_TYPE(DESCRIPTOR_UPDATE_TEMPLATE),
   VKR_TYPE(SAMPLER_YCBCR_CONVERSION), VKR_TYPE(PIPELINE_CACHE),
   VKR_TYPE(EVENT), VKR_TYPE(QUERY_POOL), VKR_TYPE(ACCELERATION_STRUCTURE_KHR),
#undef VKR_TYPE
};

struct vkr_win32_memory_stats {
   SRWLOCK lock;
   uint32_t ctx_id;
   bool immediate;
   uint64_t start_ms, last_ms, last_peak;
   uint64_t allocations, frees, allocated, freed, peak;
   uint64_t imported, free_imported, local_live;
   uint32_t deferred, counts[ARRAY_SIZE(deferred_types)];
};

static void
vkr_win32_report_memory(struct vkr_device *dev, const char *event)
{
   struct vkr_win32_memory_stats *s = dev->memory_stats;
   const VkPhysicalDeviceProperties *props = &dev->physical_device->properties;
   const uint64_t now = GetTickCount64();
   if (!event && now - s->last_ms < 30000 && s->peak - s->last_peak < (32u << 20))
      return;
   s->last_ms = now;
   s->last_peak = s->peak;

   char types[1024];
   size_t pos = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(deferred_types); i++) {
      int n = snprintf(types + pos, sizeof(types) - pos, "%s\"%s\":%u",
                       i ? "," : "", deferred_types[i].name, s->counts[i]);
      if (n < 0 || (size_t)n >= sizeof(types) - pos)
         return;
      pos += n;
   }
   /* Entries are only flushed at teardown, so their counts are high-water
    * marks as well. Use stderr regardless of the renderer log threshold. */
   fprintf(stderr,
           "vkr-memory {\"event\":\"%s\",\"tickMs\":%" PRIu64
           ",\"ageMs\":%" PRIu64 ",\"ctx\":%u,\"id\":%" PRIu64
           ",\"vendor\":\"0x%04x\",\"device\":\"0x%04x\",\"immediate\":%u"
           ",\"allocs\":%" PRIu64 ",\"frees\":%" PRIu64
           ",\"allocBytes\":%" PRIu64 ",\"freeBytes\":%" PRIu64
           ",\"liveBytes\":%" PRIu64 ",\"peakBytes\":%" PRIu64
           ",\"importBytes\":%" PRIu64 ",\"importLiveBytes\":%" PRIu64
           ",\"deviceLocalLiveBytes\":%" PRIu64
           ",\"deferredPeak\":%u,\"deferred\":{%s}}\n",
           event ? event : "sample", now, now - s->start_ms, s->ctx_id, dev->base.id,
           props->vendorID, props->deviceID, (unsigned)s->immediate,
           s->allocations, s->frees, s->allocated, s->freed,
           s->allocated - s->freed, s->peak, s->imported,
           s->imported - s->free_imported, s->local_live, s->deferred, types);
   fflush(stderr);
}

void
vkr_win32_record_memory(struct vkr_device_memory *mem, bool allocate)
{
   struct vkr_win32_memory_stats *s = mem->device->memory_stats;
   const uint64_t size = mem->allocation_size;
   AcquireSRWLockExclusive(&s->lock);
   if (allocate) {
      s->allocations++;
      s->allocated += size;
      if (mem->imported)
         s->imported += size;
      if (s->allocated - s->freed > s->peak)
         s->peak = s->allocated - s->freed;
   } else {
      s->frees++;
      s->freed += size;
      if (mem->imported)
         s->free_imported += size;
   }
   if (mem->property_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
      s->local_live += allocate ? size : -size;
   vkr_win32_report_memory(mem->device, NULL);
   ReleaseSRWLockExclusive(&s->lock);
}

/* ------------------------------------------------------------------ */
/* Deferred object destruction                                         */
/*                                                                     */
/* Intel's Windows Vulkan driver has a handle-caching bug: when a      */
/* non-dispatchable handle value (e.g. VkDescriptorSetLayout) is       */
/* recycled after the previous object was destroyed, the driver's      */
/* internal cache still holds stale metadata for that value.  This     */
/* causes crashes in vkCreatePipelineLayout and similar calls that     */
/* reference the "new" handle.                                         */
/*                                                                     */
/* The Vulkan validation layer masks this because it wraps every       */
/* handle in a unique dispatch object, so the driver never sees raw    */
/* value reuse.                                                        */
/*                                                                     */
/* Our fix: when the guest destroys an object, we skip the driver      */
/* destroy call and keep the driver handle alive.  This prevents the   */
/* driver from recycling the handle value.  All deferred handles are   */
/* actually destroyed at device teardown after DeviceWaitIdle.         */
/* ------------------------------------------------------------------ */

static void
vkr_win32_defer_destroy(struct vkr_device *dev, VkObjectType type, uint64_t handle)
{
   if (dev->deferred_destroy_count >= dev->deferred_destroy_capacity) {
      uint32_t new_cap = dev->deferred_destroy_capacity
                            ? dev->deferred_destroy_capacity * 2
                            : 64;
      struct vkr_win32_deferred_handle *new_arr =
         realloc(dev->deferred_destroys, new_cap * sizeof(*new_arr));
      if (!new_arr) {
         vkr_log("win32 shim: failed to grow deferred destroy list, leaking handle");
         return;
      }
      dev->deferred_destroys = new_arr;
      dev->deferred_destroy_capacity = new_cap;
   }
   dev->deferred_destroys[dev->deferred_destroy_count++] =
      (struct vkr_win32_deferred_handle){ .type = type, .handle = handle };
   struct vkr_win32_memory_stats *s = dev->memory_stats;
   if (unlikely(s)) {
      AcquireSRWLockExclusive(&s->lock);
      s->deferred++;
      for (unsigned i = 0; i < ARRAY_SIZE(deferred_types); i++) {
         if (deferred_types[i].type == type) {
            s->counts[i]++;
            break;
         }
      }
      vkr_win32_report_memory(dev, NULL);
      ReleaseSRWLockExclusive(&s->lock);
   }
}

/*
 * Macro to define a shim that defers destruction instead of calling
 * the real driver vkDestroy*.  All Vulkan destroy functions for
 * non-dispatchable handles share the same signature:
 *   void vkDestroyFoo(VkDevice, VkFoo, const VkAllocationCallbacks*)
 */
#define VKR_WIN32_DEFERRED_DESTROY_SHIM(VkType, name, obj_type)                    \
static VKAPI_ATTR void VKAPI_CALL                                                  \
vkr_win32_Destroy##name(VkDevice device, VkType object,                             \
                        UNUSED const VkAllocationCallbacks *pAllocator)              \
{                                                                                    \
   if (!(uint64_t)object)                                                            \
      return;                                                                        \
   struct vkr_win32_device_entry *entry = vkr_win32_lookup_device(device);           \
   if (entry)                                                                        \
      vkr_win32_defer_destroy(entry->dev, obj_type, (uint64_t)object);               \
}

/* Generate shims for lightweight metadata object types.
 * Heavy resource types (Buffer, Image, DeviceMemory, Fence, Semaphore)
 * and pool types (CommandPool, DescriptorPool) are NOT deferred to
 * avoid exhausting GPU memory or breaking sub-resource management.
 */
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkDescriptorSetLayout, DescriptorSetLayout, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkPipelineLayout, PipelineLayout, VK_OBJECT_TYPE_PIPELINE_LAYOUT)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkPipeline, Pipeline, VK_OBJECT_TYPE_PIPELINE)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkRenderPass, RenderPass, VK_OBJECT_TYPE_RENDER_PASS)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkShaderModule, ShaderModule, VK_OBJECT_TYPE_SHADER_MODULE)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkFramebuffer, Framebuffer, VK_OBJECT_TYPE_FRAMEBUFFER)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkSampler, Sampler, VK_OBJECT_TYPE_SAMPLER)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkImageView, ImageView, VK_OBJECT_TYPE_IMAGE_VIEW)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkBufferView, BufferView, VK_OBJECT_TYPE_BUFFER_VIEW)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkDescriptorUpdateTemplate, DescriptorUpdateTemplate, VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkSamplerYcbcrConversion, SamplerYcbcrConversion, VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkPipelineCache, PipelineCache, VK_OBJECT_TYPE_PIPELINE_CACHE)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkEvent, Event, VK_OBJECT_TYPE_EVENT)
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkQueryPool, QueryPool, VK_OBJECT_TYPE_QUERY_POOL)
/* Ray-tracing apps (Quake II RTX, Portal RTX, vkd3d-proton games) destroy
 * and recreate VkAccelerationStructureKHR every frame as TLAS rebuilds.
 * Fall under the same Intel handle-recycle bug class as the lightweight
 * metadata types above, so defer them too.
 */
VKR_WIN32_DEFERRED_DESTROY_SHIM(VkAccelerationStructureKHR, AccelerationStructureKHR, VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR)

/* ------------------------------------------------------------------ */
/* Install / remove                                                    */
/* ------------------------------------------------------------------ */

void
vkr_win32_device_install_shim(struct vkr_device *dev, uint32_t ctx_id)
{
   struct vn_device_proc_table *vk = &dev->proc_table;
   struct vkr_win32_device_entry *entry = &dev->shim;
   entry->handle = dev->base.handle.device;
   entry->dev = dev;
   entry->saved_proc_table = *vk;
   AcquireSRWLockExclusive(&device_lock);
   entry->next = devices;
   devices = entry;
   ReleaseSRWLockExclusive(&device_lock);

   /* --- External memory/sync fd→Win32 translation shims --- */
   if (dev->physical_device->host_external_memory_win32 ||
       dev->physical_device->host_external_fence_win32 ||
       dev->physical_device->host_external_semaphore_win32) {
      vk->CreateBuffer = vkr_win32_CreateBuffer;
      vk->CreateImage = vkr_win32_CreateImage;

      if (dev->GetMemoryWin32HandleKHR)
         vk->GetMemoryFdKHR = vkr_win32_GetMemoryFdKHR;
      if (dev->GetFenceWin32HandleKHR)
         vk->GetFenceFdKHR = vkr_win32_GetFenceFdKHR;
      if (dev->GetSemaphoreWin32HandleKHR)
         vk->GetSemaphoreFdKHR = vkr_win32_GetSemaphoreFdKHR;
      if (dev->ImportFenceWin32HandleKHR)
         vk->ImportFenceFdKHR = vkr_win32_ImportFenceFdKHR;
      if (dev->ImportSemaphoreWin32HandleKHR)
         vk->ImportSemaphoreFdKHR = vkr_win32_ImportSemaphoreFdKHR;
   }

   /* --- Intel driver workaround shims --- */
   vk->CreateDescriptorSetLayout = vkr_win32_CreateDescriptorSetLayout;

   const char *stats = getenv("WINQ_VKR_MEMORY_STATS");
   const char *test = getenv("WINQ_VKR_NVIDIA_IMMEDIATE");
   const bool immediate = dev->physical_device->properties.vendorID == 0x10de &&
                          test && !strcmp(test, "1");
   if (stats && !strcmp(stats, "1")) {
      struct vkr_win32_memory_stats *s = calloc(1, sizeof(*s));
      if (s) {
         InitializeSRWLock(&s->lock);
         s->ctx_id = ctx_id;
         s->immediate = immediate;
         s->start_ms = GetTickCount64();
         dev->memory_stats = s;
         vkr_win32_report_memory(dev, "create");
      } else {
         fprintf(stderr, "vkr-memory: diagnostics allocation failed\n");
      }
   }
   /* The NVIDIA A/B switch only skips deferred destruction. */
   if (immediate)
      return;

   /* --- Deferred destruction shims ---
    *
    * Replace all Destroy/Free functions with shims that record the
    * handle for later destruction instead of calling the driver
    * immediately.  This prevents the Intel driver from recycling
    * handle values and hitting its stale-cache bug.
    */
   /* Defer destruction of lightweight metadata objects whose handles
    * are commonly recycled by the Intel driver.  Heavy resource types
    * (Buffer, Image, DeviceMemory) are NOT deferred — keeping them
    * alive would exhaust GPU memory.  Similarly, pool types (CommandPool,
    * DescriptorPool) manage sub-resources and are left alone.
    */
   vk->DestroyDescriptorSetLayout = vkr_win32_DestroyDescriptorSetLayout;
   vk->DestroyPipelineLayout = vkr_win32_DestroyPipelineLayout;
   vk->DestroyPipeline = vkr_win32_DestroyPipeline;
   vk->DestroyRenderPass = vkr_win32_DestroyRenderPass;
   vk->DestroyShaderModule = vkr_win32_DestroyShaderModule;
   vk->DestroyFramebuffer = vkr_win32_DestroyFramebuffer;
   vk->DestroySampler = vkr_win32_DestroySampler;
   vk->DestroyImageView = vkr_win32_DestroyImageView;
   vk->DestroyBufferView = vkr_win32_DestroyBufferView;
   vk->DestroyDescriptorUpdateTemplate = vkr_win32_DestroyDescriptorUpdateTemplate;
   vk->DestroySamplerYcbcrConversion = vkr_win32_DestroySamplerYcbcrConversion;
   vk->DestroyPipelineCache = vkr_win32_DestroyPipelineCache;
   vk->DestroyEvent = vkr_win32_DestroyEvent;
   vk->DestroyQueryPool = vkr_win32_DestroyQueryPool;
   if (vk->DestroyAccelerationStructureKHR)
      vk->DestroyAccelerationStructureKHR = vkr_win32_DestroyAccelerationStructureKHR;

}

void
vkr_win32_device_remove_shim(struct vkr_device *dev)
{
   AcquireSRWLockExclusive(&device_lock);
   for (struct vkr_win32_device_entry **p = &devices; *p; p = &(*p)->next) {
      if (*p == &dev->shim) {
         *p = dev->shim.next;
         dev->proc_table = dev->shim.saved_proc_table;
         break;
      }
   }
   ReleaseSRWLockExclusive(&device_lock);

   if (dev->memory_stats) {
      vkr_win32_report_memory(dev, "pre_destroy");
      free(dev->memory_stats);
      dev->memory_stats = NULL;
   }
}

void
vkr_win32_flush_deferred_destroys(struct vkr_device *dev)
{
   if (!dev->deferred_destroy_count) {
      free(dev->deferred_destroys);
      dev->deferred_destroys = NULL;
      dev->deferred_destroy_capacity = 0;
      return;
   }

   /* At this point the proc table has been restored to real driver
    * functions (by vkr_win32_device_remove_shim) and DeviceWaitIdle
    * has completed, so it is safe to destroy these objects.
    */
   struct vn_device_proc_table *vk = &dev->proc_table;
   VkDevice device = dev->base.handle.device;

   for (uint32_t i = 0; i < dev->deferred_destroy_count; i++) {
      struct vkr_win32_deferred_handle *h = &dev->deferred_destroys[i];
      switch (h->type) {
      case VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT:
         vk->DestroyDescriptorSetLayout(device, (VkDescriptorSetLayout)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_PIPELINE_LAYOUT:
         vk->DestroyPipelineLayout(device, (VkPipelineLayout)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_PIPELINE:
         vk->DestroyPipeline(device, (VkPipeline)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_RENDER_PASS:
         vk->DestroyRenderPass(device, (VkRenderPass)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_SHADER_MODULE:
         vk->DestroyShaderModule(device, (VkShaderModule)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_FRAMEBUFFER:
         vk->DestroyFramebuffer(device, (VkFramebuffer)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_SAMPLER:
         vk->DestroySampler(device, (VkSampler)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_IMAGE_VIEW:
         vk->DestroyImageView(device, (VkImageView)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_BUFFER_VIEW:
         vk->DestroyBufferView(device, (VkBufferView)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE:
         vk->DestroyDescriptorUpdateTemplate(device, (VkDescriptorUpdateTemplate)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION:
         vk->DestroySamplerYcbcrConversion(device, (VkSamplerYcbcrConversion)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_PIPELINE_CACHE:
         vk->DestroyPipelineCache(device, (VkPipelineCache)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_EVENT:
         vk->DestroyEvent(device, (VkEvent)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_QUERY_POOL:
         vk->DestroyQueryPool(device, (VkQueryPool)h->handle, NULL);
         break;
      case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR:
         if (vk->DestroyAccelerationStructureKHR)
            vk->DestroyAccelerationStructureKHR(device,
               (VkAccelerationStructureKHR)h->handle, NULL);
         break;
      default:
         vkr_log("win32 shim: unexpected deferred type %u", (uint32_t)h->type);
         break;
      }
   }

   free(dev->deferred_destroys);
   dev->deferred_destroys = NULL;
   dev->deferred_destroy_count = 0;
   dev->deferred_destroy_capacity = 0;
}

#endif /* _WIN32 */
