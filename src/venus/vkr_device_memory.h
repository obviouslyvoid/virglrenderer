/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_DEVICE_MEMORY_H
#define VKR_DEVICE_MEMORY_H

#include "vkr_common.h"

struct gbm_bo;
struct vkr_mtl_shm;

struct vkr_device_memory {
   struct vkr_object base;

   struct vkr_device *device;

   bool might_export;

   uint32_t property_flags;
   uint32_t valid_fd_types;

   /* gbm bo backing non-external mappable memory */
   struct gbm_bo *gbm_bo;

   /* udmabuf backing non-external mappable memory */
   int udmabuf_fd;

   /* Metal buffer backed by POSIX shared memory */
   struct vkr_mtl_shm *mtl_shm;

   uint64_t allocation_size;
   uint32_t memory_type_index;

   bool exported;

   /* Static PCI BAR pKVM mapping state */
   bool bound;
   bool is_hostptr_bar;
   bool is_shadow_bar;
   void *bar_ptr;
   uint64_t bar_size;
   void *host_mapped_ptr;
   struct list_head shadow_bar_head;
};
VKR_DEFINE_OBJECT_CAST(device_memory, VK_OBJECT_TYPE_DEVICE_MEMORY, VkDeviceMemory)

void
vkr_context_init_device_memory_dispatch(struct vkr_context *ctx);

void
vkr_device_memory_release(struct vkr_device_memory *mem);

bool
vkr_device_memory_set_bar_mapping(struct vkr_device_memory *mem,
                                  void *bar_ptr,
                                  uint64_t size);

void
vkr_device_memory_clear_bar_mapping(struct vkr_device_memory *mem);

void
vkr_device_sync_shadow_bar_to_host(struct vkr_device *dev);

void
vkr_device_sync_shadow_bar_to_guest(struct vkr_device *dev);

bool
vkr_device_memory_export_blob(struct vkr_device_memory *mem,
                              uint64_t blob_size,
                              uint32_t blob_flags,
                              struct virgl_context_blob *out_blob);

#endif /* VKR_DEVICE_MEMORY_H */
