#include "tu_wddm.h"

#define WIN32_NO_STATUS
#include <windows.h>
#include <winternl.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <d3dkmthk.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <stdio.h>
#include <string.h>
#include <vector>

#include <qcdx_escape.h>
#include <msm_drm_k.h>

struct wddm_submit_storage {
   D3DKMT_HANDLE handles[QCDX_MAX_SUBMIT_BOS];
   drm_msm_gem_submit_bo buffers[QCDX_MAX_SUBMIT_BOS];
   drm_msm_gem_submit_cmd cmds[TU_WDDM_MAX_IBS];
};

struct tu_wddm_device {
   D3DKMT_HANDLE adapter;
   D3DKMT_HANDLE device;
   D3DKMT_CREATEPAGINGQUEUE paging;
   D3DKMT_HANDLE contexts[2];
   uint32_t compute_node;
   std::mutex submit_mutex;
   std::mutex residency_mutex;
   std::mutex va_mutex;
   std::unique_ptr<wddm_submit_storage> storage;
   std::vector<tu_wddm_bo *> cached_bos;
   std::vector<D3DKMT_HANDLE> trim_scratch;
   uint64_t trim_serial = 0;
   void *trim_handle = nullptr;
   uint64_t minimum_address;
   bool cached_bos_supported = false;
   bool userptr_bos = false;
   std::atomic<bool> lost{false};

   ~tu_wddm_device()
   {
      if (trim_handle) {
         D3DKMT_UNREGISTERTRIMNOTIFICATION unregister = {};
         unregister.Handle = trim_handle;
         D3DKMTUnregisterTrimNotification(&unregister);
      }
      for (auto context : contexts) {
         if (!context)
            continue;
         D3DKMT_DESTROYCONTEXT destroy = {context};
         D3DKMTDestroyContext(&destroy);
      }
      if (paging.hPagingQueue) {
         D3DDDI_DESTROYPAGINGQUEUE destroy = {paging.hPagingQueue};
         D3DKMTDestroyPagingQueue(&destroy);
      }
      if (device) {
         D3DKMT_DESTROYDEVICE destroy = {device};
         D3DKMTDestroyDevice(&destroy);
      }
      if (adapter) {
         D3DKMT_CLOSEADAPTER close = {adapter};
         D3DKMTCloseAdapter(&close);
      }
   }
};

static bool
wddm_device_status(tu_wddm_device &device, NTSTATUS status)
{
   if (status == STATUS_DEVICE_REMOVED || status == STATUS_GRAPHICS_ADAPTER_WAS_RESET ||
       status == STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE)
      device.lost = true;
   return status >= 0;
}

template<typename T>
static int
wddm_escape(tu_wddm_device &device, unsigned nr, T *value, D3DKMT_HANDLE context = 0)
{
   static_assert(sizeof(T) <= QCDX_ESC_MAX_DATA);
   qcdx_escape packet = {};
   packet.magic = QCDX_ESC_MAGIC;
   packet.nr = nr;
   packet.size = sizeof(T);
   packet.ret = -1;
   memcpy(packet.data, value, sizeof(T));

   D3DKMT_ESCAPE escape = {};
   escape.hAdapter = device.adapter;
   escape.hDevice = device.device;
   escape.hContext = context;
   escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
   escape.pPrivateDriverData = &packet;
   escape.PrivateDriverDataSize = sizeof(packet);
   if (!wddm_device_status(device, D3DKMTEscape(&escape)) || packet.magic != QCDX_ESC_MAGIC ||
       packet.nr != nr || packet.size != sizeof(T))
      return -5;
   if (packet.ret == -19)
      device.lost = true;
   if (!packet.ret)
      memcpy(value, packet.data, sizeof(T));
   return packet.ret;
}

static bool
wddm_param(tu_wddm_device &device, uint32_t param, uint64_t *value)
{
   drm_msm_param request = {};
   request.pipe = MSM_PIPE_3D0;
   request.param = param;
   if (wddm_escape(device, DRM_COMMAND_BASE + DRM_MSM_GET_PARAM, &request) != 0)
      return false;
   *value = request.value;
   return true;
}

static VkResult
wddm_query(LUID luid, tu_wddm_device *device, tu_wddm_adapter *adapter)
{
   qcdx_adapter_info info = {};
   D3DKMT_QUERYADAPTERINFO query = {};
   query.hAdapter = device->adapter;
   query.Type = KMTQAITYPE_UMDRIVERPRIVATE;
   query.pPrivateDriverData = &info;
   query.PrivateDriverDataSize = sizeof(info);
   if (D3DKMTQueryAdapterInfo(&query) != 0 || info.magic != QCDX_ESC_MAGIC ||
       !(info.features & QCDX_CAP_VIDMM_GPUVA))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   D3DKMT_CREATEDEVICE create = {};
   create.hAdapter = device->adapter;
   if (D3DKMTCreateDevice(&create) != 0)
      return VK_ERROR_INITIALIZATION_FAILED;
   device->device = create.hDevice;

   qcdx_capabilities caps = {};
   caps.size = sizeof(caps);
   caps.abi_major = QCDX_ABI_MAJOR;
   caps.abi_minor = QCDX_ABI_MINOR;
   int err = wddm_escape(*device, QCDX_NR_CAPABILITIES, &caps);
   if (err == -38)
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   if (err)
      return VK_ERROR_INITIALIZATION_FAILED;
   const unsigned required = QCDX_CAP_RENDER_REQUIRED | QCDX_CAP_VIDMM_GPUVA;
   if (caps.size != sizeof(caps) || caps.abi_major != QCDX_ABI_MAJOR ||
       caps.abi_minor < QCDX_ABI_MINOR || (caps.features & required) != required)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   if (caps.features & QCDX_CAP_COMPUTE_NODE) {
      unsigned copy = (caps.features & QCDX_COPY_NODE_MASK) >> QCDX_COPY_NODE_SHIFT;
      if (!copy || copy > 2)
         return VK_ERROR_INCOMPATIBLE_DRIVER;
      device->compute_node = adapter->compute_node = copy + 1;
   }
   uint64_t bank_bit;
   if (!wddm_param(*device, MSM_PARAM_HIGHEST_BANK_BIT, &bank_bit) ||
       bank_bit >= 64 || !wddm_param(*device, MSM_PARAM_GMEM_BASE, &adapter->gmem_base) ||
       !wddm_param(*device, MSM_PARAM_VA_SIZE, &adapter->va_size) || !adapter->va_size)
      return VK_ERROR_INITIALIZATION_FAILED;
   static_assert(sizeof(luid) == sizeof(adapter->luid));
   memcpy(&adapter->luid, &luid, sizeof(luid));
   adapter->minimum_address = device->minimum_address = info.minimum_address;
   adapter->gpu_id = caps.gpu_id;
   adapter->chip_id = caps.chip_id;
   adapter->gmem_size = caps.gmem_size;
   adapter->highest_bank_bit = bank_bit;
   adapter->max_bos = QCDX_MAX_SUBMIT_BOS;
#ifdef QCDX_CAP_GEM_USERPTR
   device->userptr_bos = adapter->userptr_bos = (caps.features & QCDX_CAP_GEM_USERPTR) != 0;
#endif

   drm_msm_gem_new probe = {};
   probe.size = 4096;
   probe.flags = MSM_BO_CACHED;
   if (wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_NEW, &probe) == 0 && probe.handle) {
      drm_msm_gem_info info_req = {};
      info_req.handle = probe.handle;
      info_req.info = MSM_INFO_GET_FLAGS;
      if (wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_INFO, &info_req) == 0 &&
          (info_req.value & MSM_BO_CACHE_MASK) == MSM_BO_CACHED)
         device->cached_bos_supported = adapter->cached_bos = true;
      drm_gem_close close_req = {};
      close_req.handle = probe.handle;
      wddm_escape(*device, QCDX_NR_GEM_CLOSE, &close_req);
   }
   return VK_SUCCESS;
}

VkResult
tu_wddm_enumerate_adapters(void *data, VkResult (*add)(void *, const tu_wddm_adapter *))
{
   /* The D3D UMD can enter Turnip while DXGI is creating a device.
    * Enumerate through the kernel so discovery cannot re-enter DXGI. */
   D3DKMT_ENUMADAPTERS2 list = {};
   std::unique_ptr<D3DKMT_ADAPTERINFO[]> adapters;
   NTSTATUS status;
   do {
      list = {};
      status = D3DKMTEnumAdapters2(&list);
      if (status < 0 || !list.NumAdapters)
         return status < 0 ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS;
      adapters.reset(new (std::nothrow) D3DKMT_ADAPTERINFO[list.NumAdapters]{});
      if (!adapters)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      list.pAdapters = adapters.get();
      status = D3DKMTEnumAdapters2(&list);
   } while (status == STATUS_BUFFER_TOO_SMALL);
   if (status < 0)
      return VK_ERROR_INITIALIZATION_FAILED;

   VkResult result = VK_SUCCESS;
   for (UINT i = 0; i < list.NumAdapters; ++i) {
      tu_wddm_device device = {};
      device.adapter = adapters[i].hAdapter;
      if (result != VK_SUCCESS)
         continue;
      tu_wddm_adapter adapter = {};
      result = wddm_query(adapters[i].AdapterLuid, &device, &adapter);
      if (result == VK_ERROR_INCOMPATIBLE_DRIVER)
         result = VK_SUCCESS;
      else if (result == VK_SUCCESS)
         result = add(data, &adapter);
   }
   return result;
}

static void
wddm_cache_add(tu_wddm_device *device, tu_wddm_bo *bo)
{
   if (bo->cached_resident)
      return;
   bo->cached_resident = true;
   bo->cached_index = uint32_t(device->cached_bos.size());
   device->cached_bos.push_back(bo);
}

static void
wddm_cache_remove(tu_wddm_device *device, uint32_t index)
{
   tu_wddm_bo *removed = device->cached_bos[index];
   tu_wddm_bo *last = device->cached_bos.back();
   device->cached_bos[index] = last;
   last->cached_index = index;
   device->cached_bos.pop_back();
   removed->cached_resident = false;
   removed->cached_index = 0;
}

static bool
wddm_evict(tu_wddm_device *device, const D3DKMT_HANDLE *allocations, uint32_t count)
{
   if (!count)
      return true;
   D3DKMT_EVICT evict = {};
   evict.hDevice = device->device;
   evict.NumAllocations = count;
   evict.AllocationList = allocations;
   NTSTATUS status = D3DKMTEvict(&evict);
   if (status == STATUS_SUCCESS)
      return true;
   char msg[96];
   snprintf(msg, sizeof(msg), "turnip-wddm: D3DKMTEvict failed status=0x%08lX count=%u\n",
            (unsigned long)status, count);
   OutputDebugStringA(msg);
   device->lost = true;
   return false;
}

static void APIENTRY
wddm_trim(D3DKMT_TRIMNOTIFICATION *notification)
{
   auto *device = static_cast<tu_wddm_device *>(notification->Context);
   std::lock_guard<std::mutex> lock(device->residency_mutex);
   ++device->trim_serial;
   device->trim_scratch.clear();
   for (tu_wddm_bo *bo : device->cached_bos) {
      if (bo->cached_resident && !bo->resident_refs) {
         bo->cached_resident = false;
         bo->cached_index = 0;
         device->trim_scratch.push_back(bo->allocation);
      }
   }
   device->cached_bos.clear();
   if (!device->trim_scratch.empty())
      wddm_evict(device, device->trim_scratch.data(), uint32_t(device->trim_scratch.size()));
}

VkResult
tu_wddm_device_create(uint64_t adapter_luid, tu_wddm_device **out)
{
   *out = nullptr;
   auto *device = new (std::nothrow) tu_wddm_device{};
   if (!device)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   LUID luid;
   memcpy(&luid, &adapter_luid, sizeof(luid));
   tu_wddm_adapter info = {};
   D3DKMT_OPENADAPTERFROMLUID open = {};
   open.AdapterLuid = luid;
   if (D3DKMTOpenAdapterFromLuid(&open) != 0) {
      delete device;
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   device->adapter = open.hAdapter;
   VkResult result = wddm_query(luid, device, &info);
   if (result == VK_SUCCESS) {
      D3DKMT_CREATEPAGINGQUEUE paging = {};
      paging.hDevice = device->device;
      paging.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
      if (D3DKMTCreatePagingQueue(&paging) == 0)
         device->paging = paging;
      else
         result = VK_ERROR_INITIALIZATION_FAILED;
   }
   if (result != VK_SUCCESS) {
      delete device;
      return result;
   }

   D3DKMT_REGISTERTRIMNOTIFICATION trim = {};
   trim.AdapterLuid = luid;
   trim.hDevice = device->device;
   trim.Callback = wddm_trim;
   trim.Context = device;
   if (D3DKMTRegisterTrimNotification(&trim) == STATUS_SUCCESS)
      device->trim_handle = trim.Handle;

   *out = device;
   return VK_SUCCESS;
}

void
tu_wddm_device_destroy(tu_wddm_device *device)
{
   delete device;
}

static VkResult
wddm_lose_device(tu_wddm_device *device)
{
   device->lost = true;
   return VK_ERROR_DEVICE_LOST;
}

static VkResult
wddm_wait_paging(tu_wddm_device *device, uint64_t fence)
{
   if (!fence)
      return wddm_lose_device(device);
   auto *completed = static_cast<volatile LONG64 *>(device->paging.FenceValueCPUVirtualAddress);
   if (completed && uint64_t(ReadAcquire64(completed)) >= fence)
      return VK_SUCCESS;

   D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
   wait.hDevice = device->device;
   wait.ObjectCount = 1;
   wait.ObjectHandleArray = &device->paging.hSyncObject;
   wait.FenceValueArray = &fence;
   if (D3DKMTWaitForSynchronizationObjectFromCpu(&wait) != STATUS_SUCCESS)
      return wddm_lose_device(device);
   return VK_SUCCESS;
}

VkResult
tu_wddm_bo_destroy(tu_wddm_device *device, tu_wddm_bo *bo)
{
   tu_wddm_bo owned = {};
   bool evict_cached = false;
   if (bo->allocation && !device->lost) {
      std::lock_guard<std::mutex> lock(device->residency_mutex);
      if (bo->cached_resident) {
         if (bo->cached_index < device->cached_bos.size() &&
             device->cached_bos[bo->cached_index] == bo)
            wddm_cache_remove(device, bo->cached_index);
         else {
            bo->cached_resident = false;
            bo->cached_index = 0;
         }
         evict_cached = true;
      }
      owned = *bo;
      *bo = {};
   } else {
      owned = *bo;
      *bo = {};
   }
   struct user_memory_guard {
      void *ptr;
      ~user_memory_guard()
      {
         if (ptr)
            VirtualFree(ptr, 0, MEM_RELEASE);
      }
   } user_mem{owned.user_memory ? owned.map : nullptr};
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;

   if (evict_cached) {
      std::lock_guard<std::mutex> lock(device->residency_mutex);
      if (!wddm_evict(device, &owned.allocation, 1))
         return VK_ERROR_DEVICE_LOST;
   }

   std::lock_guard<std::mutex> lock(device->va_mutex);
   if (owned.iova) {
      D3DKMT_FREEGPUVIRTUALADDRESS release = {};
      release.hAdapter = device->adapter;
      release.BaseAddress = owned.iova;
      /* D3DKMTMapGpuVirtualAddress and qcdxkm manage 4 KB GPUVA pages. */
      release.Size = owned.size;
      if (D3DKMTFreeGpuVirtualAddress(&release) != 0)
         return wddm_lose_device(device);
   }

   if (owned.allocation) {
      D3DKMT_DESTROYALLOCATION2 release = {};
      release.hDevice = device->device;
      release.Flags.SynchronousDestroy = 1;
      release.AllocationCount = 1;
      release.phAllocationList = &owned.allocation;
      if (D3DKMTDestroyAllocation2(&release) != 0)
         return wddm_lose_device(device);
   }

   if (!owned.user_memory && owned.map) {
      qcdx_mmap mapping = {};
      mapping.addr = reinterpret_cast<uintptr_t>(owned.map);
      if (wddm_escape(*device, QCDX_NR_MUNMAP, &mapping) != 0)
         return wddm_lose_device(device);
   }
   if (owned.handle) {
      drm_gem_close close = {};
      close.handle = owned.handle;
      if (wddm_escape(*device, QCDX_NR_GEM_CLOSE, &close) != 0)
         return wddm_lose_device(device);
   }

   return VK_SUCCESS;
}

static VkResult
wddm_bind_bo(tu_wddm_device *device, tu_wddm_bo *bo, bool gpu_read_only)
{
   if (!bo->user_memory) {
      qcdx_mmap mapping = {};
      mapping.offset = uint64_t(bo->handle) << 12;
      mapping.size = bo->size;
      if (wddm_escape(*device, QCDX_NR_MMAP, &mapping) != 0 || !mapping.addr)
         return VK_ERROR_MEMORY_MAP_FAILED;
      if (mapping.addr > UINTPTR_MAX || bo->size - 1 > UINTPTR_MAX - mapping.addr) {
         if (wddm_escape(*device, QCDX_NR_MUNMAP, &mapping) != 0)
            return wddm_lose_device(device);
         return VK_ERROR_MEMORY_MAP_FAILED;
      }
      bo->map = reinterpret_cast<void *>(uintptr_t(mapping.addr));
   }

   qcdx_alloc desc = {};
   desc.magic = QCDX_ALLOC_MAGIC;
   desc.kind = QCDX_ALLOC_UMD;
   desc.bo = bo->handle;
   desc.size = bo->size;
   desc.flags = QCDX_ALLOC_F_GPUVA_BACKING;
   D3DDDI_ALLOCATIONINFO2 info = {};
   info.pSystemMem = bo->map;
   info.pPrivateDriverData = &desc;
   info.PrivateDriverDataSize = sizeof(desc);
   D3DKMT_CREATEALLOCATION allocate = {};
   allocate.hDevice = device->device;
   allocate.NumAllocations = 1;
   allocate.pAllocationInfo2 = &info;
   if (!wddm_device_status(*device, D3DKMTCreateAllocation2(&allocate)))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   bo->allocation = info.hAllocation;

   std::lock_guard<std::mutex> lock(device->va_mutex);
   D3DDDI_MAPGPUVIRTUALADDRESS map = {};
   map.hPagingQueue = device->paging.hPagingQueue;
   map.hAllocation = bo->allocation;
   map.MinimumAddress = device->minimum_address;
   map.SizeInPages = bo->size >> 12;
   map.Protection.Write = !gpu_read_only;
   map.Protection.Execute = 1;
   NTSTATUS status = D3DKMTMapGpuVirtualAddress(&map);
   if (!wddm_device_status(*device, status))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   bo->iova = map.VirtualAddress;

   if (status == STATUS_PENDING) {
      VkResult result = wddm_wait_paging(device, map.PagingFenceValue);
      if (result != VK_SUCCESS)
         return result;
   }

   drm_msm_gem_info bind = {};
   bind.handle = bo->handle;
   bind.info = MSM_INFO_SET_IOVA;
   bind.value = bo->iova;
   if (!bo->iova || wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_INFO, &bind) != 0)
      return VK_ERROR_MEMORY_MAP_FAILED;
   return VK_SUCCESS;
}

VkResult
tu_wddm_bo_create(tu_wddm_device *device, uint64_t size, tu_wddm_bo *out, bool gpu_read_only, bool cpu_cached)
{
   *out = {};
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   if (!size || size > TU_WDDM_MAX_BO_SIZE)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   uint64_t aligned_size = (size + 4095) & ~UINT64_C(4095);
   bool cached = cpu_cached && device->cached_bos_supported;
   uint32_t flags = (cached ? MSM_BO_CACHED : MSM_BO_WC) |
                    (gpu_read_only ? MSM_BO_GPU_READONLY : 0);
   tu_wddm_bo bo = {};
#ifdef QCDX_CAP_GEM_USERPTR
   if (device->userptr_bos) {
      DWORD prot = cached ? PAGE_READWRITE : (PAGE_READWRITE | PAGE_WRITECOMBINE);
      void *map = VirtualAlloc(nullptr, size_t(aligned_size), MEM_RESERVE | MEM_COMMIT, prot);
      if (!map)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      qcdx_gem_userptr request = {};
      request.addr = reinterpret_cast<uintptr_t>(map);
      request.size = aligned_size;
      request.flags = flags;
      if (wddm_escape(*device, QCDX_NR_GEM_USERPTR, &request) != 0) {
         VirtualFree(map, 0, MEM_RELEASE);
         return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
      bo.handle = request.handle;
      bo.size = uint32_t(aligned_size);
      bo.map = map;
      bo.user_memory = true;
   } else
#endif
   {
      drm_msm_gem_new request = {};
      request.size = aligned_size;
      request.flags = flags;
      if (wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_NEW, &request) != 0)
         return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      bo.handle = request.handle;
      bo.size = request.size;
   }
   VkResult result = wddm_bind_bo(device, &bo, gpu_read_only);
   if (result != VK_SUCCESS) {
      VkResult cleanup = tu_wddm_bo_destroy(device, &bo);
      return cleanup == VK_SUCCESS ? result : cleanup;
   }

   *out = bo;
   return VK_SUCCESS;
}

static VkResult
wddm_execute(tu_wddm_device *device, D3DKMT_HANDLE context, drm_msm_gem_submit *batch,
             uint64_t address, uint32_t bytes, tu_wddm_ticket *ticket)
{
   int err = wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_SUBMIT, batch, context);
   if (err == -12)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (err == -22 || err == -2 || err == -13)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (err)
      return wddm_lose_device(device);
   if (!batch->fence)
      return wddm_lose_device(device);

   qcdx_render_command cmd = {QCDX_ESC_MAGIC, QCDX_RENDER_SUBMIT_GPUVA, batch->fence, {0}};
   D3DKMT_SUBMITCOMMAND submit = {};
   submit.Commands = address;
   submit.CommandLength = bytes;
   submit.BroadcastContextCount = 1;
   submit.BroadcastContext[0] = context;
   submit.pPrivateDriverData = &cmd;
   submit.PrivateDriverDataSize = sizeof(cmd);
   NTSTATUS status = D3DKMTSubmitCommand(&submit);
   if (status != STATUS_SUCCESS) {
      wddm_device_status(*device, status);
      cmd.operation = QCDX_RENDER_SUBMIT;
      if (device->lost || wddm_escape(*device, QCDX_NR_CANCEL_SUBMIT, &cmd, context))
         return wddm_lose_device(device);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   ticket->context = context;
   ticket->fence = batch->fence;
   return VK_SUCCESS;
}

static void
wddm_release_refs(tu_wddm_device *device, const tu_wddm_submit_bo *bos, uint32_t bo_count,
                  bool keep_cached, uint64_t serial)
{
   std::lock_guard<std::mutex> residency(device->residency_mutex);
   bool keep = keep_cached && device->trim_handle && serial == device->trim_serial;
   device->trim_scratch.clear();
   for (uint32_t i = 0; i < bo_count; ++i) {
      tu_wddm_bo *bo = bos[i].bo;
      if (!bo || !bo->resident_refs)
         continue;
      if (--bo->resident_refs == 0 && !bo->cached_resident) {
         if (keep)
            wddm_cache_add(device, bo);
         else
            device->trim_scratch.push_back(bo->allocation);
      }
   }
   if (!device->trim_scratch.empty())
      wddm_evict(device, device->trim_scratch.data(), uint32_t(device->trim_scratch.size()));
}

VkResult
tu_wddm_retire(tu_wddm_device *device, const tu_wddm_ticket &ticket,
               const tu_wddm_submit_bo *bos, uint32_t bo_count)
{
   drm_msm_wait_fence wait = {};
   wait.fence = ticket.fence;
   if (!wait.fence || device->lost)
      return VK_ERROR_DEVICE_LOST;
   int err;
   do {
      err = wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_WAIT_FENCE, &wait,
                        D3DKMT_HANDLE(ticket.context));
   } while (err == -11 && tu_wddm_device_check_status(device) == VK_SUCCESS);
   if (err)
      return wddm_lose_device(device);

   wddm_release_refs(device, bos, bo_count, true, ticket.trim_serial);
   return device->lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

VkResult
tu_wddm_device_check_status(tu_wddm_device *device)
{
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   D3DKMT_GETDEVICESTATE state = {};
   state.hDevice = device->device;
   state.StateType = D3DKMT_DEVICESTATE_EXECUTION;
   if (D3DKMTGetDeviceState(&state) != STATUS_SUCCESS ||
       state.ExecutionState != D3DKMT_DEVICEEXECUTION_ACTIVE)
      return wddm_lose_device(device);
   return VK_SUCCESS;
}

static VkResult
wddm_ensure_context(tu_wddm_device *device, bool compute)
{
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   if (compute && !device->compute_node)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (device->contexts[compute])
      return VK_SUCCESS;
   D3DKMT_CREATECONTEXTVIRTUAL create = {};
   create.hDevice = device->device;
   create.NodeOrdinal = compute ? device->compute_node : 0;
   create.EngineAffinity = 1;
   create.ClientHint = D3DKMT_CLIENTHINT_VULKAN;
   if (!wddm_device_status(*device, D3DKMTCreateContextVirtual(&create)))
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_INITIALIZATION_FAILED;
   device->contexts[compute] = create.hContext;
   return VK_SUCCESS;
}

VkResult
tu_wddm_context_create(tu_wddm_device *device, bool compute)
{
   std::lock_guard<std::mutex> lock(device->submit_mutex);
   return wddm_ensure_context(device, compute);
}

VkResult
tu_wddm_submit(tu_wddm_device *device, const tu_wddm_submit_bo *bos,
               uint32_t bo_count, const tu_wddm_ib *ibs, uint32_t ib_count,
               tu_wddm_ticket *ticket, bool compute)
{
   *ticket = {};
   std::lock_guard<std::mutex> lock(device->submit_mutex);
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   if (!bos || !bo_count || bo_count > QCDX_MAX_SUBMIT_BOS || !ibs || !ib_count || ib_count > TU_WDDM_MAX_IBS)
      return VK_ERROR_INITIALIZATION_FAILED;

   if (!device->storage) {
      device->storage.reset(new (std::nothrow) wddm_submit_storage);
      if (!device->storage)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   auto &storage = *device->storage;
   for (uint32_t i = 0; i < bo_count; ++i) {
      const tu_wddm_bo *bo = bos[i].bo;
      if (!bo || !bo->allocation || !bo->handle || !bo->iova)
         return VK_ERROR_INITIALIZATION_FAILED;
      storage.buffers[i] = {uint32_t(MSM_SUBMIT_BO_READ | (bos[i].write ? MSM_SUBMIT_BO_WRITE : 0)),
                            bo->handle, bo->iova};
   }
   for (uint32_t i = 0; i < ib_count; ++i) {
      const tu_wddm_ib &ib = ibs[i];
      if (ib.bo_index >= bo_count || !ib.size || ((ib.offset | ib.size) & 3))
         return VK_ERROR_INITIALIZATION_FAILED;
      const uint32_t size = bos[ib.bo_index].bo->size;
      if (ib.offset > size || ib.size > size - ib.offset)
         return VK_ERROR_INITIALIZATION_FAILED;
      storage.cmds[i] = {MSM_SUBMIT_CMD_BUF, ib.bo_index, ib.offset, ib.size, 0, 0, 0};
   }

   VkResult ctx = wddm_ensure_context(device, compute);
   if (ctx != VK_SUCCESS)
      return ctx;

   uint32_t need_resident = 0;
   uint64_t serial = 0;
   {
      std::lock_guard<std::mutex> residency(device->residency_mutex);
      serial = device->trim_serial;
      for (uint32_t i = 0; i < bo_count; ++i) {
         tu_wddm_bo *bo = bos[i].bo;
         if (bo->cached_resident)
            wddm_cache_remove(device, bo->cached_index);
         else if (!bo->resident_refs)
            storage.handles[need_resident++] = bo->allocation;
         ++bo->resident_refs;
      }
   }

   bool accepted = true;
   uint32_t made_resident = 0;
   if (need_resident) {
      D3DDDI_MAKERESIDENT resident = {};
      resident.hPagingQueue = device->paging.hPagingQueue;
      resident.NumAllocations = need_resident;
      resident.AllocationList = storage.handles;
      NTSTATUS status = D3DKMTMakeResident(&resident);
      accepted = wddm_device_status(*device, status);
      made_resident = resident.NumAllocations;
      if (device->lost || made_resident > need_resident ||
          (!accepted && made_resident == need_resident)) {
         wddm_release_refs(device, bos, bo_count, false, serial);
         return wddm_lose_device(device);
      }
      if ((status == STATUS_PENDING || resident.PagingFenceValue) &&
          wddm_wait_paging(device, resident.PagingFenceValue) != VK_SUCCESS) {
         wddm_release_refs(device, bos, bo_count, false, serial);
         return VK_ERROR_DEVICE_LOST;
      }
   }

   VkResult result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (accepted && made_resident == need_resident) {
      drm_msm_gem_submit batch = {};
      batch.flags = MSM_PIPE_3D0;
      batch.nr_bos = bo_count;
      batch.bos = reinterpret_cast<uintptr_t>(storage.buffers);
      batch.nr_cmds = ib_count;
      batch.cmds = reinterpret_cast<uintptr_t>(storage.cmds);
      batch.fence_fd = -1;
      uint64_t address = bos[ibs[0].bo_index].bo->iova + ibs[0].offset;
      std::atomic_thread_fence(std::memory_order_seq_cst);
      result = wddm_execute(device, device->contexts[compute], &batch, address, ibs[0].size, ticket);
      if (result == VK_SUCCESS)
         ticket->trim_serial = serial;
   }
   if (result != VK_SUCCESS) {
      wddm_release_refs(device, bos, bo_count, false, serial);
      return result;
   }
   return VK_SUCCESS;
}
