/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_device_memory.h"

#include <inttypes.h>
#include <math.h>

#include "util/anon_file.h"

#include "venus-protocol/vn_protocol_renderer_transport.h"

#include "vkr_device_memory_gen.h"
#include "vkr_metal_helpers.h"
#include "vkr_physical_device.h"

static bool
vkr_get_fd_info_from_resource_info(struct vkr_context *ctx,
                                   const VkImportMemoryResourceInfoMESA *res_info,
                                   VkImportMemoryFdInfoKHR *out)
{
   struct vkr_resource *res = vkr_context_get_resource(ctx, res_info->resourceId);
   if (!res) {
      /* Not a protocol violation on this stack, so no vkr_context_set_fatal: the adapter
       * attaches a resource only when it can export an fd, and IGNORES iovec-only guest
       * memory ("attach of res N with no fd") -- so a res id the guest legitimately holds
       * can be missing here.  The one importer that hits this is Xorg's glamor smooth
       * takeover (-background none, hardcoded in sddm): it imports the boot framebuffer,
       * a classic CREATE_2D resource with no host storage.  Setting the context fatal
       * turned that one doomed import into a CS error, device loss, and an X server that
       * dies before writing its display number -- the greeter black-screen loop.  The
       * caller returns VK_ERROR_INVALID_EXTERNAL_HANDLE, glamor skips the copy, and the
       * greeter comes up.
       */
      vkr_log("failed to import resource: invalid res_id %u (returning error, not fatal)",
              res_info->resourceId);
      return false;
   }

   VkExternalMemoryHandleTypeFlagBits handle_type;
   switch (res->fd_type) {
   case VIRGL_RESOURCE_FD_DMABUF:
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      break;
   case VIRGL_RESOURCE_FD_OPAQUE:
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
      break;
   default:
      return false;
   }

   int fd = os_dupfd_cloexec(res->u.fd);
   if (fd < 0)
      return false;

   *out = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = res_info->pNext,
      .fd = fd,
      .handleType = handle_type,
   };
   return true;
}

#if defined(HAVE_LINUX_UDMABUF_H) && defined(HAVE_MEMFD_CREATE)
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

static VkResult
vkr_udmabuf_get_fd_info_from_allocation_info(struct vkr_physical_device *physical_dev,
                                             const VkMemoryAllocateInfo *alloc_info,
                                             int *out_udmabuf_fd,
                                             VkImportMemoryFdInfoKHR *out_fd_info)
{
   int memfd = -1;
   int udmabuf_fd = -1;
   int fd = -1;

   memfd = memfd_create("vkr-udmabuf", MFD_CLOEXEC | MFD_ALLOW_SEALING);
   if (memfd < 0) {
      vkr_log("memfd_create failed (%s)", strerror(errno));
      goto fail;
   }

   const size_t size = align(alloc_info->allocationSize, getpagesize());
   int ret = ftruncate(memfd, size);
   if (ret) {
      vkr_log("ftruncate failed (%s)", strerror(errno));
      goto fail;
   }

   ret = fcntl(memfd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW);
   if (ret) {
      vkr_log("fcntl F_ADD_SEALS failed (%s)", strerror(errno));
      goto fail;
   }

   const struct udmabuf_create create = {
      .memfd = memfd,
      .flags = UDMABUF_FLAGS_CLOEXEC,
      .size = size,
   };
   udmabuf_fd = ioctl(physical_dev->udmabuf_dev_fd, UDMABUF_CREATE, &create);
   if (udmabuf_fd < 0) {
      vkr_log("ioctl UDMABUF_CREATE failed (%s)", strerror(errno));
      goto fail;
   }

   fd = os_dupfd_cloexec(udmabuf_fd);
   if (fd < 0) {
      vkr_log("os_dupfd_cloexec failed (%s)", strerror(errno));
      goto fail;
   }

   close(memfd);

   *out_udmabuf_fd = udmabuf_fd;
   *out_fd_info = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = alloc_info->pNext,
      .fd = fd,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };

   return VK_SUCCESS;

fail:
   if (udmabuf_fd >= 0)
      close(udmabuf_fd);
   if (memfd >= 0)
      close(memfd);
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#else  /* HAVE_LINUX_UDMABUF_H && HAVE_MEMFD_CREATE */

static inline VkResult
vkr_udmabuf_get_fd_info_from_allocation_info(
   UNUSED struct vkr_physical_device *physical_dev,
   UNUSED const VkMemoryAllocateInfo *alloc_info,
   UNUSED int *out_udmabuf_fd,
   UNUSED VkImportMemoryFdInfoKHR *out_fd_info)
{
   vkr_log("udmabuf_allocation is not enabled");
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#endif /* HAVE_LINUX_UDMABUF_H && HAVE_MEMFD_CREATE */

#ifdef ENABLE_GBM_ALLOCATION
#include <gbm.h>

#define GBM_BO_USE_SW_READ_RARELY (1 << 10)
#define GBM_BO_USE_SW_WRITE_RARELY (1 << 12)

static inline int
vkr_gbm_bo_get_fd(void *gbm_bo)
{
   assert(gbm_bo);

   /* gbm_bo_get_fd returns negative error code on failure */
   return gbm_bo_get_fd(gbm_bo);
}

static inline void
vkr_gbm_bo_destroy(void *gbm_bo)
{
   gbm_bo_destroy(gbm_bo);
}

static VkResult
vkr_gbm_get_fd_info_from_allocation_info(struct vkr_physical_device *physical_dev,
                                         const VkMemoryAllocateInfo *alloc_info,
                                         void **out_gbm_bo,
                                         VkImportMemoryFdInfoKHR *out_fd_info)
{
   const uint32_t flags =
      GBM_BO_USE_LINEAR | GBM_BO_USE_SW_READ_RARELY | GBM_BO_USE_SW_WRITE_RARELY;
   struct gbm_bo *gbm_bo;
   int fd = -1;

   assert(physical_dev->gbm_device);

   /*
    * Reject here for simplicity. Letting VkPhysicalDeviceVulkan11Properties return
    * min(maxMemoryAllocationSize, UINT32_MAX) will affect unmappable scenarios.
    */
   if (alloc_info->allocationSize > UINT32_MAX)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   /* Page alignment is used on all implementations we support. */
   const uint32_t alloc_size = align(alloc_info->allocationSize, getpagesize());
#ifdef MINIGBM
   const uint32_t format = GBM_FORMAT_R8;
   const uint32_t width = alloc_size;
   const uint32_t height = 1;
#else
   /* Mesa gbm has texture size limitations, so we can't rely on R8 here. Instead, we
    * allocate a large enough linear rgba8 buffer.
    */
   const uint32_t format = GBM_FORMAT_ABGR8888;
   const uint8_t pixel_bytes = 4;
   const uint32_t width =
      (uint32_t)ceil(sqrt((alloc_size + pixel_bytes - 1) / pixel_bytes));
   const uint32_t height = width;
#endif /* MINIGBM */

   gbm_bo = gbm_bo_create(physical_dev->gbm_device, width, height, format, flags);
   if (!gbm_bo)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   fd = vkr_gbm_bo_get_fd(gbm_bo);
   if (fd < 0) {
      vkr_gbm_bo_destroy(gbm_bo);
      return fd == -EMFILE ? VK_ERROR_TOO_MANY_OBJECTS : VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *out_gbm_bo = (void *)gbm_bo;
   *out_fd_info = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = alloc_info->pNext,
      .fd = fd,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   return VK_SUCCESS;
}

#else

static inline int
vkr_gbm_bo_get_fd(ASSERTED void *gbm_bo)
{
   vkr_log("minigbm_allocation is not enabled");
   assert(!gbm_bo);
   return -1;
}

static inline void
vkr_gbm_bo_destroy(ASSERTED void *gbm_bo)
{
   vkr_log("minigbm_allocation is not enabled");
   assert(!gbm_bo);
}

static inline VkResult
vkr_gbm_get_fd_info_from_allocation_info(UNUSED struct vkr_physical_device *physical_dev,
                                         UNUSED const VkMemoryAllocateInfo *alloc_info,
                                         UNUSED void **out_gbm_bo,
                                         UNUSED VkImportMemoryFdInfoKHR *out_fd_info)
{
   vkr_log("minigbm_allocation is not enabled");
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#endif /* ENABLE_GBM_ALLOCATION */

static void
vkr_dispatch_vkAllocateMemory(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkAllocateMemory *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vkr_physical_device *physical_dev = dev->physical_device;

   VkMemoryAllocateInfo *alloc_info = (VkMemoryAllocateInfo *)args->pAllocateInfo;
   const uint32_t mem_type_index = alloc_info->memoryTypeIndex;
   if (unlikely(mem_type_index >= physical_dev->memory_properties.memoryTypeCount)) {
      args->ret = VK_ERROR_UNKNOWN;
      return;
   }

   /* translate VkImportMemoryResourceInfoMESA into VkImportMemoryFdInfoKHR in place */
   VkImportMemoryFdInfoKHR local_import_info = { .fd = -1 };
   VkImportMemoryResourceInfoMESA *res_info = NULL;
   VkBaseInStructure *prev_of_res_info = vkr_find_prev_struct(
      alloc_info, VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA);
   if (prev_of_res_info) {
      res_info = (VkImportMemoryResourceInfoMESA *)prev_of_res_info->pNext;
      if (!vkr_get_fd_info_from_resource_info(ctx, res_info, &local_import_info)) {
         args->ret = VK_ERROR_INVALID_EXTERNAL_HANDLE;
         return;
      }

      prev_of_res_info->pNext = (const struct VkBaseInStructure *)&local_import_info;
   }

   VkExportMemoryAllocateInfo *export_info =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);

   /* track if driver has requested export allocation */
   const bool might_export = export_info && export_info->handleTypes;

   /* XXX Force dma_buf/opaque fd export or gbm bo import until a new extension that
    * supports direct export from host visible memory
    *
    * Most VkImage and VkBuffer are non-external while most VkDeviceMemory are external
    * if allocated with a host visible memory type. We still violate the spec by binding
    * external memory to non-external image or buffer, which needs spec changes with a
    * new extension.
    *
    * Skip forcing external if a valid VkImportMemoryResourceInfoMESA is provided, since
    * the mapping will be directly set up from the existing virgl resource.
    */
   const uint32_t property_flags =
      physical_dev->memory_properties.memoryTypes[mem_type_index].propertyFlags;
   uint32_t valid_fd_types = 0;
   int udmabuf_fd = -1;
   void *gbm_bo = NULL;
   struct vkr_mtl_shm *mtl_shm = NULL;
   VkExportMemoryAllocateInfo local_export_info;
   VkImportMemoryMetalHandleInfoEXT local_metal_import;

   /* a later import of the static BAR must keep these, or cannot replace the memory */
   const VkMemoryAllocateFlagsInfo *flags_info =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
   const VkMemoryDedicatedAllocateInfo *dedicated_info =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
   const VkMemoryAllocateFlags alloc_flags = flags_info ? flags_info->flags : 0;
   const uint32_t alloc_device_mask = flags_info ? flags_info->deviceMask : 0;
   const bool no_reimport =
      (alloc_flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT) || res_info ||
      (dedicated_info && (dedicated_info->image != VK_NULL_HANDLE ||
                          dedicated_info->buffer != VK_NULL_HANDLE));

   const char *static_bar_env = getenv("CROSVM_PKVM_STATIC_BAR");
   const bool pkvm_static_bar = static_bar_env && static_bar_env[0] == '1';

   /* Under CROSVM_PKVM_STATIC_BAR=1, pKVM cannot map host dma_buf/opaque_fd VM_PFNMAP
    * memory into Stage-2. Strip DMA_BUF_BIT_EXT and OPAQUE_FD_BIT unconditionally so
    * vkAllocateMemory allocates plain host-visible memory upgraded via
    * VK_EXT_external_memory_host at RESOURCE_MAP_BLOB time. */
   if (pkvm_static_bar && export_info) {
      export_info->handleTypes &= ~(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
                                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
      if (export_info->handleTypes == 0) {
         /* Unlink empty VkExportMemoryAllocateInfo from alloc_info->pNext chain. */
         VkBaseInStructure *prev = vkr_find_prev_struct(
            alloc_info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
         if (prev)
            prev->pNext = export_info->pNext;
         export_info = NULL;
      }
   }

   if ((property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !res_info &&
       !(pkvm_static_bar && !export_info)) {
      /* An implementation can support dma_buf import along with opaque fd export/import.
       * If the client driver is using external memory and requesting dma_buf, without
       * dma_buf fd export support, we must use gbm bo import path instead of forcing
       * opaque fd export. e.g. the client driver uses external memory for wsi image.
       */
      const bool no_dma_buf_export =
         !export_info ||
         !(export_info->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
      const bool force_gbm_import = !!physical_dev->gbm_device;
      const bool force_udmabuf_import = physical_dev->udmabuf_dev_fd >= 0;
      if (!(force_gbm_import || force_udmabuf_import) &&
          (physical_dev->is_dma_buf_fd_export_supported ||
           (physical_dev->is_opaque_fd_export_supported && no_dma_buf_export))) {
         const VkExternalMemoryHandleTypeFlagBits handle_type =
            physical_dev->is_dma_buf_fd_export_supported
               ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
               : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
         if (export_info) {
            export_info->handleTypes |= handle_type;
         } else {
            local_export_info = (const VkExportMemoryAllocateInfo){
               .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
               .pNext = alloc_info->pNext,
               .handleTypes = handle_type,
            };
            export_info = &local_export_info;
            alloc_info->pNext = &local_export_info;

            if (handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT) {
               /* Guest virtgpu kernel aligns up blob mem size to the page boundary. No
                * matter dma-buf or opaque fd export allocation, the actual allocation
                * in most cases would follow the same padding. For dma-buf, we are able
                * to allocate and validate via lseek below. For opaque fd, Vulkan spec
                * requires to use the same size with allocation time for the mapper,
                * either vkr_allocator or vulkano, to import and populate the mapping.
                * Accessible mapping given by vkMapMemory is normally limited to just the
                * alloc size. When KVM register the mappings to guest pci bar, that
                * involves an invalid chunk towards the end of the page boundary. As a
                * result, any guest side accelerated instructions that rely on the
                * paddings can end up with Illegal instruction error. The most common
                * trigger is via memcpy'ing valid range to the guest side mapped buffer
                * memory, and then, e.g. __memcpy_avx_unaligned_erms  can hit the error.
                */
               alloc_info->allocationSize =
                  align(alloc_info->allocationSize, getpagesize());
            }
         }
      } else if (physical_dev->EXT_external_memory_metal) {
         /* Allocate shm and wrap as a MTLBuffer for import. */
         mtl_shm = vkr_mtl_shm_alloc(dev->mtl_device, alloc_info->allocationSize);
         if (!mtl_shm) {
            args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
            return;
         }

         local_metal_import = (VkImportMemoryMetalHandleInfoEXT){
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_METAL_HANDLE_INFO_EXT,
            .pNext = alloc_info->pNext,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT,
            .handle = mtl_shm->mtl_buffer,
         };
         alloc_info->pNext = &local_metal_import;
         alloc_info->allocationSize = mtl_shm->shm_size;
         valid_fd_types = 1 << VIRGL_RESOURCE_FD_SHM;
      } else if (physical_dev->EXT_external_memory_dma_buf) {
         /* Allocate dma_buf externally and force to import. */
         if (export_info) {
            /* Strip export info since valid_fd_types can only be dma_buf here. */
            VkBaseInStructure *prev_of_export_info = vkr_find_prev_struct(
               alloc_info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);

            prev_of_export_info->pNext = export_info->pNext;
            export_info = NULL;
         }

         if (force_udmabuf_import) {
            /* To be noted, there are 2 limits for udmabuf:
             * - list_limit: udmabuf_create_list->count limit. Default is 1024.
             * - size_limit_mb: Max size of a dmabuf, in megabytes. Default is 64.
             */
            args->ret = vkr_udmabuf_get_fd_info_from_allocation_info(
               physical_dev, alloc_info, &udmabuf_fd, &local_import_info);
         } else {
            args->ret = vkr_gbm_get_fd_info_from_allocation_info(
               physical_dev, alloc_info, &gbm_bo, &local_import_info);
         }
         if (args->ret != VK_SUCCESS)
            return;

         alloc_info->pNext = &local_import_info;
         valid_fd_types = 1 << VIRGL_RESOURCE_FD_DMABUF;
      }
   }

   if (export_info) {
      if (export_info->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)
         valid_fd_types |= 1 << VIRGL_RESOURCE_FD_OPAQUE;
      if (export_info->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
         valid_fd_types |= 1 << VIRGL_RESOURCE_FD_DMABUF;
   }

   struct vkr_device_memory *mem = vkr_device_memory_create_and_add(ctx, args);
   if (!mem) {
      vkr_log("vkAllocateMemory failed: ret=%d size=%" PRIu64 " mem_type=%u props=0x%x",
              args->ret, alloc_info->allocationSize, mem_type_index, property_flags);
      if (local_import_info.fd >= 0)
         close(local_import_info.fd);
      if (gbm_bo)
         vkr_gbm_bo_destroy(gbm_bo);
      vkr_mtl_shm_free(mtl_shm);
      return;
   }

   mem->device = dev;
   mem->might_export = might_export;
   mem->property_flags = property_flags;
   mem->valid_fd_types = valid_fd_types;
   mem->udmabuf_fd = udmabuf_fd;
   mem->gbm_bo = gbm_bo;
   mem->mtl_shm = mtl_shm;
   mem->allocation_size = alloc_info->allocationSize;
   mem->memory_type_index = mem_type_index;
   mem->no_reimport = no_reimport;
   mem->alloc_flags = alloc_flags;
   mem->alloc_device_mask = alloc_device_mask;
}

static void
vkr_dispatch_vkFreeMemory(struct vn_dispatch_context *dispatch,
                          struct vn_command_vkFreeMemory *args)
{
   TRACE_FUNC();
   struct vkr_device_memory *mem = vkr_device_memory_from_handle(args->memory);
   if (!mem)
      return;

   vkr_device_memory_release(dispatch->data, mem);
   vkr_device_memory_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetDeviceMemoryCommitment(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceMemoryCommitment *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceMemoryCommitment_args_handle(args);
   vk->GetDeviceMemoryCommitment(args->device, args->memory,
                                 args->pCommittedMemoryInBytes);
}

static void
vkr_dispatch_vkGetDeviceMemoryOpaqueCaptureAddress(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceMemoryOpaqueCaptureAddress *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceMemoryOpaqueCaptureAddress_args_handle(args);
   args->ret = vk->GetDeviceMemoryOpaqueCaptureAddress(args->device, args->pInfo);
}

static void
vkr_dispatch_vkGetMemoryResourcePropertiesMESA(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetMemoryResourcePropertiesMESA *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   struct vkr_resource *res = vkr_context_get_resource(ctx, args->resourceId);
   if (!res) {
      vkr_log("failed to query resource props: invalid res_id %u", args->resourceId);
      vkr_context_set_fatal(ctx);
      return;
   }

   if (res->fd_type != VIRGL_RESOURCE_FD_DMABUF) {
      args->ret = VK_ERROR_INVALID_EXTERNAL_HANDLE;
      return;
   }

   static const VkExternalMemoryHandleTypeFlagBits handle_type =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   VkMemoryFdPropertiesKHR mem_fd_props = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
      .pNext = NULL,
      .memoryTypeBits = 0,
   };
   vn_replace_vkGetMemoryResourcePropertiesMESA_args_handle(args);
   args->ret =
      vk->GetMemoryFdPropertiesKHR(args->device, handle_type, res->u.fd, &mem_fd_props);
   if (args->ret != VK_SUCCESS)
      return;

   args->pMemoryResourceProperties->memoryTypeBits = mem_fd_props.memoryTypeBits;

   VkMemoryResourceAllocationSizePropertiesMESA *alloc_size_props =
      vkr_find_struct(args->pMemoryResourceProperties->pNext,
                      VK_STRUCTURE_TYPE_MEMORY_RESOURCE_ALLOCATION_SIZE_PROPERTIES_MESA);
   if (alloc_size_props)
      alloc_size_props->allocationSize = res->size;
}

void
vkr_context_init_device_memory_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkAllocateMemory = vkr_dispatch_vkAllocateMemory;
   dispatch->dispatch_vkFreeMemory = vkr_dispatch_vkFreeMemory;
   dispatch->dispatch_vkMapMemory = NULL;
   dispatch->dispatch_vkUnmapMemory = NULL;
   dispatch->dispatch_vkFlushMappedMemoryRanges = NULL;
   dispatch->dispatch_vkInvalidateMappedMemoryRanges = NULL;
   dispatch->dispatch_vkGetDeviceMemoryCommitment =
      vkr_dispatch_vkGetDeviceMemoryCommitment;
   dispatch->dispatch_vkGetDeviceMemoryOpaqueCaptureAddress =
      vkr_dispatch_vkGetDeviceMemoryOpaqueCaptureAddress;

   dispatch->dispatch_vkGetMemoryResourcePropertiesMESA =
      vkr_dispatch_vkGetMemoryResourcePropertiesMESA;
}

void
vkr_device_memory_release(struct vkr_context *ctx, struct vkr_device_memory *mem)
{
   vkr_context_detach_device_memory(ctx, mem);
   vkr_device_memory_clear_bar_mapping(mem);
   vkr_mtl_shm_free(mem->mtl_shm);
   if (mem->gbm_bo)
      vkr_gbm_bo_destroy(mem->gbm_bo);
   if (mem->udmabuf_fd >= 0)
      close(mem->udmabuf_fd);
}

void
vkr_device_memory_mark_bound(struct vkr_device_memory *mem)
{
   if (!mem || !mem->device)
      return;

   mtx_lock(&mem->device->shadow_bar_mutex);
   mem->bound = true;
   mtx_unlock(&mem->device->shadow_bar_mutex);
}

/* Allocations up to this size are captured before and published after larger ones. */
#define VKR_SHADOW_CAPTURE_MAX_SIZE (64u * 1024)

/* Copy to dst every word of src that differs from base, and update base to match. Words the
 * other side changed are left alone.
 */
static void
vkr_shadow_merge(void *restrict dst,
                 const void *restrict src,
                 void *restrict base,
                 uint64_t size)
{
   const size_t block_size = 256;

   for (uint64_t off = 0; off < size; off += block_size) {
      const size_t len = size - off < block_size ? (size_t)(size - off) : block_size;
      uint8_t *d = (uint8_t *)dst + off;
      const uint8_t *s = (const uint8_t *)src + off;
      uint8_t *b = (uint8_t *)base + off;

      /* src may change while it is read: use a single copy for the compare and the store */
      uint8_t tmp[256];
      memcpy(tmp, s, len);
      if (!memcmp(tmp, b, len))
         continue;

      for (size_t i = 0; i < len; i += sizeof(uint32_t)) {
         const size_t n = len - i < sizeof(uint32_t) ? len - i : sizeof(uint32_t);
         if (memcmp(tmp + i, b + i, n)) {
            memcpy(d + i, tmp + i, n);
            memcpy(b + i, tmp + i, n);
         }
      }
   }
}

static void
vkr_device_memory_sync_range(struct vkr_device_memory *mem, bool to_host)
{
   if (mem->property_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
      return;

   struct vn_device_proc_table *vk = &mem->device->proc_table;
   const VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
      .memory = mem->base.handle.device_memory,
      .size = VK_WHOLE_SIZE,
   };
   if (to_host)
      vk->FlushMappedMemoryRanges(mem->device->base.handle.device, 1, &range);
   else
      vk->InvalidateMappedMemoryRanges(mem->device->base.handle.device, 1, &range);
}

/* Must be called with shadow_bar_mutex held. */
static void
vkr_device_memory_clear_bar_mapping_locked(struct vkr_device_memory *mem)
{
   struct vkr_device *dev = mem->device;

   if (mem->is_shadow_bar) {
      list_del(&mem->shadow_bar_head);
      mem->is_shadow_bar = false;
   }
   free(mem->shadow_base);
   mem->shadow_base = NULL;
   free(mem->shadow_capture);
   mem->shadow_capture = NULL;
   if (mem->host_mapped_ptr) {
      dev->proc_table.UnmapMemory(dev->base.handle.device,
                                  mem->base.handle.device_memory);
      mem->host_mapped_ptr = NULL;
   }
   mem->bar_ptr = NULL;
   mem->bar_size = 0;
}

/* Replace the host allocation with an import of the BAR slice itself. */
static bool
vkr_device_memory_import_bar(struct vkr_device_memory *mem, void *bar_ptr, uint64_t size)
{
   struct vkr_device *dev = mem->device;
   struct vn_device_proc_table *vk = &dev->proc_table;
   VkDevice vk_dev = dev->base.handle.device;

   if (mem->bound || mem->no_reimport || mem->might_export ||
       !dev->physical_device->EXT_external_memory_host ||
       !dev->get_memory_host_pointer_properties || ((uintptr_t)bar_ptr & 4095u))
      return false;

   const uint64_t page_size = (uint64_t)getpagesize();
   const uint64_t aligned_size = (mem->allocation_size + page_size - 1) & ~(page_size - 1);
   if (aligned_size > size)
      return false;

   VkMemoryHostPointerPropertiesEXT props = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
   };
   if (dev->get_memory_host_pointer_properties(
          vk_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, bar_ptr,
          &props) != VK_SUCCESS ||
       !props.memoryTypeBits)
      return false;

   const VkMemoryAllocateFlagsInfo flags_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
      .flags = mem->alloc_flags,
      .deviceMask = mem->alloc_device_mask,
   };
   const VkImportMemoryHostPointerInfoEXT import_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
      .pNext = mem->alloc_flags ? &flags_info : NULL,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
      .pHostPointer = bar_ptr,
   };
   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_info,
      .allocationSize = aligned_size,
      .memoryTypeIndex = (props.memoryTypeBits & (1u << mem->memory_type_index))
                            ? mem->memory_type_index
                            : (uint32_t)__builtin_ctz(props.memoryTypeBits),
   };
   VkDeviceMemory imported = VK_NULL_HANDLE;
   if (vk->AllocateMemory(vk_dev, &alloc_info, NULL, &imported) != VK_SUCCESS)
      return false;

   vk->FreeMemory(vk_dev, mem->base.handle.device_memory, NULL);
   mem->base.handle.device_memory = imported;
   mem->is_hostptr_bar = true;
   return true;
}

/* Keep the host allocation and mirror it to and from the BAR slice. */
static bool
vkr_device_memory_shadow_bar(struct vkr_device_memory *mem)
{
   struct vkr_device *dev = mem->device;
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!(mem->property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
      return false;

   mem->shadow_base = malloc((size_t)mem->bar_size);
   if (!mem->shadow_base)
      return false;
   if (mem->bar_size <= VKR_SHADOW_CAPTURE_MAX_SIZE) {
      mem->shadow_capture = malloc((size_t)mem->bar_size);
      if (!mem->shadow_capture)
         return false;
   }

   void *mapped = NULL;
   if (vk->MapMemory(dev->base.handle.device, mem->base.handle.device_memory, 0,
                     VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS ||
       !mapped)
      return false;
   mem->host_mapped_ptr = mapped;

   /* The guest has not seen the BAR slice yet, while the GPU may have used the memory. */
   vkr_device_memory_sync_range(mem, false);
   memcpy(mem->shadow_base, mapped, (size_t)mem->bar_size);
   memcpy(mem->bar_ptr, mem->shadow_base, (size_t)mem->bar_size);

   /* Sorted from large to small, and from new to old for the same size. */
   struct list_head *pos = &dev->shadow_bar_mems;
   list_for_each_entry (struct vkr_device_memory, it, &dev->shadow_bar_mems,
                        shadow_bar_head) {
      if (it->bar_size <= mem->bar_size) {
         pos = &it->shadow_bar_head;
         break;
      }
   }
   list_addtail(&mem->shadow_bar_head, pos);
   mem->is_shadow_bar = true;
   return true;
}

bool
vkr_device_memory_set_bar_mapping(struct vkr_device_memory *mem,
                                  void *bar_ptr,
                                  uint64_t size)
{
   if (!mem || !mem->device || !bar_ptr || !size)
      return false;

   struct vkr_device *dev = mem->device;

   mtx_lock(&dev->shadow_bar_mutex);

   vkr_device_memory_clear_bar_mapping_locked(mem);

   /* A recycled BAR slice still holds the data of its previous user. */
   memset(bar_ptr, 0, (size_t)size);
   mem->bar_ptr = bar_ptr;
   mem->bar_size = size < mem->allocation_size ? size : mem->allocation_size;

   const bool ok = vkr_device_memory_import_bar(mem, bar_ptr, size) ||
                   vkr_device_memory_shadow_bar(mem);
   if (!ok) {
      vkr_log("static BAR mapping failed: size=%" PRIu64 " props=0x%x", size,
              mem->property_flags);
      vkr_device_memory_clear_bar_mapping_locked(mem);
   }

   mtx_unlock(&dev->shadow_bar_mutex);
   return ok;
}

void
vkr_device_memory_clear_bar_mapping(struct vkr_device_memory *mem)
{
   if (!mem || !mem->device)
      return;

   mtx_lock(&mem->device->shadow_bar_mutex);
   vkr_device_memory_clear_bar_mapping_locked(mem);
   mtx_unlock(&mem->device->shadow_bar_mutex);
}

bool
vkr_device_has_shadow_bar(struct vkr_device *dev)
{
   mtx_lock(&dev->shadow_bar_mutex);
   const bool has_shadow = !list_is_empty(&dev->shadow_bar_mems);
   mtx_unlock(&dev->shadow_bar_mutex);
   return has_shadow;
}

void
vkr_device_sync_shadow_bar_to_host(struct vkr_device *dev)
{
   mtx_lock(&dev->shadow_bar_mutex);
   list_for_each_entry (struct vkr_device_memory, mem, &dev->shadow_bar_mems,
                        shadow_bar_head) {
      vkr_shadow_merge(mem->host_mapped_ptr, mem->bar_ptr, mem->shadow_base,
                       mem->bar_size);
      vkr_device_memory_sync_range(mem, true);
   }
   mtx_unlock(&dev->shadow_bar_mutex);
}

void
vkr_device_sync_shadow_bar_to_guest(struct vkr_device *dev)
{
   /* Mesa's Venus driver polls feedback slots that the GPU writes after the results they
    * announce. They live in small buffers created early on. Capture the small allocations
    * first and publish them last, so that the guest never sees a slot before its results.
    */
   mtx_lock(&dev->shadow_bar_mutex);
   list_for_each_entry_rev (struct vkr_device_memory, mem, &dev->shadow_bar_mems,
                            shadow_bar_head) {
      if (!mem->shadow_capture)
         break;
      vkr_device_memory_sync_range(mem, false);
      memcpy(mem->shadow_capture, mem->host_mapped_ptr, (size_t)mem->bar_size);
      atomic_thread_fence(memory_order_seq_cst);
   }
   list_for_each_entry (struct vkr_device_memory, mem, &dev->shadow_bar_mems,
                        shadow_bar_head) {
      const void *src = mem->shadow_capture;
      if (!src) {
         vkr_device_memory_sync_range(mem, false);
         src = mem->host_mapped_ptr;
      }
      vkr_shadow_merge(mem->bar_ptr, src, mem->shadow_base, mem->bar_size);
      atomic_thread_fence(memory_order_seq_cst);
   }
   mtx_unlock(&dev->shadow_bar_mutex);
}

bool
vkr_device_memory_export_blob(struct vkr_device_memory *mem,
                              uint64_t blob_size,
                              uint32_t blob_flags,
                              struct virgl_context_blob *out_blob)
{
   TRACE_FUNC();

   /* a memory can only be exported once; we don't want two resources to point
    * to the same storage.
    */
   if (mem->exported)
      return false;

   uint32_t map_info = VIRGL_RENDERER_MAP_CACHE_NONE;
   if (blob_flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) {
      const bool visible = mem->property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
      const bool coherent = mem->property_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      const bool cached = mem->property_flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
      if (!visible)
         return false;

      /* XXX guessed */
      map_info = (coherent && cached) ? VIRGL_RENDERER_MAP_CACHE_CACHED
                                      : VIRGL_RENDERER_MAP_CACHE_WC;
   }

   if (mem->mtl_shm && mem->mtl_shm->shm_fd >= 0) {
      mem->exported = true;
      *out_blob = (struct virgl_context_blob){
         .type = VIRGL_RESOURCE_FD_SHM,
         .u.fd = os_dupfd_cloexec(mem->mtl_shm->shm_fd),
         .map_info = map_info,
      };
      return out_blob->u.fd >= 0;
   }

   const bool can_export_dma_buf = mem->valid_fd_types & (1 << VIRGL_RESOURCE_FD_DMABUF);
   const bool can_export_opaque = mem->valid_fd_types & (1 << VIRGL_RESOURCE_FD_OPAQUE);
   const char *static_bar_env = getenv("CROSVM_PKVM_STATIC_BAR");
   const bool pkvm_static_bar = static_bar_env && static_bar_env[0] == '1';
   if (pkvm_static_bar &&
       !can_export_dma_buf && !can_export_opaque) {
      int fd = os_create_anonymous_file(getpagesize(), "vkr-static-bar");
      if (fd < 0) {
         vkr_log("static-bar placeholder shm creation failed (%s)", strerror(errno));
         return false;
      }
      mem->exported = true;
      *out_blob = (struct virgl_context_blob){
         .type = VIRGL_RESOURCE_FD_SHM,
         .u.fd = fd,
         .map_info = map_info,
      };
      return true;
   }
   enum virgl_resource_fd_type fd_type;
   VkExternalMemoryHandleTypeFlagBits handle_type;
   struct virgl_resource_vulkan_info vulkan_info;
   if (blob_flags & VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE) {
      if (can_export_dma_buf) {
         fd_type = VIRGL_RESOURCE_FD_DMABUF;
         handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      } else if (can_export_opaque) {
         fd_type = VIRGL_RESOURCE_FD_OPAQUE;
         handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

         STATIC_ASSERT(sizeof(vulkan_info.device_uuid) == VK_UUID_SIZE);
         STATIC_ASSERT(sizeof(vulkan_info.driver_uuid) == VK_UUID_SIZE);

         const VkPhysicalDeviceIDProperties *id_props =
            &mem->device->physical_device->id_properties;
         memcpy(vulkan_info.device_uuid, id_props->deviceUUID, VK_UUID_SIZE);
         memcpy(vulkan_info.driver_uuid, id_props->driverUUID, VK_UUID_SIZE);

         vulkan_info.allocation_size = mem->allocation_size;
         vulkan_info.memory_type_index = mem->memory_type_index;
      } else if (pkvm_static_bar) {
         int fd = os_create_anonymous_file(getpagesize(), "vkr-static-bar-xdev");
         if (fd < 0) {
            vkr_log("static-bar xdev placeholder shm creation failed (%s)", strerror(errno));
            return false;
         }
         mem->exported = true;
         *out_blob = (struct virgl_context_blob){
            .type = VIRGL_RESOURCE_FD_SHM,
            .u.fd = fd,
            .map_info = map_info,
         };
         return true;
      } else {
         return false;
      }
   } else if (can_export_dma_buf) {
      /* prefer dmabuf for easier mapping? */
      fd_type = VIRGL_RESOURCE_FD_DMABUF;
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   } else if (can_export_opaque) {
      /* prefer opaque for performance? */
      fd_type = VIRGL_RESOURCE_FD_OPAQUE;
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

      STATIC_ASSERT(sizeof(vulkan_info.device_uuid) == VK_UUID_SIZE);
      STATIC_ASSERT(sizeof(vulkan_info.driver_uuid) == VK_UUID_SIZE);

      const VkPhysicalDeviceIDProperties *id_props =
         &mem->device->physical_device->id_properties;
      memcpy(vulkan_info.device_uuid, id_props->deviceUUID, VK_UUID_SIZE);
      memcpy(vulkan_info.driver_uuid, id_props->driverUUID, VK_UUID_SIZE);

      vulkan_info.allocation_size = mem->allocation_size;
      vulkan_info.memory_type_index = mem->memory_type_index;
   } else {
      vkr_log("mem is not exportable");
      return false;
   }

   int fd;
   if (mem->udmabuf_fd >= 0) {
      fd = os_dupfd_cloexec(mem->udmabuf_fd);
      if (fd < 0) {
         vkr_log("mem udmabuf fd dup failed (%s)", strerror(errno));
         return false;
      }
   } else if (mem->gbm_bo) {
      assert(handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
      assert(can_export_dma_buf && !can_export_opaque);

      fd = vkr_gbm_bo_get_fd(mem->gbm_bo);
      if (fd < 0) {
         vkr_log("mem gbm bo export failed (ret %d)", fd);
         return false;
      }
   } else {
      struct vn_device_proc_table *vk = &mem->device->proc_table;
      const VkMemoryGetFdInfoKHR fd_info = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
         .memory = mem->base.handle.device_memory,
         .handleType = handle_type,
      };
      VkResult ret = vk->GetMemoryFdKHR(mem->device->base.handle.device, &fd_info, &fd);
      if (ret != VK_SUCCESS) {
         vkr_log("mem fd export failed (vk ret %d)", ret);
         return false;
      }
   }

   if (fd_type == VIRGL_RESOURCE_FD_DMABUF) {
      const off_t dma_buf_size = lseek(fd, 0, SEEK_END);
      if (dma_buf_size < 0 || (uint64_t)dma_buf_size < blob_size) {
         vkr_log("mem dma_buf_size %lld < blob_size %" PRIu64, (long long)dma_buf_size,
                 blob_size);
         close(fd);
         return false;
      }
   }

   mem->exported = true;

   *out_blob = (struct virgl_context_blob){
      .type = fd_type,
      .u.fd = fd,
      .map_info = map_info,
      .vulkan_info = vulkan_info,
   };

   return true;
}
