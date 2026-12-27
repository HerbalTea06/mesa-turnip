#ifndef TU_WDDM_H
#define TU_WDDM_H

#include <stdint.h>
#include <vulkan/vulkan_core.h>

struct tu_wddm_adapter {
   uint64_t luid;
   uint64_t minimum_address;
   uint64_t va_size;
   uint64_t gmem_base;
   uint32_t gpu_id;
   uint32_t chip_id;
   uint32_t gmem_size;
   uint32_t highest_bank_bit;
   uint32_t compute_node;
   uint32_t max_bos;
   bool cached_bos;
   bool userptr_bos;
};

enum { TU_WDDM_MAX_IBS = 512, TU_WDDM_MAX_BO_SIZE = 2048u * 1024u * 1024u };

struct tu_wddm_device;
struct tu_wddm_backend;

struct tu_wddm_bo {
   uint32_t handle;
   uint32_t allocation;
   uint32_t size;
   uint64_t iova;
   void *map;
   bool user_memory;
   uint32_t resident_refs;
   uint32_t cached_index;
   bool cached_resident;
};

struct tu_wddm_ticket {
   uint64_t context;
   uint32_t fence;
   uint64_t trim_serial;
};

struct tu_wddm_submit_bo {
   tu_wddm_bo *bo;
   bool write;
};

struct tu_wddm_ib {
   uint32_t bo_index;
   uint32_t offset;
   uint32_t size;
};

VkResult tu_wddm_device_create(uint64_t luid, tu_wddm_device **out);
void tu_wddm_drain(tu_wddm_backend *backend);
VkResult tu_wddm_device_check_status(tu_wddm_device *device);
VkResult tu_wddm_context_create(tu_wddm_device *device, bool compute = false);
void tu_wddm_device_destroy(tu_wddm_device *device);
VkResult tu_wddm_bo_create(tu_wddm_device *device, uint64_t size, tu_wddm_bo *bo,
                           bool gpu_read_only = false, bool cpu_cached = false);
VkResult tu_wddm_bo_destroy(tu_wddm_device *device, tu_wddm_bo *bo);
VkResult tu_wddm_retire(tu_wddm_device *device, const tu_wddm_ticket &ticket,
                        const tu_wddm_submit_bo *bos, uint32_t bo_count);
VkResult tu_wddm_submit(tu_wddm_device *device, const tu_wddm_submit_bo *bos,
                        uint32_t bo_count, const tu_wddm_ib *ibs, uint32_t ib_count,
                        tu_wddm_ticket *ticket, bool compute = false);

VkResult tu_wddm_enumerate_adapters(void *data,
                                    VkResult (*add)(void *, const tu_wddm_adapter *));

#endif
